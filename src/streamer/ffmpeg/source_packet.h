#ifndef MW_SRC_STREAMER_FFMPEG_SOURCE_PACKET_H_
#define MW_SRC_STREAMER_FFMPEG_SOURCE_PACKET_H_

#include "mw/streamer/ffmpeg/packet.h"

namespace mw::streamer::internal {

// Attaches a source packet reference to a privately owned decoder input header.
void AttachSourcePacket(ffmpeg::Packet& packet);

}  // namespace mw::streamer::internal

#endif  // MW_SRC_STREAMER_FFMPEG_SOURCE_PACKET_H_
