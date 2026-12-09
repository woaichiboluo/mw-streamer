#include "mw/streamer/input/av_media_source.h"

#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "mw/log.h"
#include "mw/streamer/ffmpeg/error.h"
#include "mw/streamer/platform/thread.h"
#include "mw/streamer/platform/wait_signal.h"
#include "streamer/ffmpeg/sei_packet.h"
#include "streamer/input/source_video_replay.h"

namespace mw::streamer {
namespace {

const ffmpeg::StreamInfo* FindStream(const AvInputInfo& info, int index) {
  if (index < 0) return nullptr;
  for (const auto& stream : info.streams) {
    if (stream.stream_index == index) return &stream;
  }
  throw std::invalid_argument("AvMediaSource 所选轨道不存在");
}

void ValidateDecoderConfig(const AvDecoderConfig& config) {
  if (config.packet_capacity == 0 || config.frame_capacity == 0 ||
      config.thread_count < 0 ||
      config.decoder_name.find('\0') != std::string::npos) {
    throw std::invalid_argument("AvMediaSource 解码配置无效");
  }
}

const char* StateName(AvMediaSourceState state) {
  switch (state) {
    case AvMediaSourceState::kStopped:
      return "stopped";
    case AvMediaSourceState::kConnecting:
      return "connecting";
    case AvMediaSourceState::kRunning:
      return "running";
    case AvMediaSourceState::kWaitingRetry:
      return "waiting_retry";
    case AvMediaSourceState::kDraining:
      return "draining";
    case AvMediaSourceState::kEnded:
      return "ended";
    case AvMediaSourceState::kFailed:
      return "failed";
  }
  return "unknown";
}

}  // namespace

class AvMediaSource::Impl final {
 public:
  Impl(AvMediaSourceConfig config,
       const ffmpeg::HwDeviceContext* device = nullptr,
       bool discard_corrupt_video = false)
      : config_(std::move(config)),
        discard_corrupt_video_(discard_corrupt_video),
        proxy_(config_.proxy) {
    ValidateDecoderConfig(config_.video_decoder);
    ValidateDecoderConfig(config_.audio_decoder);
    if (device) device_ = device->Ref();
    if (config_.video_replay_cache_bytes > 0) {
      const auto replay_device =
          device_ ? device_->Ref()
                  : ffmpeg::HwDeviceContext(ffmpeg::HwDeviceType::kCpu);
      replay_ = std::make_unique<internal::SourceVideoReplay>(
          replay_device, config_.video_decoder,
          config_.video_replay_cache_bytes);
    }
    proxy_.SetOnStateChanged([this](const AvInputProxyStatus& status) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status.state == AvInputProxyState::kFailed && !failure_) {
          failure_ = status.error;
        }
        proxy_events_.push_back(status);
        ++revision_;
      }
      changed_.notify_all();
      if (status.state == AvInputProxyState::kFailed) {
        NotifyReadSignal();
        StopDecoders();
      }
    });
  }

  ~Impl() { Stop(); }

  void SetOnStateChanged(OnStateChanged callback) {
    if (worker_.joinable()) {
      throw std::logic_error("配置 AvMediaSource 回调前需要 Stop");
    }
    on_state_changed_ = std::move(callback);
  }

  void SetOnPacket(OnPacket callback) {
    if (worker_.joinable()) {
      throw std::logic_error("配置 AvMediaSource 回调前需要 Stop");
    }
    on_packet_ = std::move(callback);
  }

  void SetReadSignal(std::weak_ptr<internal::WaitSignal> signal) {
    {
      std::lock_guard lock(mutex_);
      read_signal_ = signal;
      if (session_) {
        if (session_->video) session_->video->SetReadSignal(signal);
        if (session_->audio) session_->audio->SetReadSignal(signal);
      }
    }
    if (const auto wake = signal.lock()) wake->Notify();
  }

  bool Start(std::string_view url) noexcept {
    if (url.empty() || url.find('\0') != std::string_view::npos ||
        url.find_first_not_of(" \t\r\n\f\v") == std::string_view::npos) {
      MW_LOG_ERROR("streamer", "AvMediaSource[{}] 启动失败: 地址无效",
                   static_cast<const void*>(this));
      return false;
    }
    if (worker_.joinable()) {
      MW_LOG_ERROR("streamer",
                   "AvMediaSource[{}] 启动失败: 重新启动前需要 Stop",
                   static_cast<const void*>(this));
      return false;
    }
    url_ = url;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = false;
      failure_ = {};
      status_ = {};
      status_.state = AvMediaSourceState::kConnecting;
      proxy_events_.clear();
      video_eof_ = false;
      audio_eof_ = false;
      final_eof_submitted_ = false;
    }
    if (replay_) replay_->Start();
    NotifyReadSignal();
    MW_LOG_INFO("streamer", "AvMediaSource [{}] 启动: loop={}",
                static_cast<const void*>(this), config_.proxy.loop);
    if (worker_.Start([this]() noexcept { Run(); })) return true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
      failure_ = {};
      status_ = {};
      proxy_events_.clear();
      video_eof_ = false;
      audio_eof_ = false;
      final_eof_submitted_ = false;
    }
    url_.clear();
    changed_.notify_all();
    NotifyReadSignal();
    return false;
  }

  AvDecoderReadResult ReadFrame(bool video) {
    const auto session = ReadSession();
    if (!session) return {};
    auto* decoder = video ? session->video.get() : session->audio.get();
    if (!decoder) return {};
    auto result = decoder->TryReadFrame();
    if (result.status == AvDecoderReadStatus::kEof) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        (video ? video_eof_ : audio_eof_) = true;
        ++revision_;
      }
      changed_.notify_all();
      MW_LOG_DEBUG("streamer", "AvMediaSource [{}] 消费 EOF: stream={}",
                   static_cast<const void*>(this), result.stream_index);
    } else if (result.status == AvDecoderReadStatus::kFrame &&
               mw::log::ShouldLog("streamer", mw::log::LogLevel::kTrace)) {
      MW_LOG_TRACE("streamer",
                   "AvMediaSource [{}] 消费帧: stream={} "
                   "pts={} time_base={}/{}",
                   static_cast<const void*>(this), result.stream_index,
                   result.frame->get()->pts, result.time_base.num,
                   result.time_base.den);
    }
    return result;
  }

  AvMediaSourceStatus status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
  }
  ffmpeg::Frame ReplayVideoFrame(std::uint64_t generation,
                                 std::uint64_t frame_index) {
    if (!replay_) throw std::logic_error("AvMediaSource 未启用视频回放缓存");
    return replay_->Decode(generation, frame_index);
  }
  void RetireVideoReplayThrough(std::uint64_t generation) {
    if (replay_) replay_->Retire(generation);
  }
  std::shared_ptr<const AvInputInfo> info() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_.info;
  }

  void RequestStop() noexcept {
    std::shared_ptr<Session> session;
    bool requested = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      requested = !stopping_;
      stopping_ = true;
      session = session_;
    }
    changed_.notify_all();
    NotifyReadSignal();
    proxy_.RequestStop();
    if (session) session->RequestStop();
    if (replay_) replay_->CloseInput();
    if (requested) {
      MW_LOG_DEBUG("streamer", "AvMediaSource [{}] 请求停止",
                   static_cast<const void*>(this));
    }
  }
  void Stop() noexcept {
    RequestStop();
    worker_.Join();
    if (replay_) replay_->Clear();
  }

 private:
  void NotifyReadSignal() {
    std::shared_ptr<internal::WaitSignal> signal;
    {
      std::lock_guard lock(mutex_);
      signal = read_signal_.lock();
    }
    if (signal) signal->Notify();
  }

  struct Session {
    ~Session() { Stop(); }
    void RequestStop() noexcept {
      if (video) video->RequestStop();
      if (audio) audio->RequestStop();
    }
    void Stop() noexcept {
      if (video) video->Stop();
      if (audio) audio->Stop();
    }
    std::shared_ptr<const AvInputInfo> description;
    // Input description at the last dispatch, used to detect reopens.
    std::shared_ptr<const AvInputInfo> dispatched_info;
    std::uint64_t generation = 0;
    std::size_t skipped_video_packets = 0;
    std::unique_ptr<AvDecoder> video;
    std::unique_ptr<AvDecoder> audio;
  };

  std::shared_ptr<Session> ReadSession() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || failure_ || status_.state == AvMediaSourceState::kEnded) {
      return {};
    }
    return session_;
  }

  void Failed(std::exception_ptr error) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!failure_) failure_ = std::move(error);
    }
    changed_.notify_all();
    NotifyReadSignal();
    // A failed track must also release delivery blocked on the other track.
    StopDecoders();
    if (replay_) replay_->RequestStop();
    proxy_.RequestStop();
  }

  void StopDecoders() noexcept {
    std::shared_ptr<Session> session;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      session = session_;
    }
    if (session) session->RequestStop();
  }

  void CheckFailure() const {
    std::exception_ptr failure;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      failure = failure_;
    }
    if (failure) std::rethrow_exception(failure);
  }

  bool Stopping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopping_;
  }

  void Publish(AvMediaSourceState state,
               const AvInputProxyStatus* connection = nullptr,
               bool force = false) {
    AvMediaSourceStatus snapshot;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if ((stopping_ || failure_) && state != AvMediaSourceState::kFailed &&
          state != AvMediaSourceState::kStopped &&
          state != AvMediaSourceState::kEnded) {
        return;
      }
      auto next = status_;
      next.state = state;
      if (connection) {
        next.retry_count = connection->retry_count;
        next.retry_delay = connection->retry_delay;
        next.error = connection->error;
        if (connection->state == AvInputProxyState::kConnected && !next.info) {
          next.info = connection->info;
        }
      } else if (state == AvMediaSourceState::kFailed) {
        next.error = failure_;
      } else {
        next.error = {};
        next.retry_count = 0;
        next.retry_delay = {};
      }
      if (!force && next.state == status_.state &&
          next.retry_count == status_.retry_count &&
          next.retry_delay == status_.retry_delay &&
          next.error == status_.error && next.info == status_.info)
        return;
      status_ = next;
      snapshot = status_;
    }
    if (state == AvMediaSourceState::kFailed &&
        mw::log::ShouldLog("streamer", mw::log::LogLevel::kError)) {
      try {
        if (snapshot.error) std::rethrow_exception(snapshot.error);
      } catch (const ffmpeg::FfmpegException& error) {
        MW_LOG_ERROR(
            "streamer", "AvMediaSource [{}] 终止失败: code={} error={}",
            static_cast<const void*>(this), error.error_code(), error.what());
      } catch (const std::exception& error) {
        MW_LOG_ERROR("streamer", "AvMediaSource [{}] 终止失败: error={}",
                     static_cast<const void*>(this), error.what());
      } catch (...) {
        MW_LOG_ERROR("streamer", "AvMediaSource [{}] 未知终止异常",
                     static_cast<const void*>(this));
      }
    } else if (state == AvMediaSourceState::kRunning ||
               state == AvMediaSourceState::kEnded ||
               state == AvMediaSourceState::kStopped) {
      MW_LOG_INFO("streamer", "AvMediaSource [{}] 状态={}",
                  static_cast<const void*>(this), StateName(state));
    } else {
      MW_LOG_DEBUG("streamer",
                   "AvMediaSource [{}] 状态={}: retries={} "
                   "retry_delay_s={}",
                   static_cast<const void*>(this), StateName(state),
                   snapshot.retry_count, snapshot.retry_delay.count());
    }
    NotifyReadSignal();
    if (!on_state_changed_) return;
    try {
      on_state_changed_(snapshot);
    } catch (const std::exception& observer_error) {
      MW_LOG_ERROR("streamer", "AvMediaSource [{}] 状态通知异常: {}",
                   static_cast<const void*>(this), observer_error.what());
    } catch (...) {
      MW_LOG_ERROR("streamer", "AvMediaSource [{}] 状态通知发生未知异常",
                   static_cast<const void*>(this));
    }
  }

  void ValidateTracks(const Session& session, const AvInputInfo& info) const {
    const auto& original = *session.description;
    if (original.video_stream_index != info.video_stream_index ||
        original.audio_stream_index != info.audio_stream_index) {
      throw std::invalid_argument("AvMediaSource 重连后的所选轨道发生改变");
    }
    for (const auto index :
         {info.video_stream_index, info.audio_stream_index}) {
      if (index < 0) continue;
      const auto& previous = *FindStream(original, index);
      const auto& current = *FindStream(info, index);
      const auto* previous_codec = previous.codec_parameters.get();
      const auto* current_codec = current.codec_parameters.get();
      // FlushBuffers does not replace the decoder's codec configuration.
      // StreamInfo equality compares media layout, not codec initialization
      // data, so validate that data before reusing the existing context.
      if (!(previous == current) ||
          previous_codec->profile != current_codec->profile ||
          previous_codec->level != current_codec->level ||
          previous_codec->extradata_size != current_codec->extradata_size ||
          (previous_codec->extradata_size > 0 &&
           std::memcmp(previous_codec->extradata, current_codec->extradata,
                       static_cast<std::size_t>(
                           previous_codec->extradata_size)) != 0)) {
        throw std::invalid_argument("AvMediaSource 重连后的轨道格式发生改变");
      }
    }
  }

  void Initialize(const std::shared_ptr<const AvInputInfo>& info,
                  std::shared_ptr<Session>& session) {
    if (!info) throw std::logic_error("AvMediaSource 缺少已打开的输入描述");
    if (session) {
      ValidateTracks(*session, *info);
      return;
    }
    auto created = std::make_shared<Session>();
    created->description = info;
    const auto on_error = [this](std::exception_ptr error) {
      Failed(std::move(error));
    };
    if (const auto* stream = FindStream(*info, info->video_stream_index)) {
      created->video =
          device_ ? std::make_unique<AvDecoder>(*stream, *device_,
                                                config_.video_decoder)
                  : std::make_unique<AvDecoder>(*stream, config_.video_decoder);
      created->video->SetOnError(on_error);
    }
    if (const auto* stream = FindStream(*info, info->audio_stream_index)) {
      created->audio =
          std::make_unique<AvDecoder>(*stream, config_.audio_decoder);
      created->audio->SetOnError(on_error);
    }
    if (!created->video && !created->audio) {
      throw std::invalid_argument("AvMediaSource 输入没有所选音视频轨道");
    }
    bool cancelled;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      session_ = created;
      if (created->video) created->video->SetReadSignal(read_signal_);
      if (created->audio) created->audio->SetReadSignal(read_signal_);
      cancelled = stopping_ || failure_;
    }
    // Cancellation before publication cannot have seen these new queues.
    if (cancelled) created->RequestStop();
    session = std::move(created);
    MW_LOG_DEBUG(
        "streamer",
        "AvMediaSource [{}] 解码链已建立: video_stream={} audio_stream={}",
        static_cast<const void*>(this), info->video_stream_index,
        info->audio_stream_index);
  }

  bool ProcessEvents(std::shared_ptr<Session>& session) {
    std::deque<AvInputProxyStatus> events;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      events.swap(proxy_events_);
    }
    bool progress = !events.empty();
    for (const auto& event : events) {
      CheckFailure();
      if (Stopping()) break;
      switch (event.state) {
        case AvInputProxyState::kConnecting:
          Publish(AvMediaSourceState::kConnecting, &event);
          break;
        case AvInputProxyState::kConnected:
          Initialize(event.info, session);
          Publish(AvMediaSourceState::kRunning, &event);
          break;
        case AvInputProxyState::kWaitingRetry:
          Publish(AvMediaSourceState::kWaitingRetry, &event);
          break;
        case AvInputProxyState::kFailed:
          CheckFailure();
          break;
        case AvInputProxyState::kEnded:
        case AvInputProxyState::kStopped:
          // Input EOF is not decoded EOF. Reads acknowledge final drain.
          break;
      }
    }
    return progress;
  }

  bool SubmitControl(const Session& session, bool reset) {
    for (auto* decoder : {session.video.get(), session.audio.get()}) {
      if (decoder &&
          !(reset ? decoder->Reset(session.generation) : decoder->PushEof())) {
        CheckFailure();
        if (const auto failure = decoder->error())
          std::rethrow_exception(failure);
        return false;
      }
    }
    return true;
  }

  bool RejectCorruptVideo(Session& session, const ffmpeg::Packet& packet,
                          const ffmpeg::CodecParameters& codec) const {
    const auto id = codec.get()->codec_id;
    if (id != AV_CODEC_ID_H264 && id != AV_CODEC_ID_HEVC) return false;
    const auto flags = packet->flags;
    const bool valid = !(flags & AV_PKT_FLAG_CORRUPT) &&
                       internal::IsValidVideoPacket(packet, codec);
    if (!valid ||
        (session.skipped_video_packets && !(flags & AV_PKT_FLAG_KEY))) {
      if (session.skipped_video_packets++ == 0)
        MW_LOG_WARNING(
            "streamer",
            "离线输入视频包损坏，跳过至下一个有效关键帧: pts={} dts={}",
            packet->pts, packet->dts);
      return true;
    }
    if (session.skipped_video_packets) {
      MW_LOG_WARNING("streamer",
                     "离线输入从关键帧恢复: pts={} skipped_video_packets={}",
                     packet->pts, session.skipped_video_packets);
      session.skipped_video_packets = 0;
    }
    return false;
  }

  bool Dispatch(std::shared_ptr<Session>& session) {
    auto result = proxy_.ReadPacketOrStateChange();
    if (result.status == AvInputReadStatus::kNull) return false;
    Initialize(result.info, session);
    CheckFailure();
    if (Stopping()) return false;
    const bool input_changed = session->dispatched_info != result.info;
    const bool reopened = input_changed && session->dispatched_info;
    if (input_changed) {
      if (reopened) ++session->generation;
      std::lock_guard lock(mutex_);
      status_.info = result.info;
      status_.generation = session->generation;
    }
    if (reopened) {
      if (replay_) replay_->Finish(session->generation - 1);
      session->skipped_video_packets = 0;
      // Every reopened input starts a new generation, including normal loops.
      // Wake observers before either blocking Reset submission. Queued frames
      // and EOF retain their own generation until consumers reach new input.
      NotifyReadSignal();
      // Both tracks must accept their ordered reset before the first new
      // packet/EOF. Each blocking submission happens exactly once.
      if (!SubmitControl(*session, true)) return false;
    }
    session->dispatched_info = result.info;
    if (result.status == AvInputReadStatus::kEof) {
      if (replay_ && session->video) replay_->Finish(session->generation);
      if (!SubmitControl(*session, false)) return false;
      MW_LOG_DEBUG("streamer", "AvMediaSource [{}] 已分发源 EOF: loop={}",
                   static_cast<const void*>(this), config_.proxy.loop);
      if (!config_.proxy.loop) {
        final_eof_submitted_ = true;
        Publish(AvMediaSourceState::kDraining);
      }
    } else {
      result.packet->source_generation_ = session->generation;
      const bool video = result.packet->get()->stream_index ==
                         session->description->video_stream_index;
      auto* decoder = video ? session->video.get() : session->audio.get();
      if (!decoder)
        throw std::logic_error("AvMediaSource Packet 缺少对应 Decoder");
      if (discard_corrupt_video_ && video &&
          RejectCorruptVideo(*session, *result.packet,
                             decoder->stream_info().codec_parameters))
        return true;
      if (on_packet_) {
        on_packet_(*result.packet);
        CheckFailure();
        if (Stopping()) return false;
      }
      if (replay_ && video) {
        replay_->Push(session->generation, decoder->stream_info(),
                      *result.packet);
      }
      if (!decoder->PushPacket(*result.packet)) {
        CheckFailure();
        if (const auto failure = decoder->error())
          std::rethrow_exception(failure);
        return false;
      }
      if (mw::log::ShouldLog("streamer", mw::log::LogLevel::kTrace)) {
        MW_LOG_TRACE("streamer",
                     "AvMediaSource [{}] 分发包: stream={} "
                     "pts={} dts={} size={}",
                     static_cast<const void*>(this),
                     result.packet->get()->stream_index,
                     result.packet->get()->pts, result.packet->get()->dts,
                     result.packet->get()->size);
      }
    }
    return true;
  }

  bool Drained(const std::shared_ptr<Session>& session) const {
    if (!final_eof_submitted_ || !session) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    return (!session->video || video_eof_) && (!session->audio || audio_eof_);
  }

  void Cleanup(std::shared_ptr<Session>& session) noexcept {
    proxy_.RequestStop();
    if (session) session->Stop();
    proxy_.Stop();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      session_.reset();
      proxy_events_.clear();
    }
    session.reset();
    MW_LOG_DEBUG("streamer", "AvMediaSource [{}] 媒体处理链已释放",
                 static_cast<const void*>(this));
  }

  void Run() noexcept {
    std::shared_ptr<Session> session;
    bool ended = false;
    try {
      // Start publishes an immediate snapshot; notify it on this worker too.
      Publish(AvMediaSourceState::kConnecting, nullptr, true);
      if (!Stopping() && !proxy_.Start(url_)) {
        throw std::runtime_error("AvMediaSource 无法启动输入代理");
      }
      while (!Stopping()) {
        std::uint64_t observed;
        {
          std::lock_guard lock(mutex_);
          observed = revision_;
        }
        CheckFailure();
        bool progress = ProcessEvents(session);
        CheckFailure();
        if (Stopping()) break;
        if (Drained(session)) {
          ended = true;
          break;
        }
        if (!final_eof_submitted_) progress |= Dispatch(session);
        if (!progress && final_eof_submitted_) {
          std::unique_lock<std::mutex> lock(mutex_);
          changed_.wait(lock, [this, observed] {
            return stopping_ || failure_ || revision_ != observed ||
                   !proxy_events_.empty();
          });
        }
      }
    } catch (...) {
      Failed(std::current_exception());
    }
    std::exception_ptr failure;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      failure = failure_;
    }
    if (failure) Publish(AvMediaSourceState::kFailed);
    Cleanup(session);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      failure = failure_;
    }
    if (failure)
      Publish(AvMediaSourceState::kFailed);
    else
      Publish(ended ? AvMediaSourceState::kEnded
                    : AvMediaSourceState::kStopped);
  }

  AvMediaSourceConfig config_;
  const bool discard_corrupt_video_;
  std::optional<ffmpeg::HwDeviceContext> device_;
  std::unique_ptr<internal::SourceVideoReplay> replay_;
  AvInputProxy proxy_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::uint64_t revision_ = 0;
  bool stopping_ = false;
  std::exception_ptr failure_;
  AvMediaSourceStatus status_;
  std::deque<AvInputProxyStatus> proxy_events_;
  std::shared_ptr<Session> session_;
  bool video_eof_ = false;
  bool audio_eof_ = false;
  // Written only by the dispatcher after successfully submitting packet EOF.
  bool final_eof_submitted_ = false;
  OnStateChanged on_state_changed_;
  OnPacket on_packet_;
  std::weak_ptr<internal::WaitSignal> read_signal_;
  std::string url_;
  Thread worker_;
};

