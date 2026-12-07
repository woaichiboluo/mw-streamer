#include "mw/streamer/recorder/recorder.h"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

extern "C" {
#include <libavformat/avformat.h>
}

#include "mw/log.h"
#include "mw/streamer/platform/thread.h"
#include "streamer/recorder/audio_transcoder.h"
#include "streamer/recorder/packet_file_writer.h"

namespace mw::streamer {
namespace {

void Validate(const std::vector<ffmpeg::StreamInfo>& streams,
              const RecorderConfig& config) {
  if (config.path.empty() || config.path.find('\0') != std::string::npos ||
      config.path.find("://") != std::string::npos ||
      config.max_queue_bytes == 0) {
    throw std::invalid_argument("Recorder 需要本地路径和非零队列上限");
  }
  const auto extension = std::filesystem::u8path(config.path).extension();
  if (extension != ".mp4" && extension != ".m3u8") {
    throw std::invalid_argument("Recorder 路径需要 .mp4 或 .m3u8 扩展名");
  }
  if (config.hls_event_playlist && extension != ".m3u8")
    throw std::invalid_argument("Recorder 的 EVENT 播放列表需要 .m3u8 路径");
  if (streams.empty() || streams.size() > 2)
    throw std::invalid_argument("Recorder 需要一至两条音视频轨道");
  bool video = false;
  bool audio = false;
  for (std::size_t i = 0; i < streams.size(); ++i) {
    streams[i].Validate();
    const auto* codec = streams[i].codec_parameters.get();
    if (codec->codec_type == AVMEDIA_TYPE_VIDEO && !video &&
        (codec->codec_id == AV_CODEC_ID_H264 ||
         codec->codec_id == AV_CODEC_ID_HEVC)) {
      video = true;
    } else if (codec->codec_type == AVMEDIA_TYPE_AUDIO && !audio) {
      audio = true;
    } else {
      throw std::invalid_argument(
          "Recorder 最多支持一路 H264/H265 视频和一路音频");
    }
    for (std::size_t j = 0; j < i; ++j) {
      if (streams[i].stream_index == streams[j].stream_index)
        throw std::invalid_argument("Recorder 轨道索引重复");
    }
  }
}

std::size_t PacketBytes(const AVPacket& packet) {
  std::size_t bytes = sizeof(AVPacket) + static_cast<std::size_t>(packet.size);
  for (int i = 0; i < packet.side_data_elems; ++i)
    bytes += packet.side_data[i].size;
  return bytes;
}

bool CanCopyAudio(const AVCodecParameters& codec, bool hls) {
  if (hls) {
    // The MPEG-TS muxer does not expose its supported audio IDs through
    // avformat_query_codec().
    switch (codec.codec_id) {
      case AV_CODEC_ID_AAC:
        // Raw AAC needs AudioSpecificConfig for FFmpeg to add ADTS headers.
        return codec.extradata_size > 0;
      case AV_CODEC_ID_MP2:
      case AV_CODEC_ID_MP3:
      case AV_CODEC_ID_AAC_LATM:
      case AV_CODEC_ID_AC3:
      case AV_CODEC_ID_EAC3:
      case AV_CODEC_ID_DTS:
      case AV_CODEC_ID_OPUS:
        return true;
      default:
        return false;
    }
  }
  const auto* format = av_guess_format("mp4", nullptr, nullptr);
  if (!format) throw std::runtime_error("Recorder 找不到 MP4 封装器");
  return avformat_query_codec(format, codec.codec_id, FF_COMPLIANCE_NORMAL) > 0;
}

void WritePlaylistStart(const std::filesystem::path& playlist, double seconds) {
  std::ifstream input(playlist, std::ios::binary);
  if (!input) throw std::runtime_error("Recorder 无法打开 HLS 播放列表");
  std::string contents{std::istreambuf_iterator<char>(input), {}};
  input.close();
  const auto header_end = contents.find('\n');
  if (header_end == std::string::npos || contents.compare(0, 7, "#EXTM3U") != 0)
    throw std::runtime_error("Recorder HLS 播放列表缺少标头");
  contents.insert(
      header_end + 1,
      fmt::format("#EXT-X-START:TIME-OFFSET={:.6f},PRECISE=YES\n", seconds));
  auto temporary = playlist;
  temporary += ".start.tmp";
  try {
    std::ofstream output(temporary, std::ios::binary);
    output.write(contents.data(),
                 static_cast<std::streamsize>(contents.size()));
    output.close();
    if (!output) throw std::runtime_error("Recorder 无法写入 HLS 播放起点");
    std::filesystem::rename(temporary, playlist);
  } catch (...) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    throw;
  }
}

}  // namespace

class Recorder::Impl final {
 public:
  void SetOnError(OnError callback) {
    auto stored =
        callback ? std::make_shared<OnError>(std::move(callback)) : nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    on_error_ = std::move(stored);
  }

