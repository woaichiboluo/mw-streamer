#include "mw/frame_convter/image_convter.h"

#include <stdexcept>
#include <string>

extern "C" {
#include <libavutil/hwcontext.h>
}

#include "mw/frame_convter/opencv_cpu_convter.h"
#include "mw/image/opencv.h"
#if MW_CONVTER_ENABLE_GPUMAT
#include <opencv2/core/cuda_stream_accessor.hpp>

#include "mw/frame_convter/opencv_cuda_convter.h"
#endif
#include "image/native_frame.h"
#if MW_CONVTER_ENABLE_UMAT && MW_ENABLE_RKMPP
#include "mw/frame_convter/rockchip_convter.h"
#endif

#if MW_CONVTER_ENABLE_UMAT
namespace mw::image {
OpenClStream::OpenClStream() {
  if (!cv::ocl::useOpenCL()) throw std::runtime_error("OpenCL is not enabled");
  queue_ = cv::ocl::Queue::getDefault();
  if (!queue_.ptr()) throw std::runtime_error("OpenCL queue is unavailable");
}
void OpenClStream::Wait() { queue_.finish(); }
}  // namespace mw::image
#endif

namespace mw::frame_convter {
namespace {
using image::Image;
using image::ImageBackend;
using image::Stream;
using streamer::ffmpeg::Frame;

const char* Name(ImageBackend backend) {
  switch (backend) {
    case ImageBackend::kMat:
      return "Mat";
    case ImageBackend::kGpuMat:
      return "GpuMat";
    case ImageBackend::kUMat:
      return "UMat";
  }
  return "unknown";
}

template <class T>
T& Require(const ImageConvter& converter, Stream& stream,
           const Image* pixels = nullptr) {
  auto* native = dynamic_cast<T*>(&stream);
  const auto expected = converter.backend();
  if (!native)
    throw std::invalid_argument(std::string("Expected ") + Name(expected) +
                                " stream, got " + Name(stream.backend()));
  if (pixels && (pixels->empty() || pixels->backend() != expected))
    throw std::invalid_argument(
        std::string("Expected ") + Name(expected) + " image, got " +
        (pixels->empty() ? "empty" : Name(pixels->backend())));
  return *native;
}
Frame PassThrough(const Image& pixels, const Frame& reference) {
  const auto& source = AsNativeFrame(pixels);
  if (pixels.width() != source->width || pixels.height() != source->height)
    throw std::invalid_argument(
        "A native ROI cannot be passed through as a whole frame");
  if (!reference.get() || reference->format != source->format ||
      !!reference->hw_frames_ctx != !!source->hw_frames_ctx)
    throw std::invalid_argument("Native frame format mismatch");
  if (source->hw_frames_ctx) {
    const auto* src =
        reinterpret_cast<const AVHWFramesContext*>(source->hw_frames_ctx->data);
    const auto* ref = reinterpret_cast<const AVHWFramesContext*>(
        reference->hw_frames_ctx->data);
    if (!ref || ref->sw_format != src->sw_format)
      throw std::invalid_argument("Native frame format mismatch");
  }
  return source.Ref();
}
}  // namespace

Image OpencvCpuConvter::ToBgrImage(const Frame& source, Stream& stream) {
  Require<image::CpuStream>(*this, stream);
  return image::WrapMat(ToMat(source));
}
Frame OpencvCpuConvter::ToFrame(const Image& pixels, const Frame& reference,
                                Stream& stream) {
  Require<image::CpuStream>(*this, stream, &pixels);
  if (IsNativeFrame(pixels)) return PassThrough(pixels, reference);
  return ToFrame(AsMat(pixels), reference);
}

#if MW_CONVTER_ENABLE_GPUMAT
Frame OpencvCudaConvter::Allocate(const Frame& reference, int width,
                                  int height) {
  return allocate(reference, width, height);
}
Image OpencvCudaConvter::ToBgrImage(const Frame& source, Stream& stream) {
  auto& cuda = Require<image::CudaStream>(*this, stream);
  auto mat = ToMat(source, cv::cuda::StreamAccessor::getStream(cuda.native()));
  try {
    return image::WrapGpuMat(mat);
  } catch (...) {
    // The queued conversion still writes into mat if allocating its header
    // fails.
    cuda.Wait();
    throw;
  }
}
Frame OpencvCudaConvter::ToFrame(const Image& pixels, const Frame& reference,
                                 Stream& stream) {
  auto& cuda = Require<image::CudaStream>(*this, stream, &pixels);
  auto handle = cv::cuda::StreamAccessor::getStream(cuda.native());
  if (IsNativeFrame(pixels)) {
    CheckNativeContexts(AsNativeFrame(pixels), reference, handle);
    return PassThrough(pixels, reference);
  }
  return ToFrame(AsGpuMat(pixels), reference, handle);
}
#endif

#if MW_CONVTER_ENABLE_UMAT && MW_ENABLE_RKMPP
namespace {
void CheckQueue(const ImageConvter& converter, Stream& stream,
                const Image* pixels = nullptr) {
  auto& cl = Require<image::OpenClStream>(converter, stream, pixels);
  if (cl.native().ptr() != cv::ocl::Queue::getDefault().ptr())
    throw std::invalid_argument(
        "OpenCL stream must match the current OpenCV queue");
}
}  // namespace
Image RockchipConvter::ToBgrImage(const Frame& source, Stream& stream) {
  CheckQueue(*this, stream);
  return image::WrapUMat(ToMat(source));
}
Frame RockchipConvter::ToFrame(const Image& pixels, const Frame& reference,
                               Stream& stream) {
  CheckQueue(*this, stream, &pixels);
  if (IsNativeFrame(pixels)) {
    return PassThrough(pixels, reference);
  }
  return ToFrame(AsUMat(pixels), reference);
}
#endif
}  // namespace mw::frame_convter
