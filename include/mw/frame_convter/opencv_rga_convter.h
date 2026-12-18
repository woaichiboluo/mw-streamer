#ifndef MW_FRAME_CONVTER_OPENCV_RGA_CONVTER_H_
#define MW_FRAME_CONVTER_OPENCV_RGA_CONVTER_H_

#include <memory>
#include <opencv2/core/mat.hpp>

#include "mw/export.h"
#include "mw/frame_convter/image_convter.h"
#include "mw/streamer/ffmpeg/hw_device_context.h"

namespace mw::frame_convter {

// Synchronous RGA conversion on linear RKMPP DMA-BUFs. Use the same OpenCV
// OpenCL context throughout. Complete work on other queues before conversion.
// Inputs must be ready and not mapped for CPU access during the call.
// Release getMat() views before GPU use. The OpenCL runtime and this library
// must outlive outstanding images. RGA uses its native chroma sampling.
class MW_FRAME_CONVTER_API OpencvRgaConvter final : public ImageConvter {
 public:
  image::ImageBackend backend() const noexcept override {
    return image::ImageBackend::kUMat;
  }
  streamer::ffmpeg::Frame Allocate(const streamer::ffmpeg::Frame& reference,
                                   int width, int height) override;
  image::Image AllocateImage(int width, int height) override;
  image::Image ToImage(const streamer::ffmpeg::Frame& source,
                       image::Stream& stream) override;
  streamer::ffmpeg::Frame ToFrame(const image::Image& pixels,
                                  const streamer::ffmpeg::Frame& reference,
                                  image::Stream& stream) override;

  explicit OpencvRgaConvter(const streamer::ffmpeg::HwDeviceContext& device);
  ~OpencvRgaConvter() override;

  OpencvRgaConvter(const OpencvRgaConvter&) = delete;
  OpencvRgaConvter& operator=(const OpencvRgaConvter&) = delete;

  // NV12 or compact NV15 to BGR CV_8UC3. The imported buffer, including
  // shallow copies and ROIs, retains the backing frame independently.
  // The converter reuses idle BGR imports. A borrowed OpenCL handle is valid
  // only while its UMat is retained. Finish work on other queues before
  // releasing the last view. The producing queue is drained before reuse.
  // Supports SDR BT.601 limited/full and BT.709 limited (default matrix).
  cv::UMat ToMat(const streamer::ffmpeg::Frame& frame);

  // Produce NV12 using the reference's color metadata and the even image
  // dimensions. Full ToMat images share the original DMA-BUF. Other OpenCL
  // images and cropped ROIs use one device copy into a pooled BGR surface.
  streamer::ffmpeg::Frame ToFrame(const cv::UMat& image,
                                  const streamer::ffmpeg::Frame& reference);

  // Allocate an uninitialized NV12 surface with the reference's properties.
  streamer::ffmpeg::Frame allocate(const streamer::ffmpeg::Frame& reference,
                                   int width, int height);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mw::frame_convter

#endif  // MW_FRAME_CONVTER_OPENCV_RGA_CONVTER_H_
