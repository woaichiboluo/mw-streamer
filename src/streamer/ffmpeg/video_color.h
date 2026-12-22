#ifndef MW_SRC_STREAMER_FFMPEG_VIDEO_COLOR_H_
#define MW_SRC_STREAMER_FFMPEG_VIDEO_COLOR_H_

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}

namespace mw::streamer::internal {

// Only the owned frame header changes, never the shared pixels.
inline void FillVideoColorDefaults(AVFrame& frame) {
  if (frame.color_range != AVCOL_RANGE_UNSPECIFIED &&
      frame.colorspace != AVCOL_SPC_UNSPECIFIED &&
      frame.chroma_location != AVCHROMA_LOC_UNSPECIFIED)
    return;
  auto format = static_cast<AVPixelFormat>(frame.format);
  if (frame.hw_frames_ctx && frame.hw_frames_ctx->data) {
    format =
        reinterpret_cast<const AVHWFramesContext*>(frame.hw_frames_ctx->data)
            ->sw_format;
  }
  const auto* desc = av_pix_fmt_desc_get(format);
  if (!desc || (desc->flags & AV_PIX_FMT_FLAG_HWACCEL)) return;
  const bool rgb = (desc->flags & AV_PIX_FMT_FLAG_RGB) != 0;
  if (frame.color_range == AVCOL_RANGE_UNSPECIFIED) {
    const bool full =
        rgb || format == AV_PIX_FMT_YUVJ420P || format == AV_PIX_FMT_YUVJ422P ||
        format == AV_PIX_FMT_YUVJ444P || format == AV_PIX_FMT_YUVJ440P ||
        format == AV_PIX_FMT_YUVJ411P;
    frame.color_range = full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  }
  if (desc->nb_components < 3) return;
  if (frame.colorspace == AVCOL_SPC_UNSPECIFIED)
    frame.colorspace = rgb ? AVCOL_SPC_RGB : AVCOL_SPC_BT709;
  if (!rgb && (desc->log2_chroma_w || desc->log2_chroma_h) &&
      frame.chroma_location == AVCHROMA_LOC_UNSPECIFIED)
    frame.chroma_location = AVCHROMA_LOC_LEFT;
}

}  // namespace mw::streamer::internal

#endif  // MW_SRC_STREAMER_FFMPEG_VIDEO_COLOR_H_
