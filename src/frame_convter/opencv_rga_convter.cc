#include "mw/frame_convter/opencv_rga_convter.h"

#define CL_TARGET_OPENCL_VERSION 120
#include <CL/cl.h>
#include <CL/cl_ext.h>
#include <libdrm/drm_fourcc.h>
#include <rga.h>

#include <array>
#include <atomic>
#include <climits>
#include <cstdint>
#include <im2d.hpp>
#include <mutex>
#include <opencv2/core/ocl.hpp>
#include <stdexcept>
#include <string>
#include <utility>

extern "C" {
#include <libavutil/hwcontext_drm.h>
}

#include "frame_convter/hw_frame_pool.h"
#include "mw/image/opencv.h"

namespace mw::frame_convter {
namespace {
namespace ffmpeg = streamer::ffmpeg;

void CheckCl(cl_int status, const char* op) {
  if (status != CL_SUCCESS) {
    throw std::runtime_error(std::string(op) +
                             " failed: " + std::to_string(status));
  }
}

void CheckSize(int width, int height) {
  if (width <= 0 || height <= 0 || width % 2 || height % 2 ||
      static_cast<int64_t>(width) * height > INT_MAX / 3) {
    throw std::invalid_argument("RGA requires valid even image dimensions");
  }
}

AVPixelFormat SourceFormat(const ffmpeg::Frame& frame) {
  if (!frame.get() || frame->format != AV_PIX_FMT_DRM_PRIME ||
      !frame->hw_frames_ctx) {
    throw std::invalid_argument("Expected a DRM PRIME frame");
  }
  const auto& ctx =
      *reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
  if (!ctx.device_ctx ||
      ctx.device_ctx->type != av_hwdevice_find_type_by_name("rkmpp") ||
      ctx.format != AV_PIX_FMT_DRM_PRIME ||
      (ctx.sw_format != AV_PIX_FMT_NV12 && ctx.sw_format != AV_PIX_FMT_NV15)) {
    throw std::invalid_argument("Expected RKMPP NV12 or NV15");
  }
  return ctx.sw_format;
}

int ColorMode(const AVFrame& frame, bool to_bgr) {
  if (frame.color_trc == AVCOL_TRC_SMPTE2084 ||
      frame.color_trc == AVCOL_TRC_ARIB_STD_B67) {
    throw std::invalid_argument("HDR requires separate color management");
  }
  const bool limited = frame.color_range == AVCOL_RANGE_MPEG;
  switch (frame.colorspace) {
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
      if (limited)
        return to_bgr ? IM_YUV_TO_RGB_BT601_LIMIT : IM_RGB_TO_YUV_BT601_LIMIT;
      if (frame.color_range == AVCOL_RANGE_JPEG)
        return to_bgr ? IM_YUV_TO_RGB_BT601_FULL : IM_RGB_TO_YUV_BT601_FULL;
      break;
    case AVCOL_SPC_UNSPECIFIED:
    case AVCOL_SPC_BT709:
      if (limited)
        return to_bgr ? IM_YUV_TO_RGB_BT709_LIMIT : IM_RGB_TO_YUV_BT709_LIMIT;
      break;
    default:
      break;
  }
  throw std::invalid_argument("Unsupported RGA color matrix or range");
}

// A borrowed DMA-BUF fd belongs to the FFmpeg frame. Only release the RGA
// import.
class Surface final {
 public:
  Surface(const AVFrame& frame, AVPixelFormat format) {
    if (!frame.data[0] || !frame.buf[0])
      throw std::invalid_argument("Missing DRM frame storage");
    const auto& desc =
        *reinterpret_cast<const AVDRMFrameDescriptor*>(frame.data[0]);
    const auto& object = desc.objects[0];
    const auto& layer = desc.layers[0];
    const auto& y = layer.planes[0];
    const bool bgr = format == AV_PIX_FMT_BGR24;
    const bool nv15 = format == AV_PIX_FMT_NV15;
    const auto fourcc = bgr    ? DRM_FORMAT_BGR888
                        : nv15 ? DRM_FORMAT_NV15
                               : DRM_FORMAT_NV12;
    if (desc.nb_objects != 1 || desc.nb_layers != 1 || object.fd < 0 ||
        object.format_modifier != DRM_FORMAT_MOD_LINEAR ||
        object.size > INT_MAX || layer.format != fourcc ||
        layer.nb_planes != (bgr ? 1 : 2) || y.object_index != 0 || y.offset ||
        y.pitch <= 0 || y.pitch > INT_MAX ||
        y.pitch < (bgr    ? frame.width * 3
                   : nv15 ? (frame.width * 5LL + 3) / 4
                          : frame.width) ||
        (bgr && y.pitch % 3)) {
      throw std::invalid_argument("Unsupported linear DRM frame layout");
    }
    int height = frame.height;
    if (!bgr) {
      const auto& uv = layer.planes[1];
      if (uv.object_index != 0 || uv.pitch != y.pitch ||
          uv.offset < y.pitch * frame.height || uv.offset > INT_MAX ||
          uv.offset % y.pitch) {
        throw std::invalid_argument("Invalid UV plane");
      }
      height = static_cast<int>(uv.offset / y.pitch);
    }
    auto rows = static_cast<std::size_t>(height);
    if (!bgr) rows += rows / 2;
    if (rows > object.size / static_cast<std::size_t>(y.pitch))
      throw std::invalid_argument("Truncated DMA-BUF");
    handle_ = importbuffer_fd(object.fd, static_cast<int>(object.size));
    if (!handle_) throw std::runtime_error("RGA DMA-BUF import failed");
    // The C entry point fixes the stride/format argument order across librga
    // versions.
    const int type = bgr    ? RK_FORMAT_BGR_888
                     : nv15 ? RK_FORMAT_YCbCr_420_SP_10B
                            : RK_FORMAT_YCbCr_420_SP;
    buffer = wrapbuffer_handle_t(handle_, frame.width, frame.height,
                                 static_cast<int>(bgr ? y.pitch / 3 : y.pitch),
                                 height, type);
  }
  ~Surface() { releasebuffer_handle(handle_); }
  Surface(const Surface&) = delete;
  Surface& operator=(const Surface&) = delete;
  rga_buffer_t buffer{};

