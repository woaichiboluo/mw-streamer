#include "streamer/ffmpeg/sei_packet.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <stdexcept>

#include "mw/streamer/ffmpeg/codec_parameters.h"
#include "mw/streamer/ffmpeg/error.h"

namespace mw::streamer::internal {
namespace {

constexpr std::size_t kUuidSize = 16;
constexpr std::uint8_t kUserDataUnregistered = 5;
constexpr int kH264Sei = 6;
constexpr int kHevcPrefixSei = 39;

struct NalPosition {
  std::size_t prefix;
  std::size_t header;
};

enum class VideoPacketStatus {
  kValid,
  kUnsupportedCodec,
  kEmpty,
  kInvalidFraming,
  kInvalidHeader,
};

template <typename Codec>
int NalLengthSize(const Codec& codec) {
  if (!codec.extradata || codec.extradata_size == 0 || codec.extradata[0] != 1)
    return 0;
  // lengthSizeMinusOne in AVCDecoderConfigurationRecord or
  // HEVCDecoderConfigurationRecord.
  if (codec.codec_id == AV_CODEC_ID_H264 && codec.extradata_size >= 7)
    return (codec.extradata[4] & 3) + 1;
  if (codec.codec_id == AV_CODEC_ID_HEVC && codec.extradata_size >= 23)
    return (codec.extradata[21] & 3) + 1;
  return 0;
}

bool ValidHeader(const std::uint8_t* header, std::size_t size, bool hevc) {
  if (size < (hevc ? 2U : 1U) || (header[0] & 0x80) != 0) return false;
  return !hevc || (header[1] & 7) != 0;
}

bool IsVcl(const std::uint8_t* header, bool hevc) {
  if (hevc) return ((header[0] >> 1) & 63) <= 31;
  const auto type = header[0] & 31;
  return (type >= 1 && type <= 5) || (type >= 19 && type <= 21);
}

bool ReadLengthPrefixed(const std::uint8_t* data, std::size_t size,
                        int length_size, bool hevc,
                        std::optional<NalPosition>& first_slice) {
  for (std::size_t offset = 0; offset < size;) {
    const auto prefix = offset;
    if (size - offset < static_cast<std::size_t>(length_size)) return false;
    std::uint32_t length = 0;
    for (int index = 0; index < length_size; ++index) {
      length = (length << 8) | data[offset++];
    }
    if (length > size - offset || !ValidHeader(data + offset, length, hevc)) {
      return false;
    }
    if (!first_slice && IsVcl(data + offset, hevc)) {
      first_slice = NalPosition{prefix, offset};
    }
    offset += length;
  }
  return true;
}

std::optional<NalPosition> FindStartCode(const std::uint8_t* data,
                                         std::size_t size, std::size_t offset) {
  for (std::size_t index = offset + 2; index < size; ++index) {
    if (data[index] != 1 || data[index - 1] != 0 || data[index - 2] != 0)
      continue;
    const bool four_bytes = index > offset + 2 && data[index - 3] == 0;
    return NalPosition{index - (four_bytes ? 3 : 2), index + 1};
  }
  return std::nullopt;
}

VideoPacketStatus ReadAnnexB(const std::uint8_t* data, std::size_t size,
                             bool hevc,
                             std::optional<NalPosition>& first_slice) {
  auto nal = FindStartCode(data, size, 0);
  if (!nal || std::any_of(data, data + nal->prefix,
                          [](std::uint8_t byte) { return byte != 0; })) {
    return VideoPacketStatus::kInvalidFraming;
  }
  while (nal) {
    const auto next = FindStartCode(data, size, nal->header);
    const auto end = next ? next->prefix : size;
    const auto* header = data + nal->header;
    if (!ValidHeader(header, end - nal->header, hevc))
      return VideoPacketStatus::kInvalidHeader;
    if (!first_slice && IsVcl(header, hevc)) first_slice = nal;
    nal = next;
  }
  return VideoPacketStatus::kValid;
}

class RbspWriter final {
 public:
  explicit RbspWriter(std::vector<std::uint8_t>& nalu) : nalu_(nalu) {}

  void Write(std::uint8_t value) {
    // Escape 00 00 {00,01,02,03} across RBSP field and message boundaries.
    if (zero_run_ == 2 && value <= 3) {
      nalu_.push_back(3);
      zero_run_ = 0;
    }
    nalu_.push_back(value);
    zero_run_ = value == 0 ? zero_run_ + 1 : 0;
  }

  void WriteLength(std::size_t length) {
    while (length >= 255) {
      Write(255);
      length -= 255;
    }
    Write(static_cast<std::uint8_t>(length));
  }