AvMediaSource::AvMediaSource(AvMediaSourceConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}
AvMediaSource::AvMediaSource(const ffmpeg::HwDeviceContext& device,
                             AvMediaSourceConfig config)
    : AvMediaSource(device, std::move(config), false) {}
AvMediaSource::AvMediaSource(const ffmpeg::HwDeviceContext& device,
                             AvMediaSourceConfig config,
                             bool discard_corrupt_video)
    : impl_(std::make_unique<Impl>(std::move(config), &device,
                                   discard_corrupt_video)) {}
AvMediaSource::~AvMediaSource() = default;
void AvMediaSource::SetOnStateChanged(OnStateChanged callback) {
  impl_->SetOnStateChanged(std::move(callback));
}
void AvMediaSource::SetOnPacket(OnPacket callback) {
  impl_->SetOnPacket(std::move(callback));
}
void AvMediaSource::SetReadSignal(std::weak_ptr<internal::WaitSignal> signal) {
  impl_->SetReadSignal(std::move(signal));
}
bool AvMediaSource::Start(std::string_view url) noexcept {
  return impl_->Start(url);
}
AvDecoderReadResult AvMediaSource::TryReadVideo() {
  return impl_->ReadFrame(true);
}
AvDecoderReadResult AvMediaSource::TryReadAudio() {
  return impl_->ReadFrame(false);
}
ffmpeg::Frame AvMediaSource::ReplayVideoFrame(std::uint64_t generation,
                                              std::uint64_t frame_index) {
  return impl_->ReplayVideoFrame(generation, frame_index);
}
void AvMediaSource::RetireVideoReplayThrough(std::uint64_t generation) {
  impl_->RetireVideoReplayThrough(generation);
}
AvMediaSourceStatus AvMediaSource::status() const { return impl_->status(); }
std::shared_ptr<const AvInputInfo> AvMediaSource::info() const {
  return impl_->info();
}
void AvMediaSource::RequestStop() noexcept { impl_->RequestStop(); }
void AvMediaSource::Stop() noexcept { impl_->Stop(); }

}  // namespace mw::streamer
