#include "mw/frame_convter/image_convter.h"

#include <stdexcept>
#include <string>

#include "mw/frame_convter/opencv_cpu_convter.h"
#include "mw/image/opencv.h"
#if MW_CONVTER_ENABLE_GPUMAT
#include <opencv2/core/cuda_stream_accessor.hpp>

#include "mw/frame_convter/opencv_cuda_convter.h"
#endif
#if MW_CONVTER_ENABLE_UMAT && MW_ENABLE_RKMPP
#include "mw/frame_convter/opencv_rga_convter.h"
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
}  // namespace

Image OpencvCpuConvter::ToImage(const Frame& source, Stream& stream) {
  Require<image::CpuStream>(*this, stream);
  return image::WrapMat(ToMat(source));
}
Frame OpencvCpuConvter::ToFrame(const Image& pixels, const Frame& reference,
                                Stream& stream) {
  Require<image::CpuStream>(*this, stream, &pixels);
  return ToFrame(AsMat(pixels), reference);
}

#if MW_CONVTER_ENABLE_GPUMAT
Frame OpencvCudaConvter::Allocate(const Frame& reference, int width,
                                  int height) {
  return allocate(reference, width, height);
}
Image OpencvCudaConvter::ToImage(const Frame& source, Stream& stream) {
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
  return ToFrame(AsGpuMat(pixels), reference,
                 cv::cuda::StreamAccessor::getStream(cuda.native()));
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
Frame OpencvRgaConvter::Allocate(const Frame& reference, int width,
                                 int height) {
  return allocate(reference, width, height);
}
Image OpencvRgaConvter::ToImage(const Frame& source, Stream& stream) {
  CheckQueue(*this, stream);
  return image::WrapUMat(ToMat(source));
}
Frame OpencvRgaConvter::ToFrame(const Image& pixels, const Frame& reference,
                                Stream& stream) {
  CheckQueue(*this, stream, &pixels);
  return ToFrame(AsUMat(pixels), reference);
}
#endif
}  // namespace mw::frame_convter
