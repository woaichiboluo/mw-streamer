#include "mw/frame_convter/rockchip_convter.h"

#define CL_TARGET_OPENCL_VERSION 120
#include <CL/cl.h>
#include <CL/cl_ext.h>
#include <libdrm/drm_fourcc.h>
#include <sys/stat.h>

#include <array>
#include <atomic>
#include <climits>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <opencv2/core/ocl.hpp>
#include <stdexcept>
#include <string>
#include <utility>

extern "C" {
#include <libavutil/hwcontext_drm.h>
}

#include <cstring>

#include "frame_convter/hw_frame_pool.h"
#include "image/native_frame.h"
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
    throw std::invalid_argument("RKMPP requires valid even image dimensions");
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
      (ctx.sw_format != AV_PIX_FMT_NV12 && ctx.sw_format != AV_PIX_FMT_NV15 &&
       ctx.sw_format != AV_PIX_FMT_P010LE)) {
    throw std::invalid_argument("Expected RKMPP NV12, NV15 or P010");
  }
  return ctx.sw_format;
}

std::string KernelOptions(const AVFrame& frame, AVPixelFormat format) {
  if (frame.color_trc == AVCOL_TRC_SMPTE2084 ||
      frame.color_trc == AVCOL_TRC_ARIB_STD_B67)
    throw std::invalid_argument("HDR requires separate color management");
  std::string options;
  if (format == AV_PIX_FMT_NV15) options += " -D NV15";
  if (format == AV_PIX_FMT_P010LE) options += " -D P010";
  switch (frame.colorspace) {
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
      options += " -D BT601";
      break;
    case AVCOL_SPC_UNSPECIFIED:
    case AVCOL_SPC_BT709:
      break;
    default:
      throw std::invalid_argument("Unsupported SDR color matrix");
  }
  if (frame.color_range == AVCOL_RANGE_JPEG)
    options += " -D FULL_RANGE";
  else if (frame.color_range != AVCOL_RANGE_MPEG)
    throw std::invalid_argument("Expected limited or full color range");
  return options;
}

