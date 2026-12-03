#include "mw/streamer/recorder/recorder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
}

#include "mw/streamer/ffmpeg/error.h"
#include "mw/streamer/ffmpeg/frame.h"

namespace {

using namespace std::chrono_literals;
namespace ffmpeg = mw::streamer::ffmpeg;
namespace fs = std::filesystem;
using mw::streamer::Recorder;
using mw::streamer::RecorderConfig;
using mw::streamer::RecorderState;
using mw::streamer::RecorderTimestampMapping;

class OutputDirectory final {
 public:
  OutputDirectory()
      : path_(fs::temp_directory_path() /
              ("mw-recorder-" + std::to_string(std::chrono::steady_clock::now()
                                                   .time_since_epoch()
                                                   .count()))) {
    fs::create_directories(path_);
  }
  ~OutputDirectory() {
    std::error_code error;
    fs::remove_all(path_, error);
  }
  std::string File(const std::string& name) const {
    return (path_ / name).generic_u8string();
  }

 private:
  fs::path path_;
};

struct FormatCloser {
  void operator()(AVFormatContext* context) const {
    avformat_close_input(&context);
  }
};

std::unique_ptr<AVFormatContext, FormatCloser> OpenMedia(
    const std::string& path) {
  AVFormatContext* raw = nullptr;
  REQUIRE(avformat_open_input(&raw, path.c_str(), nullptr, nullptr) >= 0);
  std::unique_ptr<AVFormatContext, FormatCloser> input(raw);
  REQUIRE(avformat_find_stream_info(input.get(), nullptr) >= 0);
  return input;
}

struct Media final {
  std::vector<ffmpeg::StreamInfo> streams;
  std::vector<ffmpeg::Packet> packets;

  explicit Media(bool video = true, bool audio = false,
                 const std::string& filename = "h264_aac.mp4") {
    const auto path = fs::u8path(MW_STREAMER_TEST_DATA_DIR) / filename;
    const auto input = OpenMedia(path.generic_u8string());
    std::vector<int> selected(input->nb_streams, -1);
    for (unsigned index = 0; index < input->nb_streams; ++index) {
      const auto* stream = input->streams[index];
      const auto type = stream->codecpar->codec_type;
      if ((video && type == AVMEDIA_TYPE_VIDEO) ||
          (audio && type == AVMEDIA_TYPE_AUDIO)) {
        ffmpeg::StreamInfo info;
        info.stream_index = type == AVMEDIA_TYPE_VIDEO ? 4 : 7;
        info.time_base = stream->time_base;
        info.codec_parameters = ffmpeg::CodecParameters(*stream->codecpar);
        selected[index] = static_cast<int>(streams.size());
        streams.push_back(std::move(info));
      }
    }
    REQUIRE(streams.size() == static_cast<std::size_t>(video + audio));
    ffmpeg::Packet packet;
    int result = 0;
    while ((result = av_read_frame(input.get(), packet.get())) >= 0) {
      const int selected_index =
          selected[static_cast<std::size_t>(packet->stream_index)];
      if (selected_index >= 0) {
        const auto& info = streams[static_cast<std::size_t>(selected_index)];
        packet->stream_index = info.stream_index;
        packet->time_base = info.time_base;
        const auto offset = av_rescale_q(10, AVRational{1, 1}, info.time_base);
        if (packet->pts != AV_NOPTS_VALUE) packet->pts += offset;
        if (packet->dts != AV_NOPTS_VALUE) packet->dts += offset;
        packets.push_back(packet.Ref());
      }
      packet.Unref();
    }
    REQUIRE(result == AVERROR_EOF);
    REQUIRE_FALSE(packets.empty());
  }
};

struct CodecCloser {
  void operator()(AVCodecContext* context) const {
    avcodec_free_context(&context);
  }
};

std::size_t DecodeCount(const ffmpeg::StreamInfo& stream,
                        const std::vector<ffmpeg::Packet>& packets,
                        bool decode_padding = false) {
  const auto* codec =
      avcodec_find_decoder(stream.codec_parameters.get()->codec_id);
  REQUIRE(codec != nullptr);
  std::unique_ptr<AVCodecContext, CodecCloser> decoder(
      avcodec_alloc_context3(codec));
  REQUIRE(decoder != nullptr);
  REQUIRE(avcodec_parameters_to_context(decoder.get(),
                                        stream.codec_parameters.get()) >= 0);
  decoder->pkt_timebase = stream.time_base;
  decoder->thread_count = 1;
  if (decode_padding) decoder->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
  REQUIRE(avcodec_open2(decoder.get(), codec, nullptr) >= 0);
  std::size_t count = 0;
  const auto receive = [&] {
    while (true) {
      ffmpeg::Frame frame;
      const int result = avcodec_receive_frame(decoder.get(), frame.get());
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      REQUIRE(result >= 0);
      ++count;
    }
  };
  for (const auto& packet : packets) {
    if (packet->stream_index != stream.stream_index) continue;
    REQUIRE(avcodec_send_packet(decoder.get(), packet.get()) >= 0);
    receive();
  }
  REQUIRE(avcodec_send_packet(decoder.get(), nullptr) >= 0);
  receive();
  return count;
}

void CheckRecording(const std::string& path, const Media& source,
                    const RecorderTimestampMapping* mapping = nullptr) {
  const auto input = OpenMedia(path);
  REQUIRE(input->nb_streams == source.streams.size());
  std::vector<ffmpeg::Packet> packets;
  ffmpeg::Packet packet;
  int result = 0;
  while ((result = av_read_frame(input.get(), packet.get())) >= 0) {
    packets.push_back(packet.Ref());
    packet.Unref();
  }
  REQUIRE(result == AVERROR_EOF);
  REQUIRE(packets.size() == source.packets.size());
  std::vector<std::int64_t> original_start;
  std::vector<std::int64_t> recorded_start;
  const bool mpegts = fs::u8path(path).extension() == ".m3u8";
  for (const auto& original : source.streams) {
    const int index = av_find_best_stream(
        input.get(), original.codec_parameters.get()->codec_type, -1, -1,
        nullptr, 0);
    REQUIRE(index >= 0);
    const auto* stream = input->streams[index];
    ffmpeg::StreamInfo recorded;
    recorded.stream_index = index;
    recorded.time_base = stream->time_base;
    recorded.codec_parameters = ffmpeg::CodecParameters(*stream->codecpar);
    CHECK(recorded.codec_parameters.get()->codec_id ==
          original.codec_parameters.get()->codec_id);
    // MPEG-TS keeps the AAC packets and does not carry MP4's trim metadata.
    const bool decode_padding =
        mpegts && stream->codecpar->codec_id == AV_CODEC_ID_AAC;
    const auto original_count =
        DecodeCount(original, source.packets, decode_padding);
    REQUIRE(original_count > 0);
    CHECK(DecodeCount(recorded, packets) == original_count);
    const auto first_original = std::find_if(
        source.packets.begin(), source.packets.end(), [&](const auto& item) {
          return item->stream_index == original.stream_index;
        });
    const auto first_recorded = std::find_if(
        packets.begin(), packets.end(),
        [&](const auto& item) { return item->stream_index == index; });
    REQUIRE(first_original != source.packets.end());
    REQUIRE(first_recorded != packets.end());
    if (mapping) {
      const auto track = std::find_if(
          mapping->tracks.begin(), mapping->tracks.end(),
          [&](const auto& item) {
            return item.input_stream_index == original.stream_index;
          });
      REQUIRE(track != mapping->tracks.end());
      CHECK(track->file_stream_index == index);
      CHECK(av_cmp_q(track->input_time_base, original.time_base) == 0);
      CHECK(av_cmp_q(track->file_time_base, stream->time_base) == 0);
      const auto offset =
          av_rescale_q(mapping->origin_pts, mapping->origin_time_base,
                       track->input_time_base);
      const auto mapped =
          av_rescale_q((*first_original)->pts - offset, track->input_time_base,
                       track->file_time_base);
      CHECK((*first_recorded)->pts >= mapped - 1);
      CHECK((*first_recorded)->pts <= mapped + 1);
    }
    original_start.push_back(av_rescale_q((*first_original)->pts,
                                          original.time_base, AV_TIME_BASE_Q));
    recorded_start.push_back(av_rescale_q((*first_recorded)->pts,
                                          recorded.time_base, AV_TIME_BASE_Q));
    std::int64_t last_dts = AV_NOPTS_VALUE;
    for (const auto& recorded_packet : packets) {
      if (recorded_packet->stream_index != index) continue;
      REQUIRE(recorded_packet->dts != AV_NOPTS_VALUE);
      if (last_dts != AV_NOPTS_VALUE) CHECK(recorded_packet->dts > last_dts);
      last_dts = recorded_packet->dts;
    }
  }
  if (source.streams.size() == 2) {
    // Both tracks must use a common origin; independently zeroing each track
    // would erase the source's audio/video presentation offset.
    const auto expected_offset = original_start[0] - original_start[1];
    const auto actual_offset = recorded_start[0] - recorded_start[1];
    CHECK(actual_offset >= expected_offset - 1000);
    CHECK(actual_offset <= expected_offset + 1000);
  }
}

bool WaitForState(Recorder& recorder, RecorderState state) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  do {
    if (recorder.status().state == state) return true;
    std::this_thread::sleep_for(2ms);
  } while (std::chrono::steady_clock::now() < deadline);
  return recorder.status().state == state;
}

