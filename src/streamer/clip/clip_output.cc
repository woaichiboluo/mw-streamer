#include "streamer/clip/clip_output.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <filesystem>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <libavutil/mathematics.h>
}

#include "mw/log.h"
#include "streamer/recorder/packet_file_writer.h"

namespace mw::streamer::internal {
namespace {

constexpr AVRational kMicroseconds{1, 1000000};
constexpr std::size_t kMaxOutstandingClips = 64;

std::int64_t Microseconds(std::int64_t pts, AVRational time_base) {
  if (pts == AV_NOPTS_VALUE || time_base.num <= 0 || time_base.den <= 0)
    throw std::invalid_argument("剪辑时间戳或时间基无效");
  const auto result = av_rescale_q(pts, time_base, kMicroseconds);
  if (result == AV_NOPTS_VALUE ||
      result == std::numeric_limits<std::int64_t>::max())
    throw std::invalid_argument("剪辑时间戳超出范围");
  return result;
}

std::int64_t Add(std::int64_t left, std::int64_t right) {
  if ((right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) ||
      (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right))
    throw std::invalid_argument("剪辑时间范围溢出");
  return left + right;
}

std::int64_t Duration(std::chrono::milliseconds duration) {
  if (duration.count() < 0 ||
      duration.count() > std::numeric_limits<std::int64_t>::max() / 1000)
    throw std::invalid_argument("剪辑时长无效");
  return duration.count() * 1000;
}

bool RandomAccessNal(AVCodecID codec, const std::uint8_t* data,
                     std::size_t size) {
  if (codec == AV_CODEC_ID_H264) return size >= 1 && (data[0] & 0x1f) == 5;
  if (codec == AV_CODEC_ID_HEVC && size >= 2) {
    const auto type = (data[0] >> 1) & 0x3f;
    return type == 19 || type == 20 || type == 21;
  }
  return false;
}

bool IsRandomAccess(const ffmpeg::Packet& packet, AVCodecID codec,
                    int length_size) {
  if (!(packet->flags & AV_PKT_FLAG_KEY)) return false;
  const auto* data = packet->data;
  const auto size = static_cast<std::size_t>(packet->size);
  if (length_size != 0) {
    std::size_t offset = 0;
    bool valid = true;
    bool random_access = false;
    while (offset < size) {
      if (size - offset < static_cast<std::size_t>(length_size)) {
        valid = false;
        break;
      }
      std::uint32_t length = 0;
      for (int index = 0; index < length_size; ++index)
        length = (length << 8) | data[offset++];
      if (length == 0 || length > size - offset) {
        valid = false;
        break;
      }
      random_access |= RandomAccessNal(codec, data + offset, length);
      offset += length;
    }
    if (valid) return random_access;
  }
  // Only a leading start code identifies Annex B. A length prefix itself can
  // contain 00 00 01, so never infer representation by searching the payload.
  if (size < 4 || data[0] != 0 || data[1] != 0 ||
      !(data[2] == 1 || (data[2] == 0 && data[3] == 1)))
    return false;
  for (std::size_t offset = 0; offset + 3 < size; ++offset) {
    if (data[offset] != 0 || data[offset + 1] != 0) continue;
    std::size_t prefix = 0;
    if (data[offset + 2] == 1)
      prefix = 3;
    else if (data[offset + 2] == 0 && data[offset + 3] == 1)
      prefix = 4;
    if (!prefix) continue;
    if (RandomAccessNal(codec, data + offset + prefix, size - offset - prefix))
      return true;
    offset += prefix - 1;
  }
  return false;
}

std::size_t PacketBytes(const ffmpeg::Packet& packet) {
  auto bytes = sizeof(AVPacket) + static_cast<std::size_t>(packet->size);
  for (int index = 0; index < packet->side_data_elems; ++index)
    bytes += sizeof(AVPacketSideData) + packet->side_data[index].size;
  return bytes;
}

}  // namespace

class ClipOutput::Impl final {
 public:
  explicit Impl(ClipConfig config) : config_(config) {
    cache_duration_us_ = Duration(config.cache_duration);
    if (cache_duration_us_ == 0 || config.max_cache_bytes == 0)
      throw std::invalid_argument("剪辑缓存时长和字节上限必须为正数");
  }

