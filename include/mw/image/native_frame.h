#ifndef MW_IMAGE_NATIVE_FRAME_H_
#define MW_IMAGE_NATIVE_FRAME_H_

#include "mw/image/image.h"
#include "mw/streamer/ffmpeg/frame.h"

namespace mw::image {
#if MW_CONVTER_ENABLE_GPUMAT
// Retains a read-only NV12/P010 frame without conversion. Requires its CUDA
// context to be current and a ready, reference-counted source. Invalid layouts,
// devices or color metadata throw std::invalid_argument.
MW_FRAME_CONVTER_API Image WrapCudaFrame(const streamer::ffmpeg::Frame& frame);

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
#if MW_CONVTER_ENABLE_GPUMAT || (MW_CONVTER_ENABLE_UMAT && MW_ENABLE_RKMPP)
// Read-only full hardware frame borrowed from Image. Retain Image or take
// Frame::Ref() until all device reads have completed.
MW_FRAME_CONVTER_API const streamer::ffmpeg::Frame& AsNativeFrame(
    const Image& image);
// Absolute luma coordinates within AsNativeFrame, including nested crops.
MW_FRAME_CONVTER_API ImageRect NativeFrameRoi(const Image& image);
#endif
}  // namespace mw::image

#endif  // MW_IMAGE_NATIVE_FRAME_H_
