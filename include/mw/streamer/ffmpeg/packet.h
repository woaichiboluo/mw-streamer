#ifndef MW_STREAMER_FFMPEG_PACKET_H_
#define MW_STREAMER_FFMPEG_PACKET_H_

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

extern "C" {
#include <libavcodec/packet.h>
}

#include "mw/export.h"

namespace mw::streamer {
class AvMediaSource;
}

namespace mw::streamer::ffmpeg {

class CodecParameters;
using SeiUuid = std::array<std::uint8_t, 16>;

class MW_STREAMER_API Packet final {
 public:
  Packet();
  // Adopts a packet allocated by av_packet_alloc() or av_packet_clone().
  explicit Packet(AVPacket* packet);
  ~Packet();

  Packet(const Packet& other);
  Packet& operator=(const Packet& other);
  Packet(Packet&& other) noexcept;
  Packet& operator=(Packet&& other) noexcept;

  static Packet Clone(const AVPacket& source);
  Packet Clone() const;
  Packet Ref() const;
  // Set on input packets delivered by AvMediaSource, starting at zero.
  std::optional<std::uint64_t> source_generation() const noexcept;
  // H.264/HEVC, using the track's extradata to identify NAL framing.
  bool HasVideoSlice(const CodecParameters& codec) const;
  // Adds one unregistered user data message to an encoded H.264/HEVC packet.
  // Replaces only this packet's header and buffer. False for packets without a
  // coded slice. Existing SEI messages are retained.
  bool AppendSei(const CodecParameters& codec, const SeiUuid& uuid,
                 std::string_view data);

  const AVPacket* get() const noexcept;
  AVPacket* get() noexcept;
  const AVPacket* operator->() const noexcept;
  AVPacket* operator->() noexcept;
  void Unref() noexcept;

 private:
  friend class ::mw::streamer::AvMediaSource;
  AVPacket* packet_ = nullptr;
  std::optional<std::uint64_t> source_generation_;
};

}  // namespace mw::streamer::ffmpeg

#endif  // MW_STREAMER_FFMPEG_PACKET_H_