 private:
  rga_buffer_handle_t handle_;
};

void Convert(const AVFrame& yuv, AVPixelFormat format, const Surface& bgr,
             bool to_bgr) {
  const int mode = ColorMode(yuv, to_bgr);
  Surface surface(yuv, format);
  const auto& input = to_bgr ? surface.buffer : bgr.buffer;
  const auto& output = to_bgr ? bgr.buffer : surface.buffer;
  auto status =
      imcvtcolor_t(input, output, input.format, output.format, mode, 1);
  if (status != IM_STATUS_SUCCESS) {
    throw std::runtime_error(std::string("RGA conversion failed: ") +
                             imStrError_t(status));
  }
}

// Mali's cl_arm_import_memory 1.0 permits kernels but rejects OpenCL
// map/read/write/copy commands for imported DMA-BUFs. Map through FFmpeg
// only on explicit host access. Do not change OpenCV's global allocator.
void FinishQueue() {
  CheckCl(clFinish(static_cast<cl_command_queue>(
              cv::ocl::Queue::getDefault().ptr())),
          "clFinish");
}

struct Lease {
  explicit Lease(ffmpeg::Frame pixels)
      : frame(std::move(pixels)), surface(*frame.get(), AV_PIX_FMT_BGR24) {}
  ffmpeg::Frame frame;
  Surface surface;
  ffmpeg::Frame mapped;
  cv::ocl::Queue queue;
  std::atomic<bool> available{true};

  static void CL_CALLBACK Release(cl_mem, void* opaque) noexcept {
    delete static_cast<Lease*>(opaque);
  }

  static Lease& From(cv::UMatData* data) {
    return *static_cast<Lease*>(data->userdata);
  }

