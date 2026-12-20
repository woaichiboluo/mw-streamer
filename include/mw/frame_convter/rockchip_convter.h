#ifndef MW_FRAME_CONVTER_ROCKCHIP_CONVTER_H_
#define MW_FRAME_CONVTER_ROCKCHIP_CONVTER_H_

#include <memory>
#include <opencv2/core/mat.hpp>

#include "mw/export.h"
#include "mw/frame_convter/image_convter.h"
#include "mw/streamer/ffmpeg/hw_device_context.h"

namespace mw::frame_convter {

// Synchronous GPU OpenCL conversion on linear RKMPP DMA-BUFs. Use the same
// OpenCV OpenCL context throughout. Complete work on other queues before
// conversion. Inputs must be ready and not mapped for CPU access during the
// call. Release getMat() views before GPU use. The OpenCL runtime and this
// library must outlive outstanding images.
class MW_FRAME_CONVTER_API RockchipConvter final : public ImageConvter {
 public:
  image::ImageBackend backend() const noexcept override {
    return image::ImageBackend::kUMat;
  }
  streamer::ffmpeg::Frame Allocate(const streamer::ffmpeg::Frame& reference,
                                   int width, int height) override;
  image::Image AllocateImage(int width, int height) override;
  // Explicit conversion to a BGR UMat.
  image::Image ToBgrImage(const streamer::ffmpeg::Frame& source,
                          image::Stream& stream);
  // Retain the original read-only RKMPP frame without color conversion.
  image::Image ToImage(const streamer::ffmpeg::Frame& source,
                       image::Stream& stream) override;
  // A full native image returns a read-only reference with its original
  // properties. The reference must match its format. Cropped views are
  // rejected. BGR inputs are converted and inherit the supplied reference
  // properties.
  streamer::ffmpeg::Frame ToFrame(const image::Image& pixels,
                                  const streamer::ffmpeg::Frame& reference,
                                  image::Stream& stream) override;

  // Applies only to Allocate() for direct rendering. ToFrame and allocate
  // retain the reference format.
  enum class RenderTarget { kSource, kNv12 };
  RockchipConvter(const streamer::ffmpeg::HwDeviceContext& device,
                  RenderTarget target);
  explicit RockchipConvter(const streamer::ffmpeg::HwDeviceContext& device);
  ~RockchipConvter() override;

  RockchipConvter(const RockchipConvter&) = delete;
  RockchipConvter& operator=(const RockchipConvter&) = delete;

  // NV12, compact NV15 or P010LE to BGR CV_8UC3. The imported buffer, including
  // shallow copies and ROIs, retains the backing frame independently.
  // The converter reuses idle BGR imports. A borrowed OpenCL handle is valid
  // only while its UMat is retained. Finish work on other queues before
  // releasing the last view. The producing queue is drained before reuse.
  // Supports SDR BT.601 limited/full and BT.709 limited/full (default matrix).
  cv::UMat ToMat(const streamer::ffmpeg::Frame& frame);

  // Write the reference format and color space, averaging each 2x2 block
  // for chroma. Pitched UMat views are read directly on the GPU.
  streamer::ffmpeg::Frame ToFrame(const cv::UMat& image,
                                  const streamer::ffmpeg::Frame& reference);

  // Allocate an uninitialized surface in the reference format with the
  // reference's properties.
  streamer::ffmpeg::Frame allocate(const streamer::ffmpeg::Frame& reference,
                                   int width, int height);

 private:
  streamer::ffmpeg::Frame AllocateSurface(
      const streamer::ffmpeg::Frame& reference, int width, int height,
      RenderTarget target);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mw::frame_convter

#endif  // MW_FRAME_CONVTER_ROCKCHIP_CONVTER_H_
