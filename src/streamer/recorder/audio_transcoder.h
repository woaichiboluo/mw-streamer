#ifndef MW_SRC_STREAMER_RECORDER_AUDIO_TRANSCODER_H_
#define MW_SRC_STREAMER_RECORDER_AUDIO_TRANSCODER_H_

#include <functional>
#include <memory>

#include "mw/streamer/ffmpeg/codec_context.h"
#include "mw/streamer/ffmpeg/packet.h"
#include "mw/streamer/ffmpeg/stream_info.h"
#include "mw/streamer/filter/audio_resampler.h"

namespace mw::streamer::internal {

// Runs serially on the recorder's writer thread and preserves source time.
class AudioTranscoder final {
 public:
  using OnPacket = std::function<void(ffmpeg::Packet)>;

  explicit AudioTranscoder(const ffmpeg::StreamInfo& source);
  AudioTranscoder(const AudioTranscoder&) = delete;
  AudioTranscoder& operator=(const AudioTranscoder&) = delete;
  ffmpeg::StreamInfo stream() const;
  void Write(const ffmpeg::Packet& packet, const OnPacket& output);
  void Finish(const OnPacket& output);

 private:
  void Decode(const AVPacket* packet, const OnPacket& output);
  void Resample(const AvDecoderReadResult& input, const OnPacket& output);
  void Encode(const AVFrame* frame, const OnPacket& output);

  const int stream_index_;
  const AVRational source_time_base_;
  ffmpeg::CodecContext decoder_;
  ffmpeg::CodecContext encoder_;
  std::unique_ptr<AudioResampler> resampler_;
};

}  // namespace mw::streamer::internal

#endif  // MW_SRC_STREAMER_RECORDER_AUDIO_TRANSCODER_H_