 private:
  std::vector<std::uint8_t>& nalu_;
  int zero_run_ = 0;
};

template <typename Codec>
VideoPacketStatus ReadVideoPacket(const ffmpeg::Packet& packet,
                                  const Codec& codec, int& length_size,
                                  std::optional<NalPosition>& first_slice) {
  const bool hevc = codec.codec_id == AV_CODEC_ID_HEVC;
  if (!hevc && codec.codec_id != AV_CODEC_ID_H264)
    return VideoPacketStatus::kUnsupportedCodec;
  if (!packet.get() || packet->size <= 0 || !packet->data)
    return VideoPacketStatus::kEmpty;

  const auto size = static_cast<std::size_t>(packet->size);
  length_size = NalLengthSize(codec);
  // Try the configured framing first. Four length bytes may themselves start
  // with 00 00 01, which must not be mistaken for Annex B.
  if (length_size != 0 &&
      ReadLengthPrefixed(packet->data, size, length_size, hevc, first_slice))
    return VideoPacketStatus::kValid;

  length_size = 0;
  first_slice.reset();
  return ReadAnnexB(packet->data, size, hevc, first_slice);
}

template <typename Codec>
std::optional<NalPosition> FindVideoSlice(const ffmpeg::Packet& packet,
                                          const Codec& codec,
                                          int& length_size) {
  std::optional<NalPosition> first_slice;
  switch (ReadVideoPacket(packet, codec, length_size, first_slice)) {
    case VideoPacketStatus::kValid:
      return first_slice;
    case VideoPacketStatus::kUnsupportedCodec:
      throw std::invalid_argument("仅支持将 SEI 写入 H.264 和 H.265 视频包");
    case VideoPacketStatus::kEmpty:
      throw std::invalid_argument("SEI 需要非空视频包");
    case VideoPacketStatus::kInvalidFraming:
      throw std::invalid_argument("SEI 需要有效的 Annex B 或长度前缀视频包");
    case VideoPacketStatus::kInvalidHeader:
      throw std::invalid_argument("SEI 视频包的 NAL 头无效");
  }
  return std::nullopt;
}

template <typename Codec>
bool AppendSei(ffmpeg::Packet& packet, const Codec& codec,
               const std::vector<std::vector<std::uint8_t>>& messages) {
  int length_size = 0;
  const auto first_slice = FindVideoSlice(packet, codec, length_size);
  if (!first_slice) return false;
  const auto size = static_cast<std::size_t>(packet->size);
  const bool hevc = codec.codec_id == AV_CODEC_ID_HEVC;

  const auto prefix_size =
      static_cast<std::size_t>(length_size ? length_size : 4);
  std::vector<std::uint8_t> nalu(prefix_size, 0);
  if (hevc) {
    const auto* header = packet->data + first_slice->header;
    // Use the layer and temporal ID of the picture this SEI accompanies.
    nalu.push_back(
        static_cast<std::uint8_t>((kHevcPrefixSei << 1) | (header[0] & 1)));
    nalu.push_back(header[1]);
  } else {
    nalu.push_back(kH264Sei);
  }
  RbspWriter writer(nalu);
  constexpr auto kMaxPacketSize =
      static_cast<std::size_t>(std::numeric_limits<int>::max());
  for (const auto& message : messages) {
    if (message.size() < kUuidSize)
      throw std::invalid_argument("SEI 缺少完整的 UUID");
    if (message.size() > kMaxPacketSize - size ||
        nalu.size() > kMaxPacketSize - size - message.size()) {
      throw std::length_error("SEI 视频包过大");
    }
    writer.Write(kUserDataUnregistered);
    writer.WriteLength(message.size());
    for (const auto byte : message) writer.Write(byte);
  }
  writer.Write(0x80);  // rbsp_trailing_bits on a byte boundary.

  if (length_size) {
    const auto length = nalu.size() - prefix_size;
    const auto max_length = (std::uint64_t{1} << (length_size * 8)) - 1;
    if (length > max_length)
      throw std::length_error("SEI NAL 超过长度前缀上限");
    for (std::size_t index = 0; index < prefix_size; ++index) {
      const auto shift = (prefix_size - index - 1) * 8;
      nalu[index] = static_cast<std::uint8_t>(length >> shift);
    }
  } else {
    nalu[prefix_size - 1] = 1;
  }

  if (nalu.size() > kMaxPacketSize - size)
    throw std::length_error("SEI 视频包过大");
  ffmpeg::Packet output;
  ffmpeg::FfmpegException::throwIfError(
      av_new_packet(output.get(), static_cast<int>(size + nalu.size())),
      "分配带 SEI 的视频包");
  ffmpeg::FfmpegException::throwIfError(
      av_packet_copy_props(output.get(), packet.get()),
      "复制带 SEI 的视频包属性");
  const auto* data = packet->data;
  const auto* insertion = data + first_slice->prefix;
  auto* dest = std::copy(data, insertion, output->data);
  dest = std::copy(nalu.begin(), nalu.end(), dest);
  std::copy(insertion, data + size, dest);
  av_packet_unref(packet.get());
  av_packet_move_ref(packet.get(), output.get());
  return true;
}

}  // namespace

bool IsValidVideoPacket(const ffmpeg::Packet& packet,
                        const ffmpeg::CodecParameters& codec) noexcept {
  const auto* parameters = codec.get();
  if (!parameters) return false;
  int length_size = 0;
  std::optional<NalPosition> first_slice;
  const auto status =
      ReadVideoPacket(packet, *parameters, length_size, first_slice);
  return status == VideoPacketStatus::kValid ||
         status == VideoPacketStatus::kUnsupportedCodec;
}

void WriteSei(ffmpeg::Packet& packet, const AVCodecContext& codec,
              const std::vector<std::vector<std::uint8_t>>& messages) {
  if (!messages.empty()) AppendSei(packet, codec, messages);
}

}  // namespace mw::streamer::internal

namespace mw::streamer::ffmpeg {

bool Packet::HasVideoSlice(const CodecParameters& codec) const {
  const auto* parameters = codec.get();
  if (!parameters) throw std::invalid_argument("SEI 需要视频编码参数");
  int length_size = 0;
  return internal::FindVideoSlice(*this, *parameters, length_size).has_value();
}

bool Packet::AppendSei(const CodecParameters& codec, const SeiUuid& uuid,
                       std::string_view data) {
  const auto* parameters = codec.get();
  if (!parameters) throw std::invalid_argument("SEI 需要视频编码参数");
  std::vector<std::vector<std::uint8_t>> messages(1);
  auto& message = messages.front();
  message.assign(uuid.begin(), uuid.end());
  message.insert(message.end(), data.begin(), data.end());
  return internal::AppendSei(*this, *parameters, messages);
}

}  // namespace mw::streamer::ffmpeg
