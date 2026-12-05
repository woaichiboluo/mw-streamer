#include "streamer/input/source_video_replay.h"

#include <deque>
#include <optional>
#include <stdexcept>
#include <utility>

#include "mw/streamer/platform/thread.h"

namespace mw::streamer::internal {
namespace {

constexpr std::size_t kReplayFrameCapacity = 10;

std::size_t PacketBytes(const AVPacket& packet, std::size_t budget) {
  auto bytes = sizeof(AVPacket) + static_cast<std::size_t>(packet.size);
  if (bytes > budget) throw std::length_error("源视频回放包缓存超出容量");
  for (int index = 0; index < packet.side_data_elems; ++index) {
    const auto size = packet.side_data[index].size;
    if (size > budget - bytes)
      throw std::length_error("源视频回放包缓存超出容量");
    bytes += size;
  }
  return bytes;
}

}  // namespace

struct SourceVideoReplay::Generation {
  Generation(std::uint64_t id, const ffmpeg::StreamInfo& info)
      : generation(id), stream(info) {}

  ~Generation() { feeder.Join(); }

  struct QueuedPacket {
    ffmpeg::Packet packet;
    std::size_t bytes;
  };

  const std::uint64_t generation;
  const ffmpeg::StreamInfo stream;
  // Guarded by SourceVideoReplay::mutex_. Once published, decoder is
  // immutable and outlives the feeder and any in-flight read.
  std::deque<QueuedPacket> packets;
  std::size_t queued_bytes = 0;
  bool finished = false;
  bool retired = false;
  std::unique_ptr<AvDecoder> decoder;
  std::exception_ptr failure;
  Thread feeder;
  // Only the frame consumer advances this index.
  std::uint64_t next_frame = 0;
  bool drained = false;
};

SourceVideoReplay::SourceVideoReplay(const ffmpeg::HwDeviceContext& device,
                                     AvDecoderConfig config,
                                     std::size_t max_bytes)
    : device_(device), config_(std::move(config)), max_bytes_(max_bytes) {
  if (max_bytes_ == 0) throw std::invalid_argument("源视频回放容量必须大于零");
}

SourceVideoReplay::~SourceVideoReplay() { Clear(); }

void SourceVideoReplay::Start() noexcept {
  std::lock_guard lock(mutex_);
  input_closed_ = false;
  stopping_ = false;
}

void SourceVideoReplay::StartDecoder(Generation& state) {
  if (state.failure) std::rethrow_exception(state.failure);
  if (state.decoder) return;
  auto config = config_;
  config.frame_capacity = kReplayFrameCapacity;
  state.decoder = std::make_unique<AvDecoder>(state.stream, device_, config);
  if (!state.feeder.Start([this, &state] { Feed(state); })) {
    state.failure = std::make_exception_ptr(
        std::runtime_error("无法启动源视频回放送包线程"));
    std::rethrow_exception(state.failure);
  }
}

void SourceVideoReplay::Feed(Generation& state) noexcept {
  try {
    if (state.generation != 0 && !state.decoder->Reset(state.generation))
      return;
    for (;;) {
      std::optional<Generation::QueuedPacket> next;
      {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] {
          return stopping_ || input_closed_ || state.retired ||
                 state.finished || !state.packets.empty();
        });
        if (stopping_ || state.retired) return;
        if (!state.packets.empty()) {
          next.emplace(std::move(state.packets.front()));
          state.packets.pop_front();
        }
      }
      if (!next) {
        state.decoder->PushEof();
        return;
      }
      // Only the feeder waits for decoder capacity. Keep accounting for the
      // packet until the decoder accepts it or stops.
      const bool accepted = state.decoder->PushPacket(next->packet);
      {
        std::lock_guard lock(mutex_);
        if (state.retired) return;
        state.queued_bytes -= next->bytes;
        queued_bytes_ -= next->bytes;
      }
      if (!accepted) return;
    }
  } catch (...) {
    {
      std::lock_guard lock(mutex_);
      state.failure = std::current_exception();
    }
    state.decoder->RequestStop();
  }
}