  ~Impl() { Stop(); }

  void Start(const std::vector<ffmpeg::StreamInfo>& streams) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) throw std::logic_error("剪辑模块已经启动");
    video_index_ = audio_index_ = -1;
    nal_length_size_ = 0;
    for (const auto& stream : streams) {
      stream.Validate();
      const auto* codec = stream.codec_parameters.get();
      if (codec->codec_type == AVMEDIA_TYPE_VIDEO) {
        if (video_index_ != -1 || (codec->codec_id != AV_CODEC_ID_H264 &&
                                   codec->codec_id != AV_CODEC_ID_HEVC))
          throw std::invalid_argument("剪辑仅支持一条 H264/H265 视频轨道");
        video_index_ = stream.stream_index;
        video_codec_ = codec->codec_id;
        video_time_base_ = stream.time_base;
        if (codec->extradata_size > 0 && codec->extradata[0] == 1) {
          const int offset = video_codec_ == AV_CODEC_ID_H264 ? 4 : 21;
          if (codec->extradata_size > offset)
            nal_length_size_ = (codec->extradata[offset] & 3) + 1;
        }
      } else if (codec->codec_type == AVMEDIA_TYPE_AUDIO) {
        if (audio_index_ != -1 || codec->codec_id != AV_CODEC_ID_AAC)
          throw std::invalid_argument("剪辑仅支持一条 AAC 音频轨道");
        audio_index_ = stream.stream_index;
        audio_time_base_ = stream.time_base;
      } else {
        throw std::invalid_argument("剪辑包含不支持的轨道");
      }
    }
    if (video_index_ == -1) throw std::invalid_argument("事件剪辑需要视频轨道");
    if (video_index_ == audio_index_)
      throw std::invalid_argument("事件剪辑轨道索引重复");
    ClearHistory();
    generation_ = 0;
    sequence_ = 0;
    streams_ = streams;
    running_ = true;
    stopping_ = false;
    try {
      writer_ = std::thread([this] { WriteClips(); });
    } catch (...) {
      running_ = false;
      throw;
    }
    MW_LOG_INFO("streamer.clip", "剪辑模块启动: cache_ms={} max_cache_bytes={}",
                config_.cache_duration.count(), config_.max_cache_bytes);
  }

  void Stop() noexcept {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!running_ && !writer_.joinable()) return;
      running_ = false;
      stopping_ = true;
      for (const auto& task : tasks_)
        Abandon(task.request, "直播停止，素材未齐");
      tasks_.clear();
      ClearHistory();
    }
    writer_ready_.notify_one();
    if (writer_.joinable()) writer_.join();
  }

  void SetGeneration(std::uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generation == generation_) return;
    AdvanceTasks(true);
    mappings_.clear();
    trimmed_source_through_us_.reset();
    generation_ = generation;
    MW_LOG_DEBUG("streamer.clip", "剪辑输入映射切换代次: generation={}",
                 generation);
  }

  std::uint64_t generation() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return generation_;
  }

  void MapVideo(std::uint64_t generation, const ffmpeg::Frame& source,
                const ffmpeg::Frame& output) {
    if (!source.get() || !output.get())
      throw std::invalid_argument("剪辑映射帧为空");
    const auto source_us = Microseconds(source->pts, source->time_base);
    const auto output_us = Microseconds(output->pts, output->time_base);
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_ || generation != generation_) return;
    mappings_[source_us] = output_us;
    AdvanceTasks();
    TrimMappings();
  }

  void SubmitPacket(const ffmpeg::Packet& packet) {
    if (!packet.get() || !packet->data || packet->size <= 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return;
    const bool video = packet->stream_index == video_index_;
    if (!video && packet->stream_index != audio_index_) return;
    const auto base = video ? video_time_base_ : audio_time_base_;
    const auto pts_us = Microseconds(packet->pts, base);
    const auto dts_us = Microseconds(packet->dts, base);
    if (packet->duration < 0) throw std::invalid_argument("剪辑编码包时长无效");
    const auto duration_us =
        av_rescale_q(packet->duration, base, kMicroseconds);
    const bool random_access =
        video && IsRandomAccess(packet, video_codec_, nal_length_size_);
    if (video && videos_.empty() && !random_access) return;
    auto cached =
        std::make_shared<Cached>(packet.Ref(), pts_us, dts_us, duration_us,
                                 ++sequence_, random_access, retained_bytes_);
    if (video) {
      videos_.push_back(std::move(cached));
      latest_video_us_ = std::max(latest_video_us_.value_or(pts_us), pts_us);
      if (random_access) latest_random_access_ = Boundary{sequence_, pts_us};
    } else {
      audio_.push_back(std::move(cached));
      latest_audio_us_ = std::max(latest_audio_us_.value_or(pts_us), pts_us);
    }
    if (RetainedBytes() > config_.max_cache_bytes) Trim();
    AdvanceTasks();
    Trim();
  }

  void SubmitClip(const ClipRequest& request) {
    const auto source_us =
        Microseconds(request.time.pts, request.time.time_base);
    const auto before_us = Duration(request.before);
    const auto after_us = Duration(request.after);
    if (request.event_id.empty() || request.path.empty() ||
        (before_us == 0 && after_us == 0))
      throw std::invalid_argument("剪辑事件 ID、路径或时间范围无效");
    if (request.path.find('\0') != std::string::npos ||
        request.path.find("://") != std::string::npos)
      throw std::invalid_argument("剪辑需要本地文件路径");
    const auto extension = std::filesystem::u8path(request.path).extension();
    if (extension != ".mp4" && extension != ".m3u8")
      throw std::invalid_argument("剪辑路径需要 .mp4 或 .m3u8 扩展名");
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) {
      MW_LOG_ERROR("streamer.clip", "拒绝剪辑: event={} 剪辑模块未运行",
                   request.event_id);
      return;
    }
    if (request.time.generation != generation_) {
      MW_LOG_ERROR("streamer.clip", "拒绝剪辑: event={} 输入代次已改变",
                   request.event_id);
      return;
    }
    if (tasks_.size() + recordings_.size() + writing_ >= kMaxOutstandingClips) {
      MW_LOG_ERROR("streamer.clip", "拒绝剪辑: event={} 待处理剪辑数量已达上限",
                   request.event_id);
      return;
    }
    tasks_.emplace_back(request, source_us, before_us, after_us);
    AdvanceTasks();
  }

  void Failed(const char* operation, const std::exception* error) noexcept {
    MW_LOG_ERROR("streamer.clip", "剪辑模块 {} 失败: {}", operation,
                 error ? error->what() : "未知异常");
  }

 private:
  struct Cached {
    Cached(ffmpeg::Packet value, std::int64_t pts, std::int64_t dts,
           std::int64_t duration, std::uint64_t number, bool keyframe,
           std::atomic<std::size_t>& retained_bytes)
        : packet(std::move(value)),
          pts_us(pts),
          dts_us(dts),
          duration_us(duration),
          bytes(PacketBytes(packet)),
          sequence(number),
          random_access(keyframe),
          retained_bytes_(retained_bytes) {
      retained_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    }
    ~Cached() { retained_bytes_.fetch_sub(bytes, std::memory_order_relaxed); }
    Cached(const Cached&) = delete;
    Cached& operator=(const Cached&) = delete;

    ffmpeg::Packet packet;
    std::int64_t pts_us;
    std::int64_t dts_us;
    std::int64_t duration_us;
    std::size_t bytes;
    std::uint64_t sequence;
    bool random_access;

   private:
    std::atomic<std::size_t>& retained_bytes_;
  };
  using PacketHistory = std::deque<std::shared_ptr<const Cached>>;
  struct Boundary {
    std::uint64_t sequence;
    std::int64_t pts_us;
  };
  struct OutputRange {
    std::int64_t start_us;
    std::int64_t end_us;
  };
  struct Task {
    Task(const ClipRequest& clip, std::int64_t source, std::int64_t before,
         std::int64_t after)
        : request(clip),
          source_us(source),
          before_us(before),
          after_us(after) {}

    ClipRequest request;
    std::int64_t source_us;
    std::int64_t before_us;
    std::int64_t after_us;
    std::optional<OutputRange> output;
    std::optional<Boundary> cut;
    std::uint64_t examined_keyframe = 0;
  };
  struct Recording {
    std::string event_id;
    std::string path;
    std::vector<std::shared_ptr<const Cached>> packets;
  };

  void ClearHistory() {
    videos_.clear();
    audio_.clear();
    mappings_.clear();
    trimmed_source_through_us_.reset();
    latest_video_us_.reset();
    latest_audio_us_.reset();
    latest_random_access_.reset();
    cache_overflow_ = false;
  }

  static void Abandon(const ClipRequest& request, std::string_view reason) {
    MW_LOG_ERROR("streamer.clip", "剪辑放弃: event={} path={} reason={}",
                 request.event_id, request.path, reason);
  }

  std::size_t RetainedBytes() const noexcept {
    return retained_bytes_.load(std::memory_order_relaxed);
  }

  std::optional<std::int64_t> NearestOutputTime(
      std::int64_t source_us, bool generation_finished) const {
    if (mappings_.empty()) return std::nullopt;
    const auto next = mappings_.lower_bound(source_us);
    // While the input is active, wait for the right-hand point so a closer
    // mapping can still arrive. After a switch, the last point is final.
    if (next == mappings_.end()) {
      return generation_finished ? std::optional{mappings_.rbegin()->second}
                                 : std::nullopt;
    }
    if (next == mappings_.begin() || next->first == source_us)
      return next->second;
    const auto previous = std::prev(next);
    // Ordered unsigned differences also work for negative input timestamps.
    const auto before = static_cast<std::uint64_t>(source_us) -
                        static_cast<std::uint64_t>(previous->first);
    const auto after = static_cast<std::uint64_t>(next->first) -
                       static_cast<std::uint64_t>(source_us);
    return before <= after ? previous->second : next->second;
  }

  void AdvanceTasks(bool generation_finished = false) {
    for (auto it = tasks_.begin(); it != tasks_.end();) {
      try {
        if (!AdvanceTask(*it, generation_finished)) {
          ++it;
          continue;
        }
      } catch (const std::exception& error) {
        Abandon(it->request, error.what());
      } catch (...) {
        Abandon(it->request, "未知剪辑处理错误");
      }
      it = tasks_.erase(it);
    }
  }

  bool AdvanceTask(Task& task, bool generation_finished) {
    if (!task.output) {
      if (trimmed_source_through_us_ &&
          task.source_us <= *trimmed_source_through_us_)
        throw std::runtime_error("事件来源时间的输出映射已被淘汰");
      const auto event_us =
          NearestOutputTime(task.source_us, generation_finished);
      if (!event_us) {
        if (generation_finished)
          throw std::runtime_error("旧输入代次没有可用的事件时间映射");
        return false;
      }
      task.output = OutputRange{Add(*event_us, -task.before_us),
                                Add(*event_us, task.after_us)};
    }

    const auto& range = *task.output;
    if (videos_.empty()) return false;
    if (videos_.front()->pts_us >= range.end_us)
      throw std::runtime_error("剪辑区间内没有可用的关键帧");
    if (!task.cut) {
      if (!latest_random_access_ ||
          latest_random_access_->pts_us < range.end_us ||
          task.examined_keyframe == latest_random_access_->sequence)
        return false;
      task.examined_keyframe = latest_random_access_->sequence;
      task.cut = FindCut(range);
      if (!task.cut) return false;
    }
    if (audio_index_ != -1 &&
        (!latest_audio_us_ || *latest_audio_us_ < task.cut->pts_us))
      return false;

    QueueRecording(task);
    return true;
  }

  PacketHistory::const_iterator StartPacket(std::int64_t requested_us) const {
    // The cache starts at a random access point. Use it when the requested
    // pre-roll starts before the retained video.
    auto start = videos_.begin();
    for (auto it = start; it != videos_.end(); ++it) {
      if ((*it)->random_access && (*it)->pts_us <= requested_us) start = it;
    }
    return start;
  }

  std::optional<Boundary> FindCut(const OutputRange& range) const {
    const auto start = StartPacket(range.start_us);
    const auto start_us = (*start)->pts_us;
    auto coverage = start_us;
    for (auto it = start; it != videos_.end(); ++it) {
      const auto& video = **it;
      // A CRA can be followed in decode order by leading pictures that
      // precede it in presentation order. Keep its GOP if coverage needs them.
      if (it != start && video.random_access && video.pts_us >= range.end_us &&
          coverage >= range.end_us) {
        return Boundary{video.sequence, video.pts_us};
      }
      if (video.pts_us >= start_us)
        coverage = std::max(coverage, Add(video.pts_us, video.duration_us));
    }
    return std::nullopt;
  }

  void QueueRecording(const Task& task) {
    const auto start = StartPacket(task.output->start_us);
    const auto start_us = (*start)->pts_us;
    const auto cut = std::lower_bound(start, videos_.cend(), task.cut->sequence,
                                      [](const auto& packet, auto sequence) {
                                        return packet->sequence < sequence;
                                      });
    if (cut == start || cut == videos_.cend() ||
        (*cut)->sequence != task.cut->sequence)
      throw std::runtime_error("剪辑视频区间已被淘汰");

    Recording recording{task.request.event_id, task.request.path, {}};
    for (auto it = start; it != cut; ++it) {
      // Starting at a CRA excludes leading pictures that depend on older GOPs.
      if ((*it)->pts_us >= start_us) recording.packets.push_back(*it);
    }
    for (const auto& audio : audio_) {
      if (audio->pts_us >= task.cut->pts_us) break;
      if (audio->pts_us >= start_us) recording.packets.push_back(audio);
    }
    recordings_.push_back(std::move(recording));
    writer_ready_.notify_one();
  }

  void TrimMappings() {
    if (mappings_.empty()) return;
    const auto latest =
        std::max_element(mappings_.begin(), mappings_.end(),
                         [](const auto& left, const auto& right) {
                           return left.second < right.second;
                         });
    const auto cutoff = videos_.empty()
                            ? Add(latest->second, -cache_duration_us_)
                            : videos_.front()->pts_us;
    for (auto it = mappings_.begin(); it != mappings_.end();) {
      if (it->second < cutoff) {
        trimmed_source_through_us_ =
            std::max(trimmed_source_through_us_.value_or(it->first), it->first);
        it = mappings_.erase(it);
      } else {
        ++it;
      }
    }
  }

  void Trim() {
    while (!videos_.empty()) {
      const auto next =
          std::find_if(std::next(videos_.begin()), videos_.end(),
                       [](const auto& item) { return item->random_access; });
      if (next == videos_.end()) break;
      if (RetainedBytes() <= config_.max_cache_bytes &&
          Add((*next)->pts_us, cache_duration_us_) >
              latest_video_us_.value_or((*next)->pts_us))
        break;
      const auto next_sequence = (*next)->sequence;
      while (videos_.front()->sequence < next_sequence) videos_.pop_front();
      TrimAudio();
    }
    TrimAudio();
    if (RetainedBytes() > config_.max_cache_bytes) {
      if (!cache_overflow_)
        MW_LOG_WARNING("streamer.clip",
                       "剪辑缓存达到字节上限，等待下一个随机访问点");
      cache_overflow_ = true;
      videos_.clear();
      audio_.clear();
      latest_random_access_.reset();
      latest_video_us_.reset();
      latest_audio_us_.reset();
    } else if (!videos_.empty()) {
      cache_overflow_ = false;
    }
    TrimMappings();
  }

  void TrimAudio() {
    if (videos_.empty()) return;
    while (!audio_.empty() && audio_.front()->pts_us < videos_.front()->pts_us)
      audio_.pop_front();
  }

  void WriteClips() noexcept {
    for (;;) {
      Recording recording;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        writer_ready_.wait(lock,
                           [&] { return stopping_ || !recordings_.empty(); });
        if (recordings_.empty()) return;
        recording = std::move(recordings_.front());
        recordings_.pop_front();
        writing_ = true;
      }
      try {
        // Keep the starting video packet first to establish the shared origin,
        // then interleave by DTS while preserving each track's decode order.
        std::stable_sort(std::next(recording.packets.begin()),
                         recording.packets.end(),
                         [](const auto& left, const auto& right) {
                           return left->dts_us < right->dts_us;
                         });
        PacketFileWriter writer(streams_, recording.path);
        for (const auto& entry : recording.packets)
          writer.Write(entry->packet.Ref());
        writer.Finish();
        MW_LOG_INFO("streamer.clip", "剪辑完成: event={} path={}",
                    recording.event_id, recording.path);
      } catch (const std::exception& error) {
        MW_LOG_ERROR("streamer.clip", "剪辑写盘失败: event={} path={} error={}",
                     recording.event_id, recording.path, error.what());
      } catch (...) {
        MW_LOG_ERROR("streamer.clip", "剪辑写盘失败: event={} path={} 未知异常",
                     recording.event_id, recording.path);
      }
      recording.packets.clear();
      {
        std::lock_guard<std::mutex> lock(mutex_);
        writing_ = false;
      }
    }
  }

  ClipConfig config_;
  std::int64_t cache_duration_us_ = 0;
  mutable std::mutex mutex_;
  std::condition_variable writer_ready_;
  std::thread writer_;
  bool running_ = false;
  bool stopping_ = false;
  bool writing_ = false;
  bool cache_overflow_ = false;
  std::uint64_t generation_ = 0;
  std::vector<ffmpeg::StreamInfo> streams_;
  int video_index_ = -1;
  int audio_index_ = -1;
  AVCodecID video_codec_ = AV_CODEC_ID_NONE;
  int nal_length_size_ = 0;
  AVRational video_time_base_{0, 1};
  AVRational audio_time_base_{0, 1};
  std::optional<std::int64_t> trimmed_source_through_us_;
  std::optional<std::int64_t> latest_video_us_;
  std::optional<std::int64_t> latest_audio_us_;
  std::optional<Boundary> latest_random_access_;
  std::map<std::int64_t, std::int64_t> mappings_;
  // A packet is charged once for its lifetime in history or any recording.
  std::atomic<std::size_t> retained_bytes_{0};
  PacketHistory videos_;
  PacketHistory audio_;
  std::uint64_t sequence_ = 0;
  std::deque<Task> tasks_;
  std::deque<Recording> recordings_;
};