struct OutputFormatCloser {
  void operator()(AVFormatContext* context) const {
    if (context->pb) avio_closep(&context->pb);
    avformat_free_context(context);
  }
};

void WriteAdts(const std::string& path, const Media& source) {
  REQUIRE(source.streams.size() == 1);
  AVFormatContext* raw = nullptr;
  REQUIRE(avformat_alloc_output_context2(&raw, nullptr, "adts", path.c_str()) >=
          0);
  std::unique_ptr<AVFormatContext, OutputFormatCloser> output(raw);
  REQUIRE(output != nullptr);
  auto* stream = avformat_new_stream(output.get(), nullptr);
  REQUIRE(stream != nullptr);
  REQUIRE(avcodec_parameters_copy(
              stream->codecpar,
              source.streams.front().codec_parameters.get()) >= 0);
  stream->time_base = source.streams.front().time_base;
  REQUIRE(avio_open(&output->pb, path.c_str(), AVIO_FLAG_WRITE) >= 0);
  REQUIRE(avformat_write_header(output.get(), nullptr) >= 0);
  for (const auto& original : source.packets) {
    auto packet = original.Ref();
    av_packet_rescale_ts(packet.get(), source.streams.front().time_base,
                         stream->time_base);
    packet->stream_index = stream->index;
    REQUIRE(av_interleaved_write_frame(output.get(), packet.get()) >= 0);
  }
  REQUIRE(av_write_trailer(output.get()) >= 0);
}

}  // namespace

