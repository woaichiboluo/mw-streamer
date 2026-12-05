#ifndef MW_SRC_STREAMER_DECODER_VIDEO_DECODER_SETUP_H_
#define MW_SRC_STREAMER_DECODER_VIDEO_DECODER_SETUP_H_

#include "mw/streamer/decoder/av_decoder.h"
#include "mw/streamer/ffmpeg/codec_context.h"

namespace mw::streamer::internal {

ffmpeg::CodecContext OpenDecoder(const ffmpeg::StreamInfo& stream,
                                 const AvDecoderConfig& config,
                                 const ffmpeg::HwDeviceContext* device,
                                 bool copy_opaque);

}  // namespace mw::streamer::internal

#endif  // MW_SRC_STREAMER_DECODER_VIDEO_DECODER_SETUP_H_