  bool Start(const std::vector<ffmpeg::StreamInfo>& streams,
             RecorderConfig config) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (worker_.joinable()) return false;
    Validate(streams, config);
    streams_ = streams;
    config_ = std::move(config);
    status_ = {};
    status_.state = RecorderState::kRunning;
    last_warning_ = {};
    MW_LOG_DEBUG(
        "streamer",
        "Recorder 启动配置: instance={} path={} tracks={} max_queue_bytes={}",
        static_cast<const void*>(this), config_.path, streams_.size(),
        config_.max_queue_bytes);
    if (!worker_.Start([this] { Run(); })) {
      status_.state = RecorderState::kFailed;
      status_.error = "Recorder 无法创建写入线程";
      return false;
    }
    return true;
  }

  bool TrySubmitPacket(const ffmpeg::Packet& packet) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (status_.state != RecorderState::kRunning) return false;
    const auto* raw = packet.get();
    if (!raw || raw->size <= 0 || !raw->data ||
        (raw->dts == AV_NOPTS_VALUE && raw->pts == AV_NOPTS_VALUE) ||
        std::none_of(streams_.begin(), streams_.end(), [&](const auto& info) {
          return info.stream_index == raw->stream_index;
        })) {
      throw std::invalid_argument("Recorder 编码包、时间戳或轨道索引无效");
    }
    const auto bytes = PacketBytes(*raw);
    if (bytes > config_.max_queue_bytes - status_.queue_bytes) {
      const auto dropped = ++status_.dropped_packets;
      const auto now = std::chrono::steady_clock::now();
      const bool warn =
          dropped == 1 || now - last_warning_ >= std::chrono::seconds(5);
      if (warn) last_warning_ = now;
      lock.unlock();
      if (warn)
        MW_LOG_WARNING("streamer",
                       "Recorder 队列已满，丢弃当前包: instance={} dropped={}",
                       static_cast<const void*>(this), dropped);
      return false;
    }
    queue_.push_back(packet.Ref());
    status_.queue_bytes += bytes;
    MW_LOG_TRACE("streamer",
                 "Recorder 投递包: instance={} stream={} pts={} dts={} "
                 "time_base={}/{} size={} queue={} queue_bytes={}",
                 static_cast<const void*>(this), raw->stream_index, raw->pts,
                 raw->dts, raw->time_base.num, raw->time_base.den, raw->size,
                 queue_.size(), status_.queue_bytes);
    lock.unlock();
    ready_.notify_one();
    return true;
  }

  RecorderStatus status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
  }

  void Drain() noexcept {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (status_.state == RecorderState::kRunning) {
        status_.state = RecorderState::kStopping;
        MW_LOG_DEBUG("streamer",
                     "Recorder 开始排空: instance={} queue={} queue_bytes={}",
                     static_cast<const void*>(this), queue_.size(),
                     status_.queue_bytes);
      }
    }
    ready_.notify_one();
  }

  void Stop() noexcept {
    Drain();
    worker_.Join();
  }

 private:
  void Run() noexcept {
    try {
      auto output_streams = streams_;
      const auto path = std::filesystem::u8path(config_.path);
      const bool hls = path.extension() == ".m3u8";
      const auto video = std::find_if(
          streams_.begin(), streams_.end(), [](const auto& stream) {
            return stream.codec_parameters.get()->codec_type ==
                   AVMEDIA_TYPE_VIDEO;
          });
      const ffmpeg::StreamInfo* audio_source = nullptr;
      std::optional<internal::AudioTranscoder> audio;
      for (std::size_t i = 0; i < streams_.size(); ++i) {
        const auto& source = streams_[i];
        const auto* codec = source.codec_parameters.get();
        if (codec->codec_type != AVMEDIA_TYPE_AUDIO ||
            CanCopyAudio(*codec, hls)) {
          continue;
        }
        audio_source = &source;
        audio.emplace(source);
        output_streams[i] = audio->stream();
        MW_LOG_INFO("streamer",
                    "Recorder 录制音频转码: stream={} codec={} -> aac",
                    source.stream_index, avcodec_get_name(codec->codec_id));
      }
      internal::PacketFileWriter writer(output_streams, config_.path, false,
                                        config_.hls_event_playlist);
      constexpr AVRational kTsTimeBase{1, 90000};
      std::optional<std::int64_t> playlist_origin;
      std::optional<std::int64_t> first_presentable;
      bool video_has_preroll = false;
      const internal::AudioTranscoder::OnPacket write =
          [&](ffmpeg::Packet packet) {
            if (hls && video != streams_.end() &&
                packet->pts != AV_NOPTS_VALUE) {
              const auto stream = std::find_if(
                  output_streams.begin(), output_streams.end(),
                  [&](const auto& item) {
                    return item.stream_index == packet->stream_index;
                  });
              const auto pts =
                  av_rescale_q(packet->pts, stream->time_base, kTsTimeBase);
              if (!playlist_origin || pts < *playlist_origin)
                playlist_origin = pts;
              if (packet->stream_index == video->stream_index) {
                if (packet->pts < 0) {
                  video_has_preroll = true;
                } else if (!(packet->flags & AV_PKT_FLAG_DISCARD) &&
                           (!first_presentable || pts < *first_presentable)) {
                  first_presentable = pts;
                }
              }
            }
            writer.Write(std::move(packet));
            std::lock_guard<std::mutex> lock(mutex_);
            ++status_.written_packets;
            MW_LOG_TRACE("streamer",
                         "Recorder 完成写包: instance={} written={} queue={} "
                         "queue_bytes={}",
                         static_cast<const void*>(this),
                         status_.written_packets, queue_.size(),
                         status_.queue_bytes);
          };
      MW_LOG_INFO("streamer", "Recorder 开始录像: instance={} path={}",
                  static_cast<const void*>(this), config_.path);
      for (;;) {
        std::optional<ffmpeg::Packet> packet;
        {
          std::unique_lock<std::mutex> lock(mutex_);
          ready_.wait(lock, [this] {
            return !queue_.empty() || status_.state != RecorderState::kRunning;
          });
          if (queue_.empty()) break;
          status_.queue_bytes -= PacketBytes(*queue_.front().get());
          packet.emplace(std::move(queue_.front()));
          queue_.pop_front();
          MW_LOG_TRACE("streamer",
                       "Recorder 开始写包: instance={} stream={} pts={} dts={} "
                       "time_base={}/{} size={} queue={} queue_bytes={}",
                       static_cast<const void*>(this), (*packet)->stream_index,
                       (*packet)->pts, (*packet)->dts, (*packet)->time_base.num,
                       (*packet)->time_base.den, (*packet)->size, queue_.size(),
                       status_.queue_bytes);
        }
        if (audio_source &&
            (*packet)->stream_index == audio_source->stream_index) {
          audio->Write(*packet, write);
        } else {
          write(std::move(*packet));
        }
      }
      if (audio) audio->Finish(write);
      writer.Finish();
      if (video_has_preroll && first_presentable) {
        const double offset = (static_cast<double>(*first_presentable) -
                               static_cast<double>(*playlist_origin)) *
                              av_q2d(kTsTimeBase);
        WritePlaylistStart(path, offset);
      }
      {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.state = RecorderState::kStopped;
        MW_LOG_DEBUG("streamer",
                     "Recorder 排空完成: instance={} written={} dropped={} "
                     "queue_bytes={}",
                     static_cast<const void*>(this), status_.written_packets,
                     status_.dropped_packets, status_.queue_bytes);
      }
      MW_LOG_INFO("streamer", "Recorder 结束录像: instance={} path={}",
                  static_cast<const void*>(this), config_.path);
    } catch (const std::exception& error) {
      Fail(std::current_exception(), error.what());
    } catch (...) {
      Fail(std::current_exception(), "Recorder 未知写入错误");
    }
  }

  void Fail(std::exception_ptr exception, const char* error) noexcept {
    std::deque<ffmpeg::Packet> discarded;
    std::shared_ptr<OnError> callback;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      status_.state = RecorderState::kFailed;
      status_.error = error;
      status_.queue_bytes = 0;
      queue_.swap(discarded);
      MW_LOG_DEBUG(
          "streamer",
          "Recorder 失败清理: instance={} discarded={} written={} dropped={}",
          static_cast<const void*>(this), discarded.size(),
          status_.written_packets, status_.dropped_packets);
      callback = on_error_;
    }
    discarded.clear();
    MW_LOG_ERROR("streamer", "Recorder 录像失败: instance={} path={} error={}",
                 static_cast<const void*>(this), config_.path, error);
    if (callback) {
      try {
        (*callback)(std::move(exception));
      } catch (const std::exception& callback_error) {
        MW_LOG_WARNING("streamer", "Recorder OnError 回调异常: {}",
                       callback_error.what());
      } catch (...) {
        MW_LOG_WARNING("streamer", "Recorder OnError 回调发生未知异常");
      }
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<ffmpeg::Packet> queue_;
  std::vector<ffmpeg::StreamInfo> streams_;
  RecorderConfig config_;
  RecorderStatus status_;
  std::shared_ptr<OnError> on_error_;
  std::chrono::steady_clock::time_point last_warning_{};
  Thread worker_;
};

Recorder::Recorder() : impl_(std::make_unique<Impl>()) {}
Recorder::~Recorder() { Stop(); }

void Recorder::SetOnError(OnError callback) {
  impl_->SetOnError(std::move(callback));
}

bool Recorder::Start(const std::vector<ffmpeg::StreamInfo>& streams,
                     RecorderConfig config) {
  return impl_->Start(streams, std::move(config));
}

bool Recorder::TrySubmitPacket(const ffmpeg::Packet& packet) {
  return impl_->TrySubmitPacket(packet);
}

RecorderStatus Recorder::status() const { return impl_->status(); }

void Recorder::Drain() noexcept { impl_->Drain(); }

void Recorder::Stop() noexcept { impl_->Stop(); }

}  // namespace mw::streamer
