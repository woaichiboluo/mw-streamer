#ifndef MW_IMAGE_OPENCV_H_
#define MW_IMAGE_OPENCV_H_

#include <opencv2/core/mat.hpp>
#if MW_CONVTER_ENABLE_GPUMAT
#include <opencv2/core/cuda.hpp>
#endif

#if MW_CONVTER_ENABLE_UMAT
#include <opencv2/core/ocl.hpp>
#endif

#include "mw/image/stream.h"

namespace mw::image {

// Shallow native headers only. No transfer, mapping or stream synchronization.
// Wrap requires ref-counted 2D storage. Keep external allocators, device
// contexts and asynchronous inputs alive as required by the producer.
// As returns a writable alias by value and throws on a backend mismatch.
MW_FRAME_CONVTER_API Image WrapMat(const cv::Mat& mat);
MW_FRAME_CONVTER_API cv::Mat AsMat(const Image& image);
#if MW_CONVTER_ENABLE_UMAT
// Captures OpenCV's current default queue. Use on the same execution context.
class MW_FRAME_CONVTER_API OpenClStream final : public Stream {
 public:
  OpenClStream();
  ImageBackend backend() const noexcept override { return ImageBackend::kUMat; }
  void Wait() override;
  const cv::ocl::Queue& native() const { return queue_; }

 private:
  cv::ocl::Queue queue_;
};

MW_FRAME_CONVTER_API Image WrapUMat(const cv::UMat& mat);
MW_FRAME_CONVTER_API cv::UMat AsUMat(const Image& image);
#endif
#if MW_CONVTER_ENABLE_GPUMAT
// Construct and wait with the owning CUDA context bound. A wrapped external
// stream must outlive all operations submitted through this object.
class MW_FRAME_CONVTER_API CudaStream final : public Stream {
 public:
  CudaStream() = default;
  explicit CudaStream(const cv::cuda::Stream& stream) : stream_(stream) {}
  ImageBackend backend() const noexcept override {
    return ImageBackend::kGpuMat;
  }
  void Wait() override { stream_.waitForCompletion(); }
  cv::cuda::Stream& native() { return stream_; }

 private:
  cv::cuda::Stream stream_;
};

MW_FRAME_CONVTER_API Image WrapGpuMat(const cv::cuda::GpuMat& mat);
MW_FRAME_CONVTER_API cv::cuda::GpuMat AsGpuMat(const Image& image);
#endif

}  // namespace mw::image
#endif  // MW_IMAGE_OPENCV_H_
