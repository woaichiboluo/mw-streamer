#ifndef MW_FRAME_CONVTER_IMAGE_CONVTER_H_
#define MW_FRAME_CONVTER_IMAGE_CONVTER_H_

#include "mw/image/stream.h"
#include "mw/streamer/ffmpeg/frame.h"

namespace mw::frame_convter {

// Invalid inputs or incompatible backends throw std::invalid_argument.
// Stream and Image must match the converter backend.
// Keep the converter, input and output alive until stream completion. Release
// all pool-backed images before destroying their CUDA converter.
class MW_FRAME_CONVTER_API ImageConvter {
 public:
  virtual ~ImageConvter() = default;
  virtual image::ImageBackend backend() const noexcept = 0;
  // Direct Frame-to-Frame rendering. Inherits the source frame properties.
  virtual streamer::ffmpeg::Frame Allocate(
      const streamer::ffmpeg::Frame& reference, int width, int height) = 0;
  // Uninitialized BGR render target suitable for ToFrame. Write into the
  // supplied storage to retain the hardware backing.
  virtual image::Image AllocateImage(int width, int height) = 0;
  // Retain a ready, reference-counted native frame read-only without copying
  // or queuing work. The image may outlive the source and converter.
  virtual image::Image ToImage(const streamer::ffmpeg::Frame& source,
                               image::Stream& stream) = 0;
  // Full native images retain the original pixels and properties. The
  // reference format must match. Native ROIs are rejected. BGR images
  // inherit the reference properties during conversion.
  virtual streamer::ffmpeg::Frame ToFrame(
      const image::Image& pixels, const streamer::ffmpeg::Frame& reference,
      image::Stream& stream) = 0;

  // Convert to BGR U8C3 on the supplied stream.
  virtual image::Image ToBgrImage(const streamer::ffmpeg::Frame& source,
                                  image::Stream& stream) = 0;

  ImageConvter(const ImageConvter&) = delete;
  ImageConvter& operator=(const ImageConvter&) = delete;

 protected:
  ImageConvter() = default;
};

}  // namespace mw::frame_convter

#endif  // MW_FRAME_CONVTER_IMAGE_CONVTER_H_