  static void Map(cv::UMatData* data, ffmpeg::Frame& host) {
    FinishQueue();
    ffmpeg::FfmpegException::throwIfError(
        av_hwframe_map(
            host.get(), From(data).frame.get(),
            AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_WRITE | AV_HWFRAME_MAP_DIRECT),
        "Map RKMPP DMA-BUF");
  }
};

// Use a local header for explicit Mat copies; leave other UMat views untouched.
struct HostView {
  explicit HostView(cv::UMatData* data) {
    Lease::Map(data, mapped);
    view.data = mapped->data[0];
  }
  ffmpeg::Frame mapped;
  cv::UMatData view{nullptr};
};

class DmaAllocator final : public cv::MatAllocator {
 public:
  cv::UMatData* allocate(int dims, const int* sizes, int type, void* data,
                         size_t* step, cv::AccessFlag flags,
                         cv::UMatUsageFlags usage) const override {
    return cv::UMat::getStdAllocator()->allocate(dims, sizes, type, data, step,
                                                 flags, usage);
  }
  bool allocate(cv::UMatData* data, cv::AccessFlag flags,
                cv::UMatUsageFlags usage) const override {
    return cv::UMat::getStdAllocator()->allocate(data, flags, usage);
  }
  void deallocate(cv::UMatData* data) const override {
    if (data->refcount) return;
    // The last UMat (including ROIs) and all getMat() views are gone.
    // The OpenCV header still holds its own cl_mem reference until
    // deallocation.
    Lease::From(data).available.store(true, std::memory_order_release);
    data->currAllocator = data->prevAllocator;
    data->prevAllocator = nullptr;
    data->userdata = nullptr;
    data->currAllocator->deallocate(data);
  }
  void map(cv::UMatData* data, cv::AccessFlag) const override {
    auto& mapped = Lease::From(data).mapped;
    Lease::Map(data, mapped);
    data->data = mapped->data[0];
  }
  void unmap(cv::UMatData* data) const override {
    data->data = nullptr;
    Lease::From(data).mapped.Unref();
    cv::MatAllocator::unmap(data);
  }
  void download(cv::UMatData* data, void* dst, int dims, const size_t size[],
                const size_t offset[], const size_t srcstep[],
                const size_t dststep[]) const override {
    HostView src(data);
    cv::MatAllocator::download(&src.view, dst, dims, size, offset, srcstep,
                               dststep);
  }
  void upload(cv::UMatData* data, const void* src, int dims,
              const size_t size[], const size_t offset[],
              const size_t dststep[], const size_t srcstep[]) const override {
    HostView dst(data);
    cv::MatAllocator::upload(&dst.view, src, dims, size, offset, dststep,
                             srcstep);
  }
  void copy(cv::UMatData* src, cv::UMatData* dst, int dims, const size_t size[],
            const size_t srcofs[], const size_t srcstep[],
            const size_t dstofs[], const size_t dststep[],
            bool sync) const override {
    HostView from(src), to(dst);
    cv::MatAllocator::copy(&from.view, &to.view, dims, size, srcofs, srcstep,
                           dstofs, dststep, sync);
  }
};

const DmaAllocator kDmaAllocator;

// A new algorithm output or ROI has no directly usable full-frame RGA fd.
// The kernel respects the source offset and row pitch without host staging.
void CopyBgr(const cv::UMat& src, cv::UMat& dst) {
  if (src.step[0] > INT_MAX || src.offset > INT_MAX)
    throw std::invalid_argument("UMat stride or offset too large");
  const cv::ocl::ProgramSource program(R"CLC(
    __kernel void copy_bgr(__global const uchar* src, int pitch, int offset,
                           __global uchar* dst, int stride, int start, int rows, int cols) {
      size_t x = get_global_id(0) * 16, y = get_global_id(1);
      size_t bytes = (size_t)cols * 3;
      if (x >= bytes || y >= rows) return;
      src += offset + y * pitch + x;
      dst += start + y * stride + x;
      if (x + 16 <= bytes) {
        vstore16(vload16(0, src), 0, dst);
      } else {
        for (size_t i = 0; i < bytes - x; ++i) dst[i] = src[i];
      }
    }
  )CLC");
  cv::String log;
  cv::ocl::Kernel kernel("copy_bgr", program, "", &log);
  if (kernel.empty())
    throw std::runtime_error("OpenCL BGR copy build failed: " + log);
  size_t dims[] = {(static_cast<size_t>(src.cols) * 3 + 15) / 16,
                   static_cast<size_t>(src.rows)};
  if (!kernel
           .args(cv::ocl::KernelArg::ReadOnlyNoSize(src),
                 cv::ocl::KernelArg::WriteOnly(dst))
           .run(2, dims, nullptr, true)) {
    throw std::runtime_error("OpenCL BGR copy failed");
  }
}

}  // namespace

struct OpencvRgaConvter::Impl {
  explicit Impl(const ffmpeg::HwDeviceContext& value) : device(value) {
    if (!device.get() ||
        reinterpret_cast<const AVHWDeviceContext*>(device.get()->data)->type !=
            av_hwdevice_find_type_by_name("rkmpp")) {
      throw std::invalid_argument("Expected an RKMPP device");
    }
    if (!cv::ocl::useOpenCL())
      throw std::runtime_error("OpenCV OpenCL is not enabled");
    context = cv::ocl::Context::getDefault();
    const auto& gpu = cv::ocl::Device::getDefault();
    if (!gpu.isExtensionSupported("cl_arm_import_memory_dma_buf")) {
      throw std::runtime_error("OpenCL DMA-BUF import is unavailable");
    }
    cl_platform_id platform = nullptr;
    CheckCl(clGetDeviceInfo(static_cast<cl_device_id>(gpu.ptr()),
                            CL_DEVICE_PLATFORM, sizeof(platform), &platform,
                            nullptr),
            "clGetDeviceInfo");
    import = reinterpret_cast<decltype(import)>(
        clGetExtensionFunctionAddressForPlatform(platform,
                                                 "clImportMemoryARM"));
    if (!import) throw std::runtime_error("clImportMemoryARM is unavailable");
  }

