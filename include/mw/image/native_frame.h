#ifndef MW_IMAGE_NATIVE_FRAME_H_
#define MW_IMAGE_NATIVE_FRAME_H_

#include "mw/image/image.h"
#include "mw/streamer/ffmpeg/frame.h"

namespace mw::image {
#if MW_CONVTER_ENABLE_UMAT && MW_ENABLE_RKMPP
// Read-only full hardware frame borrowed from Image. Retain Image or take
// Frame::Ref() until all device reads have completed.
MW_FRAME_CONVTER_API const streamer::ffmpeg::Frame& AsNativeFrame(
    const Image& image);
// Absolute luma coordinates within AsNativeFrame, including nested crops.
MW_FRAME_CONVTER_API ImageRect NativeFrameRoi(const Image& image);
#endif
}  // namespace mw::image

#endif  // MW_IMAGE_NATIVE_FRAME_H_