TEST_CASE("Recorder writes independently decodable fragmented MP4",
          "[recorder][integration]") {
  bool video = true;
  bool audio = false;
  std::string filename = "h264_aac.mp4";
  SECTION("video") {}
  SECTION("audio") {
    video = false;
    audio = true;
  }
  SECTION("audio and video") { audio = true; }
  SECTION("H265 video") { filename = "h265_video.mp4"; }
  const Media media(video, audio, filename);
  const OutputDirectory output;
  Recorder recorder;
  CHECK(recorder.status().state == RecorderState::kStopped);
  CHECK_FALSE(recorder.timestamp_mapping());
  CHECK_FALSE(recorder.TrySubmitPacket(media.packets.front()));
  const auto path = output.File("record.mp4");
  REQUIRE(recorder.Start(media.streams, RecorderConfig{path}));
  CHECK_FALSE(recorder.timestamp_mapping());
  CHECK_FALSE(
      recorder.Start(media.streams, RecorderConfig{output.File("other.mp4")}));
  const auto original = media.packets.front().Clone();
  for (const auto& packet : media.packets) {
    REQUIRE(recorder.TrySubmitPacket(packet));
  }
  recorder.Stop();
  recorder.Stop();
  const auto status = recorder.status();
  CHECK(status.state == RecorderState::kStopped);
  CHECK(status.error.empty());
  CHECK(status.queue_bytes == 0);
  CHECK(status.written_packets == media.packets.size());
  CHECK(status.dropped_packets == 0);
  CHECK(media.packets.front()->pts == original->pts);
  CHECK(media.packets.front()->dts == original->dts);
  CHECK(media.packets.front()->duration == original->duration);
  CHECK(media.packets.front()->stream_index == original->stream_index);
  CHECK(av_cmp_q(media.packets.front()->time_base, original->time_base) == 0);
  REQUIRE(media.packets.front()->size == original->size);
  CHECK(std::equal(original->data, original->data + original->size,
                   media.packets.front()->data));
  const auto mapping = recorder.timestamp_mapping();
  REQUIRE(mapping);
  CHECK(mapping->tracks.size() == media.streams.size());
  CHECK(av_compare_ts(mapping->origin_pts, mapping->origin_time_base, 10,
                      AVRational{1, 1}) == 0);
  CheckRecording(path, media, &*mapping);
  REQUIRE(
      recorder.Start(media.streams, RecorderConfig{output.File("next.mp4")}));
  CHECK_FALSE(recorder.timestamp_mapping());
  recorder.Stop();
  CHECK_FALSE(recorder.timestamp_mapping());
}

TEST_CASE("Recorder transcodes PCM audio only where the container requires it",
          "[recorder][integration][audio]") {
  const bool alaw = GENERATE(false, true);
  const bool hls = GENERATE(false, true);
  const bool transcode = alaw || hls;
  constexpr int kSamplesPerPacket = 160;
  constexpr int kPackets = 7;
  constexpr int kSampleRate = 8000;
  ffmpeg::StreamInfo stream;
  stream.stream_index = 7;
  stream.time_base = {1, 90000};
  auto* parameters = stream.codec_parameters.get();
  parameters->codec_type = AVMEDIA_TYPE_AUDIO;
  parameters->codec_id = alaw ? AV_CODEC_ID_PCM_ALAW : AV_CODEC_ID_PCM_S16LE;
  parameters->sample_rate = kSampleRate;
  av_channel_layout_default(&parameters->ch_layout, 1);
  parameters->bits_per_coded_sample = alaw ? 8 : 16;
  parameters->block_align = alaw ? 1 : 2;

  const OutputDirectory output;
  const auto path = output.File(hls ? "audio.m3u8" : "audio.mp4");
  Recorder recorder;
  REQUIRE(recorder.Start({stream}, RecorderConfig{path}));
  ffmpeg::Packet source;
  REQUIRE(av_new_packet(source.get(),
                        kSamplesPerPacket * parameters->block_align) >= 0);
  std::fill_n(source->data, source->size, alaw ? 0xd5 : 0x00);
  source->time_base = stream.time_base;
  source->stream_index = stream.stream_index;
  source->duration =
      av_rescale_q(kSamplesPerPacket, {1, kSampleRate}, stream.time_base);
  const auto start = av_rescale_q(10, {1, 1}, stream.time_base);
  for (int i = 0; i < kPackets; ++i) {
    source->pts = source->dts = start + i * source->duration;
    REQUIRE(recorder.TrySubmitPacket(source));
  }
  recorder.Stop();
  const auto status = recorder.status();
  INFO(status.error);
  REQUIRE(status.state == RecorderState::kStopped);
  CHECK(status.dropped_packets == 0);
  const auto mapping = recorder.timestamp_mapping();
  REQUIRE(mapping);
  CHECK(av_compare_ts(mapping->origin_pts, mapping->origin_time_base, start,
                      stream.time_base) == 0);
  REQUIRE(mapping->tracks.size() == 1);
  CHECK(mapping->tracks.front().input_stream_index == stream.stream_index);
  CHECK(av_cmp_q(mapping->tracks.front().input_time_base, stream.time_base) ==
        0);

  const auto input = OpenMedia(path);
  REQUIRE(input->nb_streams == 1);
  const auto* audio = input->streams[0];
  CHECK(audio->codecpar->codec_id ==
        (transcode ? AV_CODEC_ID_AAC : AV_CODEC_ID_PCM_S16LE));
  CHECK(audio->codecpar->ch_layout.nb_channels == 1);
  ffmpeg::StreamInfo recorded;
  recorded.stream_index = 0;
  recorded.time_base = audio->time_base;
  recorded.codec_parameters = ffmpeg::CodecParameters(*audio->codecpar);
  std::vector<ffmpeg::Packet> packets;
  std::int64_t samples = 0;
  ffmpeg::Packet packet;
  int result;
  while ((result = av_read_frame(input.get(), packet.get())) >= 0) {
    if (!transcode) {
      REQUIRE(packet->size % source->size == 0);
      CHECK(std::all_of(packet->data, packet->data + packet->size,
                        [](auto byte) { return byte == 0; }));
    }
    samples += av_rescale_q(packet->duration, audio->time_base,
                            {1, audio->codecpar->sample_rate});
    packets.push_back(packet.Ref());
    packet.Unref();
  }
  REQUIRE(result == AVERROR_EOF);
  CHECK(DecodeCount(recorded, packets) > 0);
  const auto expected_samples = av_rescale(
      kPackets * kSamplesPerPacket, audio->codecpar->sample_rate, kSampleRate);
  CHECK(samples >= expected_samples);
  CHECK(samples <= expected_samples + (transcode ? 2048 : 0));
}