ClipOutput::ClipOutput(ClipConfig config)
    : impl_(std::make_unique<Impl>(config)) {}
ClipOutput::~ClipOutput() = default;
void ClipOutput::Start(const std::vector<ffmpeg::StreamInfo>& streams) {
  impl_->Start(streams);
}
void ClipOutput::Stop() noexcept { impl_->Stop(); }
std::uint64_t ClipOutput::generation() const noexcept {
  return impl_->generation();
}

// Callback failures are local to clipping, never a live pipeline failure.
void ClipOutput::SetGeneration(std::uint64_t generation) noexcept {
  try {
    impl_->SetGeneration(generation);
  } catch (const std::exception& error) {
    impl_->Failed("切换代次", &error);
  } catch (...) {
    impl_->Failed("切换代次", nullptr);
  }
}
void ClipOutput::MapVideo(std::uint64_t generation, const ffmpeg::Frame& source,
                          const ffmpeg::Frame& output) noexcept {
  try {
    impl_->MapVideo(generation, source, output);
  } catch (const std::exception& error) {
    impl_->Failed("时间映射", &error);
  } catch (...) {
    impl_->Failed("时间映射", nullptr);
  }
}
void ClipOutput::SubmitPacket(const ffmpeg::Packet& packet) noexcept {
  try {
    impl_->SubmitPacket(packet);
  } catch (const std::exception& error) {
    impl_->Failed("缓存编码包", &error);
  } catch (...) {
    impl_->Failed("缓存编码包", nullptr);
  }
}
void ClipOutput::SubmitClip(const ClipRequest& request) noexcept {
  try {
    impl_->SubmitClip(request);
  } catch (const std::exception& error) {
    MW_LOG_ERROR("streamer.clip", "拒绝剪辑: event={} error={}",
                 request.event_id, error.what());
  } catch (...) {
    MW_LOG_ERROR("streamer.clip", "拒绝剪辑: event={} 未知异常",
                 request.event_id);
  }
}

}  // namespace mw::streamer::internal
