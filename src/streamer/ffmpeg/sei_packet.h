#ifndef MW_STREAMER_FFMPEG_SEI_PACKET_H_
#define MW_STREAMER_FFMPEG_SEI_PACKET_H_

#include <cstdint>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
}

#include "mw/streamer/ffmpeg/packet.h"

namespace mw::streamer::internal {

// Inserts a prefix SEI NAL before the first coded slice of the access unit.
// Each message contains its 16-byte UUID followed by the unescaped payload.
// Packets containing no coded slices are left unchanged.
void WriteSei(ffmpeg::Packet& packet, const AVCodecContext& codec,
              const std::vector<std::vector<std::uint8_t>>& messages);

}  // namespace mw::streamer::internal

#endif  // MW_STREAMER_FFMPEG_SEI_PACKET_H_
