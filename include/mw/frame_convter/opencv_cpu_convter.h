#ifndef MW_FRAME_CONVTER_OPENCV_CPU_CONVTER_H_
#define MW_FRAME_CONVTER_OPENCV_CPU_CONVTER_H_

#include <opencv2/core/mat.hpp>

#include "mw/export.h"
#include "mw/frame_convter/image_convter.h"

namespace mw::frame_convter {

// CPU pixel conversion only: no resizing, tone mapping or
// changes to primaries/transfer functions. YUV conversions require native
// AVFrame color_range. Unspecified colorspace uses BT709 for conversion;
// properties are preserved. Unsupported matrices and missing ranges throw.
// Calls are synchronous and independent, and may run concurrently. Inputs must
// remain alive and read-only for the call. ToImage shares the original pixels.
// Converted buffers are independently owned and an OpenCV ROI and
// padded/negative FFmpeg linesizes are supported.
class MW_FRAME_CONVTER_API OpencvCpuConvter final : public ImageConvter {
 public:
  image::ImageBackend backend() const noexcept override {
    return image::ImageBackend::kMat;
  }
  streamer::ffmpeg::Frame Allocate(const streamer::ffmpeg::Frame& reference,
                                   int width, int height) override;
  image::Image AllocateImage(int width, int height) override;
  image::Image ToImage(const streamer::ffmpeg::Frame& source,
                       image::Stream& stream) override;
  image::Image ToBgrImage(const streamer::ffmpeg::Frame& source,
                          image::Stream& stream) override;
  streamer::ffmpeg::Frame ToFrame(const image::Image& pixels,
                                  const streamer::ffmpeg::Frame& reference,
                                  image::Stream& stream) override;

  OpencvCpuConvter() = default;

  // Produces CV_8UC3 in OpenCV's BGR order. Converting a
  // high-bit-depth frame to this image quantizes to 8 bits per RGB channel.
  static cv::Mat ToMat(const streamer::ffmpeg::Frame& frame);

  // Accepts BGR CV_8UC3. Output dimensions come from image; format and
  // properties come from reference. Reference is a CPU frame/template and need
  // not contain pixels. Crop offsets are cleared because the returned pixels
  // are new.
  static streamer::ffmpeg::Frame ToFrame(
      const cv::Mat& image, const streamer::ffmpeg::Frame& reference);

#if MW_CONVTER_ENABLE_UMAT
  // UMat images use the same BGR CV_8UC3 layout. OpenCV manages any transfers
  // when mapping UMat storage for CPU conversion. Results never alias inputs.
  static cv::UMat ToUMat(const cv::Mat& image);
  static cv::UMat ToUMat(const streamer::ffmpeg::Frame& frame);
  static cv::Mat ToMat(const cv::UMat& image);
  static streamer::ffmpeg::Frame ToFrame(
      const cv::UMat& image, const streamer::ffmpeg::Frame& reference);
#endif

  // Converts directly between supported CPU formats without an RGB8
  // intermediate. Output dimensions come from source, format/properties from
  // reference. Unsupported conversions and invalid arguments throw; there is
  // no device fallback. Does not modify either input.
  static streamer::ffmpeg::Frame Convert(
      const streamer::ffmpeg::Frame& source,
      const streamer::ffmpeg::Frame& reference);
};

}  // namespace mw::frame_convter

#endif  // MW_FRAME_CONVTER_OPENCV_CPU_CONVTER_H_