void ValidateLayout(const AVFrame& frame, AVPixelFormat format) {
  if (!frame.data[0] || !frame.buf[0])
    throw std::invalid_argument("Missing DRM frame storage");
  const auto& desc =
      *reinterpret_cast<const AVDRMFrameDescriptor*>(frame.data[0]);
  const auto& object = desc.objects[0];
  const auto& layer = desc.layers[0];
  const auto& y = layer.planes[0];
  const bool bgr = format == AV_PIX_FMT_BGR24;
  const bool nv15 = format == AV_PIX_FMT_NV15;
  const bool p010 = format == AV_PIX_FMT_P010LE;
  const auto fourcc = p010   ? DRM_FORMAT_P010
                      : bgr  ? DRM_FORMAT_BGR888
                      : nv15 ? DRM_FORMAT_NV15
                             : DRM_FORMAT_NV12;
  if (desc.nb_objects != 1 || desc.nb_layers != 1 || object.fd < 0 ||
      object.format_modifier != DRM_FORMAT_MOD_LINEAR ||
      object.size > INT_MAX || layer.format != fourcc ||
      layer.nb_planes != (bgr ? 1 : 2) || y.object_index != 0 || y.offset ||
      y.pitch <= 0 || y.pitch > INT_MAX || (p010 && y.pitch % 2) ||
      y.pitch < (p010   ? frame.width * 2
                 : bgr  ? frame.width * 3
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
  explicit Lease(ffmpeg::Frame pixels) : frame(std::move(pixels)) {}
  ffmpeg::Frame frame;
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

const char kYuvProgram[] =
#include "rk_yuv.cl.inc"
    ;
const DmaAllocator kDmaAllocator;

}  // namespace

struct RockchipConvter::Impl {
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
    if (!(gpu.type() & static_cast<int>(cv::ocl::Device::TYPE_GPU)))
      throw std::runtime_error("RK conversion requires an OpenCL GPU");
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
    ValidateLayout(*frame.get(), AV_PIX_FMT_BGR24);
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

  // The imported cl_mem retains the DMA-BUF. File descriptor numbers alone
  // can be recycled by the decoder while this converter is still alive.
  using Memory = std::shared_ptr<_cl_mem>;
  std::mutex import_mutex;
  std::map<std::pair<dev_t, ino_t>, Memory> surfaces;

  Memory ImportYuv(int fd) {
    struct stat info{};
    if (fstat(fd, &info) != 0)
      throw std::runtime_error("Cannot identify DMA-BUF");
    const auto key = std::make_pair(info.st_dev, info.st_ino);
    std::lock_guard<std::mutex> lock(import_mutex);
    auto it = surfaces.find(key);
    if (it != surfaces.end()) return it->second;
    const cl_import_properties_arm props[] = {CL_IMPORT_TYPE_ARM,
                                              CL_IMPORT_TYPE_DMA_BUF_ARM, 0};
    cl_int status = CL_SUCCESS;
    auto handle =
        import(static_cast<cl_context>(context.ptr()), CL_MEM_READ_WRITE, props,
               &fd, CL_IMPORT_MEMORY_WHOLE_ALLOCATION_ARM, &status);
    CheckCl(status, "Import YUV DMA-BUF");
    Memory memory(handle, &clReleaseMemObject);
    // Bound retained allocations across reconnects and pool changes.
    if (surfaces.size() >= 64) surfaces.clear();
    surfaces.emplace(key, memory);
    return memory;
  }

  void ConvertYuv(const AVFrame& frame, AVPixelFormat format,
                  const cv::UMat& image, bool to_bgr) {
    ValidateLayout(frame, format);
    const auto options = KernelOptions(frame, format);
    const auto& desc =
        *reinterpret_cast<const AVDRMFrameDescriptor*>(frame.data[0]);
    auto memory = ImportYuv(desc.objects[0].fd);
    const auto& planes = desc.layers[0].planes;
    if (image.step[0] > INT_MAX || image.offset > INT_MAX ||
        image.offset + static_cast<size_t>(image.rows - 1) * image.step[0] +
                static_cast<size_t>(image.cols) * 3 >
            INT_MAX)
      throw std::invalid_argument("UMat too large for YUV conversion");
    auto pixels = static_cast<cl_mem>(
        image.handle(to_bgr ? cv::ACCESS_WRITE : cv::ACCESS_READ));
    std::string log;
    static const cv::ocl::ProgramSource program(kYuvProgram);
    cv::ocl::Kernel kernel(to_bgr ? "from_yuv" : "to_yuv", program, options,
                           &log);
    if (kernel.empty())
      throw std::runtime_error("YUV conversion build failed: " + log);
    kernel.args(pixels, static_cast<int>(image.step[0]),
                static_cast<int>(image.offset), memory.get(),
                static_cast<int>(planes[0].pitch),
                static_cast<int>(planes[1].offset), image.cols);
    const int block = !to_bgr && format == AV_PIX_FMT_NV15 ? 4 : 2;
    size_t dims[] = {static_cast<size_t>((image.cols + block - 1) / block),
                     static_cast<size_t>(image.rows / 2)};
    if (!kernel.run_(2, dims, nullptr, true))
      throw std::runtime_error("OpenCL YUV conversion failed");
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
    // OpenCV 4.5 can derive step from cols even for a padded DMA-BUF.
    // Import complete physical rows, then expose only the visible pixels.
    const auto pitch = drm.layers[0].planes[0].pitch;
    cv::ocl::convertFromBuffer(buffer.memory.get(),
                               static_cast<std::size_t>(pitch), frame->height,
                               static_cast<int>(pitch / 3), CV_8UC3, image);
    if (image.cols != frame->width) image = image.colRange(0, frame->width);
    lease.available.store(false, std::memory_order_relaxed);
    image.u->userdata = &lease;
    image.u->prevAllocator = image.u->currAllocator;
    image.u->currAllocator = &kDmaAllocator;
    return image;
  }

  RenderTarget target = RenderTarget::kSource;
  ffmpeg::HwDeviceContext device;
  cv::ocl::Context context;
  decltype(&clImportMemoryARM) import = nullptr;
  internal::FramePool bgr{AV_PIX_FMT_DRM_PRIME};
  internal::FramePool yuv{AV_PIX_FMT_DRM_PRIME};
  std::mutex mutex;
  std::array<Buffer, 3> buffers;
};

RockchipConvter::RockchipConvter(const ffmpeg::HwDeviceContext& device)
    : impl_(std::make_unique<Impl>(device)) {}
RockchipConvter::RockchipConvter(const ffmpeg::HwDeviceContext& device,
                                 RenderTarget target)
    : RockchipConvter(device) {
  impl_->target = target;
}
RockchipConvter::~RockchipConvter() = default;

ffmpeg::Frame RockchipConvter::allocate(const ffmpeg::Frame& reference,
                                        int width, int height) {
  return AllocateSurface(reference, width, height, RenderTarget::kSource);
}

ffmpeg::Frame RockchipConvter::Allocate(const ffmpeg::Frame& reference,
                                        int width, int height) {
  return AllocateSurface(reference, width, height, impl_->target);
}

ffmpeg::Frame RockchipConvter::AllocateSurface(const ffmpeg::Frame& reference,
                                               int width, int height,
                                               RenderTarget target) {
  const auto source = SourceFormat(reference);
  const auto format = target == RenderTarget::kNv12 ? AV_PIX_FMT_NV12 : source;
  CheckSize(width, height);
  // RKMPP pads each compact NV15 row to a multiple of 256 samples,
  // but sizes the allocation using the requested width. Reserve a whole row.
  const int storage_width =
      format == AV_PIX_FMT_NV15 ? ((width + 255) & ~255) | 256 : width;
  auto output =
      impl_->yuv.Get(impl_->device.get(), format, storage_width, height);
  output->width = width;
  ValidateLayout(*output.get(), format);
  output.CopyPropertiesFrom(reference);
  output.ClearCrop();
  return output;
}

image::Image RockchipConvter::ToImage(const ffmpeg::Frame& source,
                                      image::Stream& stream) {
  if (!dynamic_cast<image::OpenClStream*>(&stream))
    throw std::invalid_argument("Expected OpenCL stream");
  const auto format = SourceFormat(source);
  CheckSize(source->width, source->height);
  ValidateLayout(*source.get(), format);
  return image::internal::WrapNativeFrame(source);
}

cv::UMat RockchipConvter::ToMat(const ffmpeg::Frame& frame) {
  auto format = SourceFormat(frame);
  CheckSize(frame->width, frame->height);
  impl_->CheckContext();
  auto image = impl_->Acquire(frame->width, frame->height);
  impl_->ConvertYuv(*frame.get(), format, image, true);
  return image;
}

ffmpeg::Frame RockchipConvter::ToFrame(const cv::UMat& image,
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
  impl_->ConvertYuv(*output.get(), SourceFormat(output), image, false);
  return output;
}

image::Image RockchipConvter::AllocateImage(int width, int height) {
  CheckSize(width, height);
  impl_->CheckContext();
  return image::WrapUMat(impl_->Acquire(width, height));
}

}  // namespace mw::frame_convter

namespace mw::image::internal {
streamer::ffmpeg::Frame CloneNativeFrame(
    const streamer::ffmpeg::Frame& source) {
  namespace ffmpeg = streamer::ffmpeg;
  const auto& ctx =
      *reinterpret_cast<const AVHWFramesContext*>(source->hw_frames_ctx->data);
  const auto width = source->width;
  const auto height = source->height;
  frame_convter::internal::FramePool pool(AV_PIX_FMT_DRM_PRIME);
  auto copy = pool.Get(
      ctx.device_ref, ctx.sw_format,
      ctx.sw_format == AV_PIX_FMT_NV15 ? ((width + 255) & ~255) | 256 : width,
      height);
  copy->width = width;
  copy.CopyPropertiesFrom(source);
  ffmpeg::Frame read, write;
  ffmpeg::FfmpegException::throwIfError(
      av_hwframe_map(read.get(), source.get(),
                     AV_HWFRAME_MAP_DIRECT | AV_HWFRAME_MAP_READ),
      "Map native clone source");
  ffmpeg::FfmpegException::throwIfError(
      av_hwframe_map(write.get(), copy.get(),
                     AV_HWFRAME_MAP_DIRECT | AV_HWFRAME_MAP_WRITE),
      "Map native clone destination");
  const int bytes = ctx.sw_format == AV_PIX_FMT_P010LE ? width * 2
                    : ctx.sw_format == AV_PIX_FMT_NV15 ? ((width + 3) / 4) * 5
                                                       : width;
  for (int plane : {0, 1}) {
    if (!read->data[plane] || !write->data[plane] ||
        read->linesize[plane] < bytes || write->linesize[plane] < bytes)
      throw std::runtime_error("Invalid mapped hardware frame");
    for (int y = 0; y < (height >> plane); ++y)
      std::memcpy(write->data[plane] + y * write->linesize[plane],
                  read->data[plane] + y * read->linesize[plane],
                  static_cast<std::size_t>(bytes));
  }
  return copy;
}
}  // namespace mw::image::internal
