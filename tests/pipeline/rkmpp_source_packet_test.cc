#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstdint>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "mw/streamer/decoder/av_decoder.h"
#include "mw/streamer/init/init.h"
#include "mw/streamer/input/av_input.h"

namespace {

namespace ffmpeg = mw::streamer::ffmpeg;
using mw::streamer::AvDecoderReadStatus;
using mw::streamer::AvInputReadStatus;

struct OriginalPacket {
  std::int64_t pts;
  std::int64_t dts;
  std::vector<std::uint8_t> bytes;
  const AVBuffer* buffer;
};

void CheckPacket(const ffmpeg::Packet& packet, const OriginalPacket& original) {
  REQUIRE(packet->buf);
  REQUIRE(packet->buf->buffer == original.buffer);
  REQUIRE(packet->pts == original.pts);
  REQUIRE(packet->dts == original.dts);
  REQUIRE(packet->data);
  REQUIRE(packet->size == static_cast<int>(original.bytes.size()));
  REQUIRE(std::memcmp(packet->data, original.bytes.data(),
                      original.bytes.size()) == 0);
}

TEST_CASE(
    "RKMPP retains H.264 and HEVC source packets across B-frame reordering and "
    "EOF",
    "[pipeline][integration][rkmpp][source-packet]") {
  const bool duplicate_pts = GENERATE(false, true);
  const bool h264 = GENERATE(false, true);
  const std::size_t frame_count = h264 ? 24 : 20;
  CAPTURE(h264, duplicate_pts);
  mw::streamer::InitConfig init;
  init.enable_cpu_affinity = false;
  const std::unique_ptr<mw::streamer::MwStreamerContext,
                        decltype(&mw::streamer::Shutdown)>
      runtime(mw::streamer::Init(init), &mw::streamer::Shutdown);
  std::map<std::int64_t, OriginalPacket> originals;
  std::optional<ffmpeg::Frame> last;
  {
    mw::streamer::AvInput input;
    input.Open(h264 ? MW_STREAMER_TEST_DATA_DIR "/h264_cuda_dpb.mp4"
                    : MW_STREAMER_TEST_DATA_DIR "/h265_cuda.mp4");
    const auto info = input.info();
    REQUIRE(info.video_stream_index == 0);
    const ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
    mw::streamer::AvDecoderConfig config;
    config.decoder_name = h264 ? "h264_rkmpp" : "hevc_rkmpp";
    config.retain_source_packet = true;
    // Queue the entire fixture and EOF before reading any frames.
    config.packet_capacity = frame_count + 1;
    mw::streamer::AvDecoder decoder(info.streams.at(0), device, config);
    bool reordered = false;
    for (;;) {
      auto item = input.ReadPacket();
      if (item.status == AvInputReadStatus::kEof) break;
      REQUIRE(item.status == AvInputReadStatus::kPacket);
      REQUIRE(item.packet);
      auto& packet = *item.packet;
      REQUIRE(packet->size > 0);
      REQUIRE(packet->buf);
      REQUIRE(packet->data);
      REQUIRE(packet->pts != AV_NOPTS_VALUE);
      REQUIRE(packet->dts != AV_NOPTS_VALUE);
      if (!originals.empty() && packet->pts < originals.rbegin()->first)
        reordered = true;
      // Preserve display order before removing PTS as an association key.
      const auto display_pts = packet->pts;
      if (duplicate_pts) packet->pts = 20480;
      OriginalPacket original{packet->pts,
                              packet->dts,
                              {packet->data, packet->data + packet->size},
                              packet->buf->buffer};
      REQUIRE(originals.emplace(display_pts, std::move(original)).second);
      REQUIRE(decoder.TryPushPacket(packet));
    }
    REQUIRE(reordered);
    REQUIRE(originals.size() == frame_count);
    REQUIRE(decoder.PushEof());

    // The map visits presentation order, independently of packet decode order.
    for (const auto& [pts, original] : originals) {
      CAPTURE(pts);
      const auto output = decoder.ReadFrame();
      if (auto error = decoder.error()) std::rethrow_exception(error);
      REQUIRE(output.status == AvDecoderReadStatus::kFrame);
      REQUIRE(output.frame);
      REQUIRE((*output.frame)->format == AV_PIX_FMT_DRM_PRIME);
      if (!duplicate_pts) REQUIRE((*output.frame)->pts == pts);
      const auto* source = output.frame->GetSourcePacket();
      REQUIRE(source);
      CheckPacket(*source, original);
      if (pts == originals.rbegin()->first) last.emplace(output.frame->Ref());
    }
    REQUIRE(decoder.ReadFrame().status == AvDecoderReadStatus::kEof);
    REQUIRE(decoder.TryReadFrame().status == AvDecoderReadStatus::kNull);
    REQUIRE_FALSE(decoder.error());
  }

  REQUIRE(last);
  const auto* source = last->GetSourcePacket();
  REQUIRE(source);
  auto held = source->Ref();
  last.reset();
  CheckPacket(held, originals.rbegin()->second);
}

}  // namespace
