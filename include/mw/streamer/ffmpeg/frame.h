#ifndef MW_STREAMER_FFMPEG_FRAME_H_
#define MW_STREAMER_FFMPEG_FRAME_H_

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

#include "mw/export.h"
#include "mw/streamer/ffmpeg/packet.h"

namespace mw::streamer {
class AvDecoder;
}  // namespace mw::streamer

namespace mw::streamer::ffmpeg {

struct SeiView {
  SeiUuid uuid;
  std::string_view data;  // Binary bytes, including embedded zeros.
};

class MW_STREAMER_API Frame final {
 public:
  Frame();
  // Adopts a frame allocated by av_frame_alloc() or av_frame_clone().
  explicit Frame(AVFrame* frame);
  ~Frame();

  Frame(const Frame& other);
  Frame& operator=(const Frame& other);
  Frame(Frame&& other) noexcept;
  Frame& operator=(Frame&& other) noexcept;

  static Frame Clone(const AVFrame& source);
  Frame Clone() const;
  Frame Ref() const;
  // Generation of the decoded source frame, if present.
  std::optional<std::uint64_t> source_generation() const noexcept;
  // Zero-based video decoder output index within the source generation.
  std::optional<std::uint64_t> source_frame_index() const noexcept;
  void CopyPropertiesFrom(const Frame& source);
  void ClearCrop() noexcept;

  // User-data-unregistered messages in side-data order. The payload views
  // borrow storage from this frame and expire when that storage is replaced.
  std::vector<SeiView> GetSei() const;
  std::optional<std::string_view> FindSei(const SeiUuid& uuid) const;
  // Copies data. Replaces the first message with this UUID, or appends one.
  // Mutate only a frame header owned by the caller.
  void SetSei(const SeiUuid& uuid, std::string_view data);

  // Original compressed packet, if retained by the decoder. Its header has no
  // opaque metadata. The view borrows from this frame; use Ref() to keep it.
  // Distinct frames can refer to the same packet, depending on the codec.
  const Packet* GetSourcePacket() const noexcept;

  const AVFrame* get() const noexcept;
  AVFrame* get() noexcept;
  const AVFrame* operator->() const noexcept;
  AVFrame* operator->() noexcept;
  void Unref() noexcept;

 private:
  friend class ::mw::streamer::AvDecoder;
  AVFrame* frame_ = nullptr;
  std::optional<std::uint64_t> source_generation_;
  std::optional<std::uint64_t> source_frame_index_;
};

}  // namespace mw::streamer::ffmpeg

#endif  // MW_STREAMER_FFMPEG_FRAME_H_