  void CheckContext() const {
    if (!cv::ocl::useOpenCL() ||
        context.ptr() != cv::ocl::Context::getDefault().ptr()) {
      throw std::invalid_argument("OpenCV OpenCL context mismatch");
    }
  }

  // Each cached cl_mem owns its Lease through the OpenCL destructor
  // callback. A fresh OpenCV header retains the same cl_mem per checkout.
  struct Buffer {
    std::unique_ptr<_cl_mem, decltype(&clReleaseMemObject)> memory{
        nullptr, clReleaseMemObject};
    Lease* lease = nullptr;
  };

  Buffer Import(int width, int height) {
    auto frame = bgr.Get(device.get(), AV_PIX_FMT_BGR24, width, height);
    auto& drm = *reinterpret_cast<AVDRMFrameDescriptor*>(frame->data[0]);
    const cl_import_properties_arm props[] = {CL_IMPORT_TYPE_ARM,
                                              CL_IMPORT_TYPE_DMA_BUF_ARM, 0};
    cl_int status = CL_SUCCESS;
    Buffer buffer;
    buffer.memory.reset(import(static_cast<cl_context>(context.ptr()),
                               CL_MEM_READ_WRITE, props, &drm.objects[0].fd,
                               CL_IMPORT_MEMORY_WHOLE_ALLOCATION_ARM, &status));
    CheckCl(status, "clImportMemoryARM");
    auto lease = std::make_unique<Lease>(std::move(frame));
    CheckCl(clSetMemObjectDestructorCallback(buffer.memory.get(),
                                             Lease::Release, lease.get()),
            "clSetMemObjectDestructorCallback");
    buffer.lease = lease.release();
    return buffer;
  }

  cv::UMat Acquire(int width, int height) {
    auto image = Checkout(width, height);
    auto& lease = Lease::From(image.u);
    // A submitted kernel can outlive the last header. Wait outside the pool
    // lock so other callers can keep using independent surfaces.
    if (lease.queue.ptr()) {
      CheckCl(clFinish(static_cast<cl_command_queue>(lease.queue.ptr())),
              "clFinish");
    }
    lease.queue = cv::ocl::Queue::getDefault();
    return image;
  }