TEST_CASE("Recorder copies MP3 into MPEG-TS HLS and MP4",
          "[recorder][integration][audio][hls]") {
  const bool hls = GENERATE(false, true);
  constexpr int kSampleRate = 48000;
  constexpr int kSamplesPerFrame = 1152;
  constexpr int kFrameBytes = 384;
  constexpr int kFrames = 8;
  // MPEG-1 Layer III at 128 kbps, 48 kHz, stereo, without CRC. Zeroed side
  // information and main data encode silence without a bit reservoir.
  const std::array<std::uint8_t, 4> header{0xff, 0xfb, 0x94, 0x00};

  ffmpeg::StreamInfo stream;
  stream.stream_index = 7;
  stream.time_base = {1, 90000};
  auto* parameters = stream.codec_parameters.get();
  parameters->codec_type = AVMEDIA_TYPE_AUDIO;
  parameters->codec_id = AV_CODEC_ID_MP3;
  parameters->sample_rate = kSampleRate;
  av_channel_layout_default(&parameters->ch_layout, 2);

  const OutputDirectory output;
  const auto path = output.File(hls ? "audio.m3u8" : "audio.mp4");
  Recorder recorder;
  REQUIRE(recorder.Start({stream}, RecorderConfig{path}));
  ffmpeg::Packet source;
  REQUIRE(av_new_packet(source.get(), kFrameBytes) >= 0);
  std::fill_n(source->data, source->size, 0);
  std::copy(header.begin(), header.end(), source->data);
  source->stream_index = stream.stream_index;
  source->time_base = stream.time_base;
  source->duration =
      av_rescale_q(kSamplesPerFrame, {1, kSampleRate}, stream.time_base);
  const auto start = av_rescale_q(10, {1, 1}, stream.time_base);
  for (int i = 0; i < kFrames; ++i) {
    source->pts = source->dts = start + i * source->duration;
    REQUIRE(recorder.TrySubmitPacket(source));
  }
  recorder.Stop();
  const auto status = recorder.status();
  INFO(status.error);
  REQUIRE(status.state == RecorderState::kStopped);
  CHECK(status.dropped_packets == 0);
  const auto mapping = recorder.timestamp_mapping();
  REQUIRE(mapping);
  CHECK(av_compare_ts(mapping->origin_pts, mapping->origin_time_base, start,
                      stream.time_base) == 0);

  const auto input = OpenMedia(path);
  REQUIRE(input->nb_streams == 1);
  const auto* audio = input->streams[0];
  CHECK(audio->codecpar->codec_id == AV_CODEC_ID_MP3);
  ffmpeg::StreamInfo recorded;
  recorded.stream_index = 0;
  recorded.time_base = audio->time_base;
  recorded.codec_parameters = ffmpeg::CodecParameters(*audio->codecpar);
  std::vector<ffmpeg::Packet> packets;
  ffmpeg::Packet packet;
  int result;
  while ((result = av_read_frame(input.get(), packet.get())) >= 0) {
    REQUIRE(packet->size == kFrameBytes);
    CHECK(std::equal(source->data, source->data + kFrameBytes, packet->data));
    packets.push_back(packet.Ref());
    packet.Unref();
  }
  REQUIRE(result == AVERROR_EOF);
  CHECK(DecodeCount(recorded, packets) == kFrames);
}

TEST_CASE("Recorder publishes MPEG-TS HLS EVENT while recording",
          "[recorder][integration][hls]") {
  const Media media(true, true, "seek_h264_aac.mp4");
  const OutputDirectory output;
  const auto path = output.File("input.m3u8");
  Recorder recorder;
  RecorderConfig config{path};
  config.hls_event_playlist = true;
  REQUIRE(recorder.Start(media.streams, config));
  for (const auto& packet : media.packets) {
    REQUIRE(recorder.TrySubmitPacket(packet));
  }
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (!fs::exists(fs::u8path(path)) &&
         recorder.status().state == RecorderState::kRunning &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(2ms);
  }
  INFO(recorder.status().error);
  REQUIRE(fs::exists(fs::u8path(path)));
  const auto read_playlist = [](const std::string& filename) {
    std::ifstream input(fs::u8path(filename));
    REQUIRE(input);
    return std::string(std::istreambuf_iterator<char>(input),
                       std::istreambuf_iterator<char>());
  };
  const auto live_playlist = read_playlist(path);
  CHECK(live_playlist.find("#EXT-X-TARGETDURATION:5\n") != std::string::npos);
  CHECK(live_playlist.find("#EXT-X-MAP") == std::string::npos);
  CHECK(live_playlist.find("input_00000.ts") != std::string::npos);
  CHECK(live_playlist.find("#EXT-X-PLAYLIST-TYPE:EVENT") != std::string::npos);
  CHECK(live_playlist.find("#EXT-X-ENDLIST") == std::string::npos);
  CHECK(live_playlist.find("#EXT-X-STREAM-INF") == std::string::npos);
  CHECK_FALSE(fs::exists(fs::u8path(output.File("input_media.m3u8"))));
  CHECK_FALSE(fs::exists(fs::u8path(output.File("input_init.mp4"))));
  const auto segment = OpenMedia(output.File("input_00000.ts"));
  CHECK(std::string(segment->iformat->name) == "mpegts");

  recorder.Stop();
  INFO(recorder.status().error);
  REQUIRE(recorder.status().state == RecorderState::kStopped);
  CHECK(read_playlist(path).find("#EXT-X-ENDLIST") != std::string::npos);
  const auto mapping = recorder.timestamp_mapping();
  REQUIRE(mapping);
  CheckRecording(path, media, &*mapping);

  config.path = output.File("invalid.mp4");
  CHECK_THROWS_AS(recorder.Start(media.streams, config), std::invalid_argument);
}

