#ifndef MW_SRC_IMAGE_NATIVE_FRAME_H_
#define MW_SRC_IMAGE_NATIVE_FRAME_H_

#include "mw/image/native_frame.h"

namespace mw::image::internal {
Image WrapNativeFrame(const streamer::ffmpeg::Frame& frame);
streamer::ffmpeg::Frame CloneNativeFrame(const streamer::ffmpeg::Frame& frame);
}  // namespace mw::image::internal

#endif  // MW_SRC_IMAGE_NATIVE_FRAME_H_
