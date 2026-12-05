#ifndef MW_SRC_STREAMER_INPUT_SOURCE_VIDEO_REPLAY_H_
#define MW_SRC_STREAMER_INPUT_SOURCE_VIDEO_REPLAY_H_

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>

#include "mw/streamer/decoder/av_decoder.h"

namespace mw::streamer::internal {

// A source-side packet producer and a single forward-only video consumer.
// Each generation begins with a fresh decoder and the same packet sequence as
// the primary decoder. The consumer requests frames by decoder output index.
class SourceVideoReplay final {
 public:
  SourceVideoReplay(const ffmpeg::HwDeviceContext& device,
                    AvDecoderConfig config, std::size_t max_bytes);
  ~SourceVideoReplay();
  SourceVideoReplay(const SourceVideoReplay&) = delete;
  SourceVideoReplay& operator=(const SourceVideoReplay&) = delete;

  void Start() noexcept;
  void Push(std::uint64_t generation, const ffmpeg::StreamInfo& stream,
            const ffmpeg::Packet& packet);
  void Finish(std::uint64_t generation);
  // Seal queued packets without interrupting a business read already in flight.
  void CloseInput() noexcept;
  void Retire(std::uint64_t through_generation);
  ffmpeg::Frame Decode(std::uint64_t generation, std::uint64_t frame_index);
  void RequestStop() noexcept;
  void Clear() noexcept;

 private:
  struct Generation;
  void StartDecoder(Generation& state);
  void Feed(Generation& state) noexcept;

  const ffmpeg::HwDeviceContext device_;
  const AvDecoderConfig config_;
  const std::size_t max_bytes_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::map<std::uint64_t, std::shared_ptr<Generation>> generations_;
  std::size_t queued_bytes_ = 0;
  bool input_closed_ = false;
  bool stopping_ = false;
};

}  // namespace mw::streamer::internal

#endif  // MW_SRC_STREAMER_INPUT_SOURCE_VIDEO_REPLAY_H_