  cv::UMat Checkout(int width, int height) {
    std::unique_lock<std::mutex> lock(mutex);
    Buffer* idle = nullptr;
    for (auto& slot : buffers) {
      if (!slot.memory) {
        idle = &slot;
        continue;
      }
      auto& lease = *slot.lease;
      if (!lease.available.load(std::memory_order_acquire)) continue;
      if (lease.frame->width == width && lease.frame->height == height) {
        return Wrap(slot);
      }
      if (!idle) idle = &slot;
    }
    // Never overwrite an outstanding image or pin an unbounded number of
    // DMA-BUFs when callers retain a long history.
    if (!idle) {
      lock.unlock();
      return Wrap(Import(width, height));
    }
    *idle = Import(width, height);
    return Wrap(*idle);
  }

  cv::UMat Wrap(const Buffer& buffer) {
    auto& lease = *buffer.lease;
    const auto& frame = lease.frame;
    const auto& drm =
        *reinterpret_cast<const AVDRMFrameDescriptor*>(frame->data[0]);
    cv::UMat image;
    cv::ocl::convertFromBuffer(
        buffer.memory.get(),
        static_cast<std::size_t>(drm.layers[0].planes[0].pitch), frame->height,
        frame->width, CV_8UC3, image);
    lease.available.store(false, std::memory_order_relaxed);
    image.u->userdata = &lease;
    image.u->prevAllocator = image.u->currAllocator;
    image.u->currAllocator = &kDmaAllocator;
    return image;
  }

  ffmpeg::HwDeviceContext device;
  cv::ocl::Context context;
  decltype(&clImportMemoryARM) import = nullptr;
  internal::FramePool bgr{AV_PIX_FMT_DRM_PRIME};
  internal::FramePool yuv{AV_PIX_FMT_DRM_PRIME};
  std::mutex mutex;
  std::array<Buffer, 3> buffers;
};

OpencvRgaConvter::OpencvRgaConvter(const ffmpeg::HwDeviceContext& device)
    : impl_(std::make_unique<Impl>(device)) {}
OpencvRgaConvter::~OpencvRgaConvter() = default;

ffmpeg::Frame OpencvRgaConvter::allocate(const ffmpeg::Frame& reference,
                                         int width, int height) {
  SourceFormat(reference);
  CheckSize(width, height);
  auto output =
      impl_->yuv.Get(impl_->device.get(), AV_PIX_FMT_NV12, width, height);
  output.CopyPropertiesFrom(reference);
  output.ClearCrop();
  return output;
}

cv::UMat OpencvRgaConvter::ToMat(const ffmpeg::Frame& frame) {
  auto format = SourceFormat(frame);
  CheckSize(frame->width, frame->height);
  impl_->CheckContext();
  auto image = impl_->Acquire(frame->width, frame->height);
  Convert(*frame.get(), format, Lease::From(image.u).surface, true);
  return image;
}

ffmpeg::Frame OpencvRgaConvter::ToFrame(const cv::UMat& image,
                                        const ffmpeg::Frame& reference) {
  if (image.empty() || image.dims != 2 || image.type() != CV_8UC3) {
    throw std::invalid_argument("Expected a BGR CV_8UC3 UMat");
  }
  impl_->CheckContext();
  auto output = allocate(reference, image.cols, image.rows);
  auto handle = static_cast<cl_mem>(image.handle(cv::ACCESS_READ));
  cl_context context = nullptr;
  CheckCl(clGetMemObjectInfo(handle, CL_MEM_CONTEXT, sizeof(context), &context,
                             nullptr),
          "clGetMemObjectInfo");
  if (context != impl_->context.ptr())
    throw std::invalid_argument("UMat context mismatch");
  cv::UMat prepared;
  if (image.u->currAllocator == &kDmaAllocator && !image.offset &&
      image.cols == Lease::From(image.u).frame->width &&
      image.rows == Lease::From(image.u).frame->height) {
    FinishQueue();
    prepared = image;
  } else {
    prepared = impl_->Acquire(image.cols, image.rows);
    CopyBgr(image, prepared);
  }
  Convert(*output.get(), AV_PIX_FMT_NV12, Lease::From(prepared.u).surface,
          false);
  return output;
}

image::Image OpencvRgaConvter::AllocateImage(int width, int height) {
  CheckSize(width, height);
  impl_->CheckContext();
  return image::WrapUMat(impl_->Acquire(width, height));
}

}  // namespace mw::frame_convter
