#ifndef MW_IMAGE_NATIVE_FRAME_H_
#define MW_IMAGE_NATIVE_FRAME_H_

#include "mw/image/image.h"
#include "mw/streamer/ffmpeg/frame.h"

namespace mw::image {
#if MW_CONVTER_ENABLE_GPUMAT
// Affine rows in B,G,R order applied to native Y,U,V codes and a constant 1.
// Chroma offsets are in luma pixels. Safe to query concurrently on a retained
// CUDA image. Throws std::invalid_argument for other images.
struct CudaFrameColor {
  float matrix[3][4];
  float chroma_x, chroma_y;
  bool p010;
};
MW_FRAME_CONVTER_API CudaFrameColor GetCudaFrameColor(const Image& image);
#endif
// Read-only full frame borrowed from Image. Retain Image or take
// Frame::Ref() until all device reads have completed.
MW_FRAME_CONVTER_API const streamer::ffmpeg::Frame& AsNativeFrame(
    const Image& image);
// Absolute pixel coordinates within AsNativeFrame, including nested crops.
MW_FRAME_CONVTER_API ImageRect NativeFrameRoi(const Image& image);
}  // namespace mw::image

#endif  // MW_IMAGE_NATIVE_FRAME_H_