void SourceVideoReplay::Push(std::uint64_t generation,
                             const ffmpeg::StreamInfo& stream,
                             const ffmpeg::Packet& packet) {
  const auto* raw = packet.get();
  if (!raw || raw->size < 0 || raw->stream_index != stream.stream_index)
    throw std::invalid_argument("源视频回放收到无效包");
  const auto bytes = PacketBytes(*raw, max_bytes_);
  auto reference = packet.Ref();
  std::lock_guard lock(mutex_);
  if (input_closed_ || stopping_) return;
  if (bytes > max_bytes_ - queued_bytes_)
    throw std::length_error("源视频回放包缓存超出容量");
  auto position = generations_.find(generation);
  if (position == generations_.end()) {
    position = generations_
                   .emplace(generation,
                            std::make_shared<Generation>(generation, stream))
                   .first;
  }
  auto& state = *position->second;
  if (state.finished) throw std::logic_error("源视频回放已结束该输入代次");
  state.packets.push_back({std::move(reference), bytes});
  state.queued_bytes += bytes;
  queued_bytes_ += bytes;
  if (position == generations_.begin()) StartDecoder(state);
  changed_.notify_all();
}

void SourceVideoReplay::Finish(std::uint64_t generation) {
  std::lock_guard lock(mutex_);
  const auto position = generations_.find(generation);
  if (position != generations_.end()) {
    position->second->finished = true;
    changed_.notify_all();
  }
}

void SourceVideoReplay::CloseInput() noexcept {
  std::lock_guard lock(mutex_);
  input_closed_ = true;
  changed_.notify_all();
}

void SourceVideoReplay::Retire(std::uint64_t through_generation) {
  decltype(generations_) retired;
  {
    std::lock_guard lock(mutex_);
    const auto end = generations_.upper_bound(through_generation);
    while (generations_.begin() != end) {
      auto position = generations_.begin();
      position->second->retired = true;
      if (position->second->decoder) position->second->decoder->RequestStop();
      queued_bytes_ -= position->second->queued_bytes;
      retired.insert(generations_.extract(position));
    }
    changed_.notify_all();
    if (!stopping_ && !generations_.empty())
      StartDecoder(*generations_.begin()->second);
  }
}

ffmpeg::Frame SourceVideoReplay::Decode(std::uint64_t generation,
                                        std::uint64_t frame_index) {
  std::shared_ptr<Generation> state;
  {
    std::lock_guard lock(mutex_);
    if (stopping_) throw std::runtime_error("源视频回放已停止");
    const auto position = generations_.find(generation);
    if (position == generations_.end())
      throw std::out_of_range("源视频回放输入代次不存在");
    state = position->second;
    StartDecoder(*state);
  }
  if (frame_index < state->next_frame)
    throw std::out_of_range("源视频回放不能回读已消费帧");
  while (!state->drained) {
    auto read = state->decoder->ReadFrame();
    if (read.status == AvDecoderReadStatus::kNull) {
      std::lock_guard lock(mutex_);
      if (state->retired) throw std::out_of_range("源视频回放输入代次已释放");
      if (state->failure) std::rethrow_exception(state->failure);
      if (const auto failure = state->decoder->error())
        std::rethrow_exception(failure);
      throw std::runtime_error("源视频回放已停止");
    }
    if (read.status == AvDecoderReadStatus::kEof) {
      state->drained = true;
      break;
    }
    if (state->next_frame++ == frame_index) return std::move(*read.frame);
  }
  throw std::out_of_range("源视频回放在目标帧之前到达 EOF");
}

void SourceVideoReplay::RequestStop() noexcept {
  std::lock_guard lock(mutex_);
  stopping_ = true;
  for (auto& entry : generations_) {
    if (entry.second->decoder) entry.second->decoder->RequestStop();
  }
  changed_.notify_all();
}

void SourceVideoReplay::Clear() noexcept {
  RequestStop();
  decltype(generations_) retired;
  {
    std::lock_guard lock(mutex_);
    generations_.swap(retired);
    queued_bytes_ = 0;
  }
}

}  // namespace mw::streamer::internal
