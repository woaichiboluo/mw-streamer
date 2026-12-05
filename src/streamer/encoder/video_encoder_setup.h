#ifndef MW_STREAMER_SRC_STREAMER_ENCODER_VIDEO_ENCODER_SETUP_H_
#define MW_STREAMER_SRC_STREAMER_ENCODER_VIDEO_ENCODER_SETUP_H_

#include <memory>

#include "mw/streamer/encoder/av_encoder_config.h"
#include "mw/streamer/ffmpeg/codec_context.h"
#include "mw/streamer/ffmpeg/frame.h"
#include "mw/streamer/ffmpeg/hw_device_context.h"
#include "mw/streamer/ffmpeg/packet.h"

namespace mw::streamer::internal {

// Request opaque propagation when the caller tracks the identity of submitted
// frames. Callers that require propagation must check the opened context flag.
std::unique_ptr<ffmpeg::CodecContext> OpenVideoEncoder(
    const AvEncoderConfig& config, const ffmpeg::HwDeviceContext& device,
    bool copy_opaque);

ffmpeg::Frame PrepareVideoFrame(const AVCodecContext& context,
                                const ffmpeg::Frame& source);
void ValidateTiming(const ffmpeg::Frame& frame);
ffmpeg::Frame FrameInTimeBase(const ffmpeg::Frame& frame, AVRational time_base);

void AttachEncoderSei(AVCodecContext& context, ffmpeg::Frame& frame);
void WriteEncoderSei(const AVCodecContext& context, ffmpeg::Packet& packet);

}  // namespace mw::streamer::internal

#endif  // MW_STREAMER_SRC_STREAMER_ENCODER_VIDEO_ENCODER_SETUP_H_
