#include "streamer/recorder/audio_transcoder.h"

#include <stdexcept>
#include <utility>

#include "mw/streamer/encoder/av_encoder_config.h"
#include "mw/streamer/ffmpeg/error.h"

namespace mw::streamer::internal {
namespace {

using ffmpeg::FfmpegException;

ffmpeg::CodecContext OpenDecoder(const ffmpeg::StreamInfo& source) {
  const auto* parameters = source.codec_parameters.get();
  const auto* codec = avcodec_find_decoder(parameters->codec_id);
  if (!codec)
    throw FfmpegException(AVERROR_DECODER_NOT_FOUND, "查找录像音频解码器");
  ffmpeg::CodecContext decoder(codec);
  FfmpegException::throwIfError(
      avcodec_parameters_to_context(decoder.get(), parameters),
      "配置录像音频解码器");
  decoder.get()->pkt_timebase = source.time_base;
  FfmpegException::throwIfError(avcodec_open2(decoder.get(), codec, nullptr),
                                "打开录像音频解码器");
  return decoder;
}

ffmpeg::CodecContext OpenAacEncoder(int source_channels) {
  const auto* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
  if (!codec)
    throw FfmpegException(AVERROR_ENCODER_NOT_FOUND, "查找录像 AAC 编码器");
  ffmpeg::CodecContext encoder(codec);
  const AvEncoderConfig defaults;
  auto* context = encoder.get();
  context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  context->profile = AV_PROFILE_AAC_LOW;
  context->sample_fmt = defaults.audio_sample_format;
  context->sample_rate = defaults.audio_sample_rate;
  context->time_base = {1, context->sample_rate};
  context->bit_rate = defaults.audio_bit_rate;
  av_channel_layout_default(&context->ch_layout, source_channels == 1 ? 1 : 2);
  FfmpegException::throwIfError(avcodec_open2(context, codec, nullptr),
                                "打开录像 AAC 编码器");
  return encoder;
}

}  // namespace

AudioTranscoder::AudioTranscoder(const ffmpeg::StreamInfo& source)
    : stream_index_(source.stream_index),
      source_time_base_(source.time_base),
      decoder_(OpenDecoder(source)),
      encoder_(OpenAacEncoder(decoder_.get()->ch_layout.nb_channels)) {
  const auto* context = encoder_.get();
  AudioResamplerConfig config;
  config.sample_rate = context->sample_rate;
  config.sample_format = context->sample_fmt;
  config.channel_layout = context->ch_layout;
  config.output_samples_per_frame = context->frame_size;
  resampler_ = std::make_unique<AudioResampler>(config);
}

ffmpeg::StreamInfo AudioTranscoder::stream() const {
  return ffmpeg::StreamInfo::FromCodecContext(*encoder_.get(), stream_index_);
}

void AudioTranscoder::Write(const ffmpeg::Packet& packet,
                            const OnPacket& output) {
  Decode(packet.get(), output);
}

void AudioTranscoder::Finish(const OnPacket& output) {
  Decode(nullptr, output);
  Resample({AvDecoderReadStatus::kEof, {}, stream_index_, source_time_base_},
           output);
  Encode(nullptr, output);
}

void AudioTranscoder::Decode(const AVPacket* packet, const OnPacket& output) {
  FfmpegException::throwIfError(avcodec_send_packet(decoder_.get(), packet),
                                "提交录像音频包");
  for (;;) {
    ffmpeg::Frame frame;
    const int result = avcodec_receive_frame(decoder_.get(), frame.get());
    if (result == AVERROR_EOF || result == AVERROR(EAGAIN)) return;
    FfmpegException::throwIfError(result, "解码录像音频");
    frame->pts = frame->best_effort_timestamp;
    frame->time_base = source_time_base_;
    Resample({AvDecoderReadStatus::kFrame, std::move(frame), stream_index_,
              source_time_base_},
             output);
  }
}

void AudioTranscoder::Resample(const AvDecoderReadResult& input,
                               const OnPacket& output) {
  if (!resampler_->TryPushFrame(input))
    throw std::logic_error("录像音频重采样输入未排空");
  for (;;) {
    const auto converted = resampler_->TryReadFrame();
    if (converted.status != AvDecoderReadStatus::kFrame) return;
    Encode(converted.frame->get(), output);
  }
}

void AudioTranscoder::Encode(const AVFrame* frame, const OnPacket& output) {
  auto* context = encoder_.get();
  FfmpegException::throwIfError(avcodec_send_frame(context, frame),
                                "提交录像 AAC 音频帧");
  for (;;) {
    ffmpeg::Packet packet;
    const int result = avcodec_receive_packet(context, packet.get());
    if (result == AVERROR_EOF || result == AVERROR(EAGAIN)) return;
    FfmpegException::throwIfError(result, "编码录像 AAC 音频");
    packet->stream_index = stream_index_;
    packet->time_base = context->time_base;
    output(std::move(packet));
  }
}

}  // namespace mw::streamer::internal