TEST_CASE("Recorder packages H265 and per-frame SEI into HLS VOD",
          "[recorder][integration][hls]") {
  Media media(true, true, "h265_aac.mp4");
  std::vector<const ffmpeg::Packet*> video_packets;
  for (auto& packet : media.packets) {
    if (packet->stream_index != 4) continue;
    // Four-byte NAL length, HEVC prefix SEI, type and payload length, UUID,
    // per-frame byte and RBSP trailing bits.
    const auto frame =
        static_cast<std::uint8_t>(video_packets.size() % 255 + 1);
    const std::array<std::uint8_t, 26> sei{
        0,    0,    0,    22,   0x4e, 1,    5,     17,   0x33,
        0x5d, 0x3d, 0x67, 0xb5, 0x4f, 0x4c, 0x2c,  0x88, 0xa4,
        0xec, 0xed, 0xb5, 0xfc, 0x6d, 0x57, frame, 0x80};
    ffmpeg::Packet tagged;
    REQUIRE(av_new_packet(tagged.get(),
                          packet->size + static_cast<int>(sei.size())) >= 0);
    REQUIRE(av_packet_copy_props(tagged.get(), packet.get()) >= 0);
    auto* slices = std::copy(sei.begin(), sei.end(), tagged->data);
    std::copy_n(packet->data, packet->size, slices);
    packet = std::move(tagged);
    video_packets.push_back(&packet);
  }

  const OutputDirectory output;
  const auto path = output.File("record.m3u8");
  Recorder recorder;
  REQUIRE(recorder.Start(media.streams, RecorderConfig{path}));
  for (const auto& packet : media.packets) {
    REQUIRE(recorder.TrySubmitPacket(packet));
  }
  recorder.Stop();
  const auto status = recorder.status();
  INFO(status.error);
  REQUIRE(status.state == RecorderState::kStopped);
  CHECK(status.written_packets == media.packets.size());
  const auto mapping = recorder.timestamp_mapping();
  REQUIRE(mapping);
  CheckRecording(path, media, &*mapping);

  std::ifstream playlist_file(fs::u8path(path));
  REQUIRE(playlist_file);
  const std::string playlist((std::istreambuf_iterator<char>(playlist_file)),
                             std::istreambuf_iterator<char>());
  CHECK(playlist.find("#EXT-X-PLAYLIST-TYPE:VOD") != std::string::npos);
  CHECK(playlist.find("#EXT-X-ENDLIST") != std::string::npos);
  CHECK(playlist.find("#EXT-X-MAP") == std::string::npos);
  CHECK(playlist.find("record_00000.ts") != std::string::npos);
  CHECK(playlist.find("record_00001.ts") == std::string::npos);

  const auto input = OpenMedia(path);
  const auto video =
      av_find_best_stream(input.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  REQUIRE(video >= 0);
  ffmpeg::Packet packet;
  std::size_t index = 0;
  int result;
  while ((result = av_read_frame(input.get(), packet.get())) >= 0) {
    if (packet->stream_index == video) {
      REQUIRE(index < video_packets.size());
      const auto& expected = *video_packets[index++];
      // MPEG-TS carries Annex B, so AVCC length prefixes may change. Check
      // the complete SEI NAL contents and their association with each frame.
      CHECK(std::search(packet->data, packet->data + packet->size,
                        expected->data + 4,
                        expected->data + 26) != packet->data + packet->size);
    }
    packet.Unref();
  }
  CHECK(result == AVERROR_EOF);
  CHECK(index == video_packets.size());
}

TEST_CASE("Recorder preserves raw AAC without AudioSpecificConfig",
          "[recorder][integration][raw-aac]") {
  bool video = false;
  SECTION("audio only") {}
  SECTION("audio and video") { video = true; }
  const Media original(video, true);
  auto streams = original.streams;
  for (auto& stream : streams) {
    auto* parameters = stream.codec_parameters.get();
    if (parameters->codec_id != AV_CODEC_ID_AAC) continue;
    REQUIRE(parameters->extradata_size > 0);
    av_freep(&parameters->extradata);
    parameters->extradata_size = 0;
    parameters->profile = AV_PROFILE_UNKNOWN;
  }
  std::vector<ffmpeg::Packet> snapshots;
  for (const auto& packet : original.packets)
    snapshots.push_back(packet.Clone());
  const OutputDirectory output;
  const auto path = output.File("raw-aac.mp4");
  Recorder recorder;
  REQUIRE(recorder.Start(streams, RecorderConfig{path}));
  bool accepted = true;
  for (const auto& packet : original.packets) {
    if (!recorder.TrySubmitPacket(packet)) {
      accepted = false;
      break;
    }
  }
  recorder.Stop();
  const auto status = recorder.status();
  INFO(status.error);
  REQUIRE(status.state == RecorderState::kStopped);
  CHECK(accepted);
  CHECK(status.error.empty());
  CHECK(status.written_packets == original.packets.size());
  CHECK(status.dropped_packets == 0);
  CHECK(status.queue_bytes == 0);
  for (std::size_t index = 0; index < original.packets.size(); ++index) {
    const auto& packet = original.packets[index];
    const auto& snapshot = snapshots[index];
    CHECK(packet->pts == snapshot->pts);
    CHECK(packet->dts == snapshot->dts);
    CHECK(packet->duration == snapshot->duration);
    CHECK(packet->stream_index == snapshot->stream_index);
    CHECK(av_cmp_q(packet->time_base, snapshot->time_base) == 0);
    REQUIRE(packet->size == snapshot->size);
    CHECK(std::equal(snapshot->data, snapshot->data + snapshot->size,
                     packet->data));
  }

  const auto recorded = OpenMedia(path);
  const int audio_index = av_find_best_stream(
      recorded.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  REQUIRE(audio_index >= 0);
  std::vector<ffmpeg::Packet> audio_packets;
  ffmpeg::Packet packet;
  int result = 0;
  while ((result = av_read_frame(recorded.get(), packet.get())) >= 0) {
    if (packet->stream_index == audio_index)
      audio_packets.push_back(packet.Ref());
    packet.Unref();
  }
  REQUIRE(result == AVERROR_EOF);
  std::size_t audio_count = 0;
  for (const auto& item : original.packets) {
    const auto source =
        std::find_if(original.streams.begin(), original.streams.end(),
                     [&](const auto& stream) {
                       return stream.stream_index == item->stream_index;
                     });
    REQUIRE(source != original.streams.end());
    if (source->codec_parameters.get()->codec_id != AV_CODEC_ID_AAC) continue;
    REQUIRE(audio_count < audio_packets.size());
    REQUIRE(item->size > 2);
    REQUIRE_FALSE((item->data[0] == 0xff && (item->data[1] & 0xf6) == 0xf0));
    const auto& actual = audio_packets[audio_count++];
    REQUIRE(actual->size == item->size);
    CHECK(std::equal(item->data, item->data + item->size, actual->data));
  }
  CHECK(audio_packets.size() == audio_count);
  REQUIRE(audio_count > 0);
  CheckRecording(path, original);
}

TEST_CASE("Recorder writes decodable MPEG-TS from raw AAC without config",
          "[recorder][integration][raw-aac][hls]") {
  const Media media(true, true);
  auto streams = media.streams;
  for (auto& stream : streams) {
    auto* parameters = stream.codec_parameters.get();
    if (parameters->codec_id != AV_CODEC_ID_AAC) continue;
    REQUIRE(parameters->extradata_size > 0);
    av_freep(&parameters->extradata);
    parameters->extradata_size = 0;
    parameters->profile = AV_PROFILE_UNKNOWN;
  }

  const OutputDirectory output;
  const auto path = output.File("raw-aac.m3u8");
  Recorder recorder;
  REQUIRE(recorder.Start(streams, RecorderConfig{path}));
  for (const auto& packet : media.packets)
    REQUIRE(recorder.TrySubmitPacket(packet));
  recorder.Stop();
  const auto status = recorder.status();
  INFO(status.error);
  REQUIRE(status.state == RecorderState::kStopped);
  CHECK(status.dropped_packets == 0);

  const auto recorded = OpenMedia(path);
  ffmpeg::StreamInfo audio;
  audio.stream_index = av_find_best_stream(recorded.get(), AVMEDIA_TYPE_AUDIO,
                                           -1, -1, nullptr, 0);
  REQUIRE(audio.stream_index >= 0);
  audio.time_base = recorded->streams[audio.stream_index]->time_base;
  const auto* parameters = recorded->streams[audio.stream_index]->codecpar;
  CHECK(parameters->codec_id == AV_CODEC_ID_AAC);
  audio.codec_parameters = ffmpeg::CodecParameters(*parameters);
  std::vector<ffmpeg::Packet> packets;
  ffmpeg::Packet packet;
  int result;
  while ((result = av_read_frame(recorded.get(), packet.get())) >= 0) {
    if (packet->stream_index == audio.stream_index)
      packets.push_back(packet.Ref());
    packet.Unref();
  }
  REQUIRE(result == AVERROR_EOF);
  CHECK(DecodeCount(audio, packets) > 0);
}

TEST_CASE("Recorder converts ADTS AAC into decodable fragmented MP4",
          "[recorder][integration][adts]") {
  const Media original(false, true);
  const OutputDirectory output;
  const auto adts_path = output.File("source.aac");
  WriteAdts(adts_path, original);
  const auto input = OpenMedia(adts_path);
  REQUIRE(input->nb_streams == 1);
  auto stream = original.streams.front();
  stream.time_base = input->streams[0]->time_base;
  SECTION("source retains AudioSpecificConfig") {
    REQUIRE(stream.codec_parameters.get()->extradata_size > 0);
  }
  SECTION("source has no AudioSpecificConfig") {
    av_freep(&stream.codec_parameters.get()->extradata);
    stream.codec_parameters.get()->extradata_size = 0;
    stream.codec_parameters.get()->profile = AV_PROFILE_UNKNOWN;
  }
  std::vector<ffmpeg::Packet> packets;
  ffmpeg::Packet packet;
  int result = 0;
  while ((result = av_read_frame(input.get(), packet.get())) >= 0) {
    packet->stream_index = stream.stream_index;
    packet->time_base = stream.time_base;
    REQUIRE(packet->size > 7);
    REQUIRE(packet->data[0] == 0xff);
    REQUIRE((packet->data[1] & 0xf6) == 0xf0);
    packets.push_back(packet.Clone());
    packet.Unref();
  }
  REQUIRE(result == AVERROR_EOF);
  REQUIRE(packets.size() == original.packets.size());
  std::vector<ffmpeg::Packet> snapshots;
  for (const auto& item : packets) snapshots.push_back(item.Clone());
  const auto path = output.File("adts.mp4");
  Recorder recorder;
  REQUIRE(recorder.Start({stream}, RecorderConfig{path}));
  for (const auto& item : packets) REQUIRE(recorder.TrySubmitPacket(item));
  recorder.Stop();
  const auto status = recorder.status();
  INFO(status.error);
  REQUIRE(status.state == RecorderState::kStopped);
  CHECK(status.error.empty());
  CHECK(status.written_packets == packets.size());
  CHECK(status.dropped_packets == 0);
  CHECK(status.queue_bytes == 0);
  const auto recorded = OpenMedia(path);
  REQUIRE(recorded->nb_streams == 1);
  CHECK(recorded->streams[0]->codecpar->extradata_size > 0);
  for (std::size_t index = 0; index < packets.size(); ++index) {
    const auto& actual = packets[index];
    const auto& snapshot = snapshots[index];
    CHECK(actual->pts == snapshot->pts);
    CHECK(actual->dts == snapshot->dts);
    CHECK(actual->duration == snapshot->duration);
    CHECK(actual->stream_index == snapshot->stream_index);
    CHECK(av_cmp_q(actual->time_base, snapshot->time_base) == 0);
    REQUIRE(actual->size == snapshot->size);
    CHECK(std::equal(snapshot->data, snapshot->data + snapshot->size,
                     actual->data));
  }
  // ADTS does not retain MP4's SKIP_SAMPLES packet metadata. Compare against
  // the actual demuxed ADTS packets, using ASC for standalone decoding even
  // when the Recorder was intentionally given no extradata.
  auto adts_source = original;
  adts_source.streams.front().time_base = stream.time_base;
  adts_source.packets = std::move(snapshots);
  const auto mapping = recorder.timestamp_mapping();
  REQUIRE(mapping);
  CheckRecording(path, adts_source, &*mapping);
}

TEST_CASE("Recorder Drain finalizes asynchronously before Stop joins",
          "[recorder][integration][drain]") {
  const Media media(true, true);
  const OutputDirectory output;
  const auto path = output.File("drained.mp4");
  Recorder recorder;
  REQUIRE(recorder.Start(media.streams, RecorderConfig{path}));
  for (const auto& packet : media.packets) {
    REQUIRE(recorder.TrySubmitPacket(packet));
  }
  recorder.Drain();
  CHECK_FALSE(recorder.TrySubmitPacket(media.packets.front()));
  // Finalization must finish without Stop joining or driving the worker.
  REQUIRE(WaitForState(recorder, RecorderState::kStopped));
  const auto status = recorder.status();
  CHECK(status.error.empty());
  CHECK(status.queue_bytes == 0);
  CHECK(status.written_packets == media.packets.size());
  CHECK(status.dropped_packets == 0);
  recorder.Stop();
  CheckRecording(path, media);
}

TEST_CASE("Recorder validates parameters without starting a session",
          "[recorder]") {
  const Media media;
  const OutputDirectory output;
  Recorder recorder;
  CHECK_THROWS_AS(recorder.Start({}, RecorderConfig{output.File("empty.mp4")}),
                  std::invalid_argument);
  CHECK_THROWS_AS(recorder.Start(media.streams, RecorderConfig{}),
                  std::invalid_argument);
  CHECK_THROWS_AS(recorder.Start(media.streams,
                                 RecorderConfig{output.File("unsupported.ts")}),
                  std::invalid_argument);
  CHECK_THROWS_AS(
      recorder.Start(media.streams, RecorderConfig{output.File("zero.mp4"), 0}),
      std::invalid_argument);
  auto invalid = media.streams;
  invalid.front().time_base = {0, 1};
  CHECK_THROWS_AS(
      recorder.Start(invalid, RecorderConfig{output.File("invalid.mp4")}),
      std::invalid_argument);
  CHECK(recorder.status().state == RecorderState::kStopped);
}

TEST_CASE("Recorder owns submitted packets and drains on destruction",
          "[recorder]") {
  const OutputDirectory output;
  const auto path = output.File("owned.mp4");
  const Media expected;
  {
    Recorder recorder;
    REQUIRE(recorder.Start(expected.streams, RecorderConfig{path}));
    // Release every caller-owned packet before the recorder is destroyed.
    Media submitted;
    for (auto& packet : submitted.packets) {
      REQUIRE(recorder.TrySubmitPacket(packet));
      packet.Unref();
    }
  }
  CheckRecording(path, expected);
}

TEST_CASE("Recorder accepts concurrent audio and video producers",
          "[recorder]") {
  const Media media(true, true);
  const OutputDirectory output;
  const auto path = output.File("concurrent.mp4");
  Recorder recorder;
  REQUIRE(recorder.Start(media.streams, RecorderConfig{path}));
  std::atomic<bool> accepted{true};
  const auto submit = [&](int index) {
    for (const auto& packet : media.packets) {
      if (packet->stream_index == index && !recorder.TrySubmitPacket(packet))
        accepted = false;
    }
  };
  std::thread video([&] { submit(4); });
  std::thread audio([&] { submit(7); });
  video.join();
  audio.join();
  recorder.Stop();
  REQUIRE(accepted.load());
  CHECK(recorder.status().written_packets == media.packets.size());
  CHECK(recorder.status().dropped_packets == 0);
  CheckRecording(path, media);
}

TEST_CASE("Recorder rejects invalid packets without failing its session",
          "[recorder]") {
  const Media media;
  const OutputDirectory output;
  Recorder recorder;
  REQUIRE(
      recorder.Start(media.streams, RecorderConfig{output.File("valid.mp4")}));
  CHECK_THROWS_AS(recorder.TrySubmitPacket(ffmpeg::Packet{}),
                  std::invalid_argument);
  auto unknown = media.packets.front().Clone();
  unknown->stream_index = 100;
  CHECK_THROWS_AS(recorder.TrySubmitPacket(unknown), std::invalid_argument);
  auto untimed = media.packets.front().Clone();
  untimed->pts = AV_NOPTS_VALUE;
  untimed->dts = AV_NOPTS_VALUE;
  CHECK_THROWS_AS(recorder.TrySubmitPacket(untimed), std::invalid_argument);
  CHECK(recorder.status().state == RecorderState::kRunning);
  for (const auto& packet : media.packets) {
    REQUIRE(recorder.TrySubmitPacket(packet));
  }
  recorder.Stop();
  CHECK(recorder.status().dropped_packets == 0);
  CheckRecording(output.File("valid.mp4"), media);
}

TEST_CASE("Recorder bounds its packet queue and can restart", "[recorder]") {
  const Media media;
  const OutputDirectory output;
  Recorder recorder;
  int errors = 0;
  recorder.SetOnError([&](std::exception_ptr) { ++errors; });
  REQUIRE(recorder.Start(media.streams,
                         RecorderConfig{output.File("bounded.mp4"), 1}));
  for (const auto& packet : media.packets) {
    REQUIRE(packet->size > 1);
    CHECK_FALSE(recorder.TrySubmitPacket(packet));
  }
  CHECK(recorder.status().queue_bytes == 0);
  CHECK(recorder.status().dropped_packets == media.packets.size());
  recorder.Stop();
  CHECK(recorder.status().written_packets == 0);
  CHECK(errors == 0);
  REQUIRE(recorder.Start(media.streams,
                         RecorderConfig{output.File("restart.mp4")}));
  CHECK(recorder.status().dropped_packets == 0);
  for (const auto& packet : media.packets) {
    REQUIRE(recorder.TrySubmitPacket(packet));
  }
  recorder.Stop();
  CHECK(errors == 0);
  CheckRecording(output.File("restart.mp4"), media);
}

TEST_CASE("Recorder notifies once per failed session outside locks",
          "[recorder]") {
  const Media media;
  const OutputDirectory output;
  Recorder recorder;
  int notifications = 0;
  std::exception_ptr failure;
  mw::streamer::RecorderStatus observed;
  recorder.SetOnError([&](std::exception_ptr error) {
    ++notifications;
    failure = error;
    observed = recorder.status();
    // Callback configuration is safe from within a notification.
    recorder.SetOnError({});
  });
  CHECK_THROWS_AS(
      recorder.Start(media.streams, RecorderConfig{output.File("bad.ts")}),
      std::invalid_argument);
  CHECK(notifications == 0);
  REQUIRE(recorder.Start(media.streams,
                         RecorderConfig{output.File("missing/failed.mp4")}));
  recorder.Stop();
  CHECK(notifications == 1);
  CHECK(observed.state == RecorderState::kFailed);
  CHECK(observed.queue_bytes == 0);
  CHECK_FALSE(observed.error.empty());
  REQUIRE(failure != nullptr);
  try {
    std::rethrow_exception(failure);
  } catch (const ffmpeg::FfmpegException& error) {
    CHECK(error.error_code() == AVERROR(ENOENT));
    CHECK(observed.error == error.what());
  }
  recorder.Stop();
  CHECK(notifications == 1);
  REQUIRE(recorder.Start(media.streams,
                         RecorderConfig{output.File("missing/again.mp4")}));
  recorder.Stop();
  CHECK(recorder.status().state == RecorderState::kFailed);
  CHECK(notifications == 1);
}

TEST_CASE("Recorder contains observer exceptions and retains registration",
          "[recorder]") {
  bool unknown = false;
  SECTION("standard exception") {}
  SECTION("unknown exception") { unknown = true; }
  const Media media;
  const OutputDirectory output;
  Recorder recorder;
  int notifications = 0;
  recorder.SetOnError([&](std::exception_ptr) {
    ++notifications;
    if (unknown) throw 42;
    throw std::runtime_error("observer failure");
  });
  for (int session = 0; session < 2; ++session) {
    REQUIRE(recorder.Start(media.streams,
                           RecorderConfig{output.File("missing/failed.mp4")}));
    recorder.Stop();
    CHECK(recorder.status().state == RecorderState::kFailed);
    CHECK(recorder.status().error.find("observer failure") ==
          std::string::npos);
    CHECK(notifications == session + 1);
  }
  REQUIRE(recorder.Start(media.streams,
                         RecorderConfig{output.File("recovered.mp4")}));
  for (const auto& packet : media.packets) {
    REQUIRE(recorder.TrySubmitPacket(packet));
  }
  recorder.Stop();
  CHECK(notifications == 2);
  CHECK(recorder.status().state == RecorderState::kStopped);
  CheckRecording(output.File("recovered.mp4"), media);
}

TEST_CASE("Recorder reports asynchronous file failure and recovers on restart",
          "[recorder]") {
  const Media media;
  const OutputDirectory output;
  Recorder recorder;
  REQUIRE(recorder.Start(media.streams,
                         RecorderConfig{output.File("missing/failed.mp4")}));
  REQUIRE(WaitForState(recorder, RecorderState::kFailed));
  CHECK_FALSE(recorder.status().error.empty());
  CHECK(recorder.status().queue_bytes == 0);
  CHECK_FALSE(recorder.TrySubmitPacket(media.packets.front()));
  CHECK_FALSE(recorder.Start(media.streams,
                             RecorderConfig{output.File("before_stop.mp4")}));
  recorder.Stop();
  CHECK(recorder.status().state == RecorderState::kFailed);
  CHECK_FALSE(recorder.status().error.empty());
  REQUIRE(recorder.Start(media.streams,
                         RecorderConfig{output.File("recovered.mp4")}));
  for (const auto& packet : media.packets) {
    REQUIRE(recorder.TrySubmitPacket(packet));
  }
  recorder.Stop();
  CHECK(recorder.status().state == RecorderState::kStopped);
  CHECK(recorder.status().error.empty());
  CheckRecording(output.File("recovered.mp4"), media);
}

#if defined(__linux__)
TEST_CASE("Recorder exposes write failures without a callback", "[recorder]") {
  const Media media;
  const OutputDirectory output;
  const auto path = output.File("full.mp4");
  fs::create_symlink("/dev/full", fs::u8path(path));
  Recorder recorder;
  REQUIRE(recorder.Start(media.streams, RecorderConfig{path}));
  for (const auto& packet : media.packets) {
    recorder.TrySubmitPacket(packet);
  }
  recorder.Stop();
  CHECK(recorder.status().state == RecorderState::kFailed);
  CHECK_FALSE(recorder.status().error.empty());
  CHECK(recorder.status().queue_bytes == 0);
}
#endif
