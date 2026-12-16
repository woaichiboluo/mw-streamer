#include "mw/streamer/input/av_media_source.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/samplefmt.h>
}

#include <fmt/format.h>

#include "mw/streamer/ffmpeg/error.h"
#include "mw/streamer/platform/wait_signal.h"

namespace {

using namespace std::chrono_literals;
using mw::streamer::AvDecoderReadStatus;
using mw::streamer::AvMediaSource;
using mw::streamer::AvMediaSourceConfig;
using mw::streamer::AvMediaSourceState;
using mw::streamer::internal::WaitSignal;
namespace ffmpeg = mw::streamer::ffmpeg;

std::string SamplePath(std::string_view name = "h264_aac.mp4") {
  return fmt::format("{}/{}", MW_AV_MEDIA_SOURCE_TEST_DATA_DIR, name);
}

template <typename Predicate>
bool WaitFor(Predicate predicate, std::chrono::milliseconds timeout = 5s) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

template <typename Predicate>
bool WaitForSignal(WaitSignal& signal, Predicate predicate) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  for (;;) {
    const auto revision = signal.GetRevision();
    if (predicate()) return true;
    if (!signal.WaitUntil(revision, deadline)) return predicate();
  }
}

struct FormatDeleter {
  void operator()(AVFormatContext* context) const {
    avformat_close_input(&context);
  }
};

struct CodecDeleter {
  void operator()(AVCodecContext* context) const {
    avcodec_free_context(&context);
  }
};

struct Track {
  ffmpeg::StreamInfo stream;
  std::vector<ffmpeg::Packet> packets;
};

struct NativeSource {
  std::optional<Track> video;
  std::optional<Track> audio;
  std::vector<ffmpeg::Packet> packets;
};

NativeSource ReadNative(const std::string& path) {
  AVFormatContext* context = nullptr;
  const int opened =
      avformat_open_input(&context, path.c_str(), nullptr, nullptr);
  std::unique_ptr<AVFormatContext, FormatDeleter> owner(context);
  REQUIRE((opened >= 0));
  REQUIRE((avformat_find_stream_info(context, nullptr) >= 0));
  NativeSource result;
  for (unsigned int index = 0; index < context->nb_streams; ++index) {
    const auto* stream = context->streams[index];
    const auto type = stream->codecpar->codec_type;
    auto* selected = type == AVMEDIA_TYPE_VIDEO ? &result.video : &result.audio;
    if ((type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO) || *selected)
      continue;
    Track track;
    track.stream = {stream->index, ffmpeg::CodecParameters(*stream->codecpar),
                    stream->time_base};
    track.stream.frame_rate = stream->avg_frame_rate;
    track.stream.base_frame_rate = stream->r_frame_rate;
    track.stream.decoder_frame_rate =
        av_guess_frame_rate(context, context->streams[index], nullptr);
    track.stream.sample_aspect_ratio =
        av_guess_sample_aspect_ratio(context, context->streams[index], nullptr);
    *selected = std::move(track);
  }
  for (;;) {
    ffmpeg::Packet packet;
    const int code = av_read_frame(context, packet.get());
    if (code == AVERROR_EOF) break;
    REQUIRE((code >= 0));
    result.packets.push_back(packet.Ref());
    if (result.video &&
        packet->stream_index == result.video->stream.stream_index) {
      result.video->packets.push_back(std::move(packet));
    } else if (result.audio &&
               packet->stream_index == result.audio->stream.stream_index) {
      result.audio->packets.push_back(std::move(packet));
    }
  }
  return result;
}

struct FrameRecord {
  std::int64_t pts = AV_NOPTS_VALUE;
  int format = -1;
  int width = 0;
  int height = 0;
  int samples = 0;
  int sample_rate = 0;
  int channels = 0;
  std::vector<std::uint8_t> bytes;
  bool operator==(const FrameRecord& other) const {
    return pts == other.pts && format == other.format && width == other.width &&
           height == other.height && samples == other.samples &&
           sample_rate == other.sample_rate && channels == other.channels &&
           bytes == other.bytes;
  }
};

FrameRecord Record(const AVFrame& frame) {
  FrameRecord record;
  record.pts = frame.pts;
  record.format = frame.format;
  record.width = frame.width;
  record.height = frame.height;
  record.samples = frame.nb_samples;
  record.sample_rate = frame.sample_rate;
  record.channels = frame.ch_layout.nb_channels;
  if (frame.nb_samples > 0) {
    const auto format = static_cast<AVSampleFormat>(frame.format);
    const bool planar = av_sample_fmt_is_planar(format) != 0;
    const int planes = planar ? frame.ch_layout.nb_channels : 1;
    const int bytes = frame.nb_samples * av_get_bytes_per_sample(format) *
                      (planar ? 1 : frame.ch_layout.nb_channels);
    for (int plane = 0; plane < planes; ++plane) {
      record.bytes.insert(record.bytes.end(), frame.extended_data[plane],
                          frame.extended_data[plane] + bytes);
    }
  } else {
    const auto format = static_cast<AVPixelFormat>(frame.format);
    const int size =
        av_image_get_buffer_size(format, frame.width, frame.height, 1);
    REQUIRE((size > 0));
    record.bytes.resize(static_cast<std::size_t>(size));
    REQUIRE((av_image_copy_to_buffer(record.bytes.data(), size, frame.data,
                                     frame.linesize, format, frame.width,
                                     frame.height, 1) == size));
  }
  return record;
}

void CheckRecord(const FrameRecord& actual, const FrameRecord& expected) {
  CHECK((actual.pts == expected.pts));
  CHECK((actual.format == expected.format));
  CHECK((actual.width == expected.width));
  CHECK((actual.height == expected.height));
  CHECK((actual.samples == expected.samples));
  CHECK((actual.sample_rate == expected.sample_rate));
  CHECK((actual.channels == expected.channels));
  REQUIRE((actual.bytes.size() == expected.bytes.size()));
  if (!actual.bytes.empty()) {
    CHECK((std::memcmp(actual.bytes.data(), expected.bytes.data(),
                       actual.bytes.size()) == 0));
  }
}

std::vector<std::vector<FrameRecord>> DecodeNativeCycles(const Track& track,
                                                         std::size_t cycles) {
  const auto* codec =
      avcodec_find_decoder(track.stream.codec_parameters.get()->codec_id);
  REQUIRE((codec != nullptr));
  std::unique_ptr<AVCodecContext, CodecDeleter> context(
      avcodec_alloc_context3(codec));
  REQUIRE((context != nullptr));
  REQUIRE((avcodec_parameters_to_context(
               context.get(), track.stream.codec_parameters.get()) >= 0));
  context->pkt_timebase = track.stream.time_base;
  if (track.stream.decoder_frame_rate.num > 0 &&
      track.stream.decoder_frame_rate.den > 0)
    context->framerate = track.stream.decoder_frame_rate;
  context->thread_count = 1;
  REQUIRE((avcodec_open2(context.get(), codec, nullptr) >= 0));
  std::vector<FrameRecord> records;
  const auto receive = [&] {
    for (;;) {
      ffmpeg::Frame frame;
      const int code = avcodec_receive_frame(context.get(), frame.get());
      if (code == AVERROR(EAGAIN) || code == AVERROR_EOF) return code;
      REQUIRE((code >= 0));
      frame->pts = frame->best_effort_timestamp;
      records.push_back(Record(*frame.get()));
    }
  };
  std::vector<std::vector<FrameRecord>> output;
  for (std::size_t cycle = 0; cycle < cycles; ++cycle) {
    // Native flush retains codec state such as AAC's PNS random sequence.
    // Looping input reuses its codec, so reopening is not an equivalent oracle.
    if (cycle != 0) avcodec_flush_buffers(context.get());
    for (const auto& packet : track.packets) {
      REQUIRE((avcodec_send_packet(context.get(), packet.get()) >= 0));
      REQUIRE((receive() == AVERROR(EAGAIN)));
    }
    REQUIRE((avcodec_send_packet(context.get(), nullptr) >= 0));
    REQUIRE((receive() == AVERROR_EOF));
    output.push_back(std::move(records));
    records.clear();
  }
  return output;
}

std::vector<FrameRecord> DecodeNative(const Track& track) {
  auto output = DecodeNativeCycles(track, 1);
  return std::move(output.front());
}

AvMediaSourceConfig SourceConfig(bool loop = false) {
  AvMediaSourceConfig config;
  config.proxy.loop = loop;
  config.proxy.input.packet_capacity = 2;
  config.video_decoder.thread_count = 1;
  config.audio_decoder.thread_count = 1;
  return config;
}

void CheckSource(AvMediaSource& input, const NativeSource& reference,
                 std::size_t cycles = 1, bool video_first = false) {
  const auto video = reference.video
                         ? DecodeNativeCycles(*reference.video, cycles)
                         : std::vector<std::vector<FrameRecord>>(cycles);
  const auto audio = reference.audio
                         ? DecodeNativeCycles(*reference.audio, cycles)
                         : std::vector<std::vector<FrameRecord>>(cycles);
  std::vector<std::array<std::size_t, 2>> counts(cycles);
  std::vector<std::array<bool, 2>> ended(cycles);
  std::vector<std::array<std::optional<std::uint64_t>, 2>> eof_generations(
      cycles);
  std::array<std::size_t, 2> eof_counts{};
  const auto consume = [&](bool video_track) {
    const auto result =
        video_track ? input.TryReadVideo() : input.TryReadAudio();
    if (result.status == AvDecoderReadStatus::kNull) return false;
    const std::size_t index = video_track ? 0 : 1;
    const auto cycle = eof_counts[index];
    REQUIRE((cycle < cycles));
    // Each track advances only after reading its own old-generation EOF,
    // even if the dispatcher/status has already moved to a newer input.
    CHECK((result.generation == cycle));
    const auto& expected = video_track ? video[cycle] : audio[cycle];
    const auto& track = video_track ? reference.video : reference.audio;
    REQUIRE(track.has_value());
    CHECK_FALSE(ended[cycle][index]);
    if (cycle > 0) CHECK(ended[cycle - 1][index]);
    CHECK((result.stream_index == track->stream.stream_index));
    CHECK((result.time_base.num == track->stream.time_base.num));
    CHECK((result.time_base.den == track->stream.time_base.den));
    if (result.status == AvDecoderReadStatus::kEof) {
      CHECK((counts[cycle][index] == expected.size()));
      CHECK_FALSE(result.frame.has_value());
      ended[cycle][index] = true;
      eof_generations[cycle][index] = result.generation;
      ++eof_counts[index];
    } else {
      REQUIRE((result.status == AvDecoderReadStatus::kFrame));
      REQUIRE(result.frame.has_value());
      CHECK(result.frame->source_generation() == result.generation);
      if (const auto* source = result.frame->GetSourcePacket())
        CHECK(source->source_generation() == result.generation);
      REQUIRE((counts[cycle][index] < expected.size()));
      CAPTURE(cycle, index, counts[cycle][index]);
      CheckRecord(Record(*result.frame->get()),
                  expected[counts[cycle][index]++]);
    }
    return true;
  };
  const bool finished = WaitFor(
      [&] {
        REQUIRE((input.status().state != AvMediaSourceState::kFailed));
        bool progress = false;
        if (reference.video && !ended.back()[0]) progress |= consume(true);
        if (reference.audio && !ended.back()[1] &&
            (!video_first || !reference.video || ended.back()[0]))
          progress |= consume(false);
        static_cast<void>(progress);
        return (!reference.video || ended.back()[0]) &&
               (!reference.audio || ended.back()[1]);
      },
      std::chrono::seconds(cycles * 3 + 2));
  REQUIRE(finished);
  if (reference.video && reference.audio) {
    for (std::size_t cycle = 0; cycle < cycles; ++cycle) {
      CHECK(eof_generations[cycle][0] == eof_generations[cycle][1]);
    }
  }
}

class TemporaryMedia final {
 public:
  TemporaryMedia() {
    static std::atomic<unsigned int> sequence{0};
    path_ =
        std::filesystem::temp_directory_path() /
        fmt::format("mw-media-source-{}-{}.wav",
                    std::chrono::steady_clock::now().time_since_epoch().count(),
                    sequence.fetch_add(1));
  }
  ~TemporaryMedia() {
    std::error_code error;
    std::filesystem::remove(path_, error);
  }
  std::string path() const { return path_.string(); }
  void RestoreVideo() {
    std::filesystem::copy_file(SamplePath("h264_video.mp4"), path_);
  }
  void CreateOrderedAv() {
    struct OutputDeleter {
      void operator()(AVFormatContext* context) const {
        if (context->pb) avio_closep(&context->pb);
        avformat_free_context(context);
      }
    };
    AVFormatContext* raw = nullptr;
    REQUIRE((avformat_alloc_output_context2(&raw, nullptr, "nut",
                                            path().c_str()) >= 0));
    std::unique_ptr<AVFormatContext, OutputDeleter> output(raw);
    REQUIRE((output != nullptr));
    auto* video = avformat_new_stream(output.get(), nullptr);
    auto* audio = avformat_new_stream(output.get(), nullptr);
    REQUIRE((video != nullptr));
    REQUIRE((audio != nullptr));
    video->time_base = {1, 25};
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
    video->codecpar->format = AV_PIX_FMT_GRAY8;
    video->codecpar->codec_tag = avcodec_pix_fmt_to_codec_tag(AV_PIX_FMT_GRAY8);
    video->codecpar->width = 8;
    video->codecpar->height = 8;
    audio->time_base = {1, 48000};
    audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    audio->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    audio->codecpar->sample_rate = 48000;
    audio->codecpar->format = AV_SAMPLE_FMT_S16;
    audio->codecpar->bits_per_coded_sample = 16;
    audio->codecpar->block_align = 2;
    av_channel_layout_default(&audio->codecpar->ch_layout, 1);
    REQUIRE((avio_open(&output->pb, path().c_str(), AVIO_FLAG_WRITE) >= 0));
    REQUIRE((avformat_write_header(output.get(), nullptr) >= 0));
    // Video precedes three separately decoded audio packets. With capacity one,
    // unread audio leaves one queued frame, one held frame and one queued
    // packet. Video can accept EOF first; audio must reject EOF and then the
    // next Reset.
    for (int index = 0; index < 4; ++index) {
      ffmpeg::Packet packet;
      const bool is_video = index == 0;
      REQUIRE((av_new_packet(packet.get(), is_video ? 64 : 16) >= 0));
      packet->stream_index = is_video ? video->index : audio->index;
      packet->pts = is_video ? 0 : (index - 1) * 8;
      packet->dts = packet->pts;
      packet->duration = is_video ? 1 : 8;
      packet->flags |= AV_PKT_FLAG_KEY;
      std::memset(packet->data, index + 1,
                  static_cast<std::size_t>(packet->size));
      REQUIRE((av_write_frame(output.get(), packet.get()) >= 0));
    }
    REQUIRE((av_write_trailer(output.get()) >= 0));
  }
  void CreateAudio() {
    struct OutputDeleter {
      void operator()(AVFormatContext* context) const {
        if (context->pb) avio_closep(&context->pb);
        avformat_free_context(context);
      }
    };
    AVFormatContext* raw = nullptr;
    const int allocated =
        avformat_alloc_output_context2(&raw, nullptr, "wav", path().c_str());
    std::unique_ptr<AVFormatContext, OutputDeleter> output(raw);
    REQUIRE((allocated >= 0));
    REQUIRE((output != nullptr));
    auto* stream = avformat_new_stream(output.get(), nullptr);
    REQUIRE((stream != nullptr));
    stream->time_base = {1, 44100};
    stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    stream->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    stream->codecpar->sample_rate = 44100;
    stream->codecpar->format = AV_SAMPLE_FMT_S16;
    stream->codecpar->bits_per_coded_sample = 16;
    stream->codecpar->block_align = 2;
    av_channel_layout_default(&stream->codecpar->ch_layout, 1);
    REQUIRE((avio_open(&output->pb, path().c_str(), AVIO_FLAG_WRITE) >= 0));
    REQUIRE((avformat_write_header(output.get(), nullptr) >= 0));
    ffmpeg::Packet packet;
    REQUIRE((av_new_packet(packet.get(), 4410 * 2) >= 0));
    packet->stream_index = stream->index;
    packet->pts = 0;
    packet->dts = 0;
    packet->duration = 4410;
    for (int index = 0; index < 4410; ++index) {
      const auto value = static_cast<std::uint16_t>(
          static_cast<std::int16_t>(index % 127 - 63));
      packet->data[index * 2] = static_cast<std::uint8_t>(value & 255);
      packet->data[index * 2 + 1] = static_cast<std::uint8_t>(value >> 8);
    }
    REQUIRE((av_interleaved_write_frame(output.get(), packet.get()) >= 0));
    REQUIRE((av_write_trailer(output.get()) >= 0));
  }

 private:
  std::filesystem::path path_;
};

TEST_CASE(
    "AvMediaSource selects a single video or audio track and leaves the other "
    "empty",
    "[av-media-source][single-track]") {
  bool audio_only = false;
  SECTION("video-only file") {}
  SECTION("PCM audio-only file") { audio_only = true; }
  TemporaryMedia temporary;
  if (audio_only) temporary.CreateAudio();
  const auto path =
      audio_only ? temporary.path() : SamplePath("h264_video.mp4");
  const auto reference = ReadNative(path);
  CHECK((reference.audio.has_value() == audio_only));
  CHECK((reference.video.has_value() == !audio_only));
  AvMediaSource input(SourceConfig());
  REQUIRE(input.Start(path));
  CheckSource(input, reference);
  CHECK(((audio_only ? input.TryReadVideo() : input.TryReadAudio()).status ==
         AvDecoderReadStatus::kNull));
  REQUIRE(WaitFor(
      [&] { return input.status().state == AvMediaSourceState::kEnded; }));
  REQUIRE((input.info() != nullptr));
  CHECK((input.info()->video_stream_index == (audio_only ? -1 : 0)));
  CHECK((input.info()->audio_stream_index == (audio_only ? 0 : -1)));
}

TEST_CASE(
    "AvMediaSource Draining does not become Ended before all consumer EOFs",
    "[av-media-source][draining][eof]") {
  auto config = SourceConfig();
  config.video_decoder.frame_capacity = 64;
  config.audio_decoder.frame_capacity = 128;
  AvMediaSource input(config);
  REQUIRE(input.Start(SamplePath()));
  REQUIRE(WaitFor(
      [&] { return input.status().state == AvMediaSourceState::kDraining; }));
  std::this_thread::sleep_for(20ms);
  CHECK((input.status().state == AvMediaSourceState::kDraining));
  bool video_eof = false;
  REQUIRE(WaitFor([&] {
    const auto result = input.TryReadVideo();
    if (result.status == AvDecoderReadStatus::kEof) video_eof = true;
    return video_eof;
  }));
  std::this_thread::sleep_for(20ms);
  CHECK((input.status().state == AvMediaSourceState::kDraining));
  bool audio_eof = false;
  REQUIRE(WaitFor([&] {
    const auto result = input.TryReadAudio();
    if (result.status == AvDecoderReadStatus::kEof) audio_eof = true;
    return audio_eof;
  }));
  REQUIRE(WaitFor(
      [&] { return input.status().state == AvMediaSourceState::kEnded; }));
}

TEST_CASE("AvMediaSource retries a missing source and recovers when it appears",
          "[av-media-source][retry][recovery]") {
  TemporaryMedia temporary;
  std::atomic<bool> recovered{false};
  bool saw_recovered_packet = false;
  bool recovered_packet_status_matches = false;
  AvMediaSource input(SourceConfig());
  input.SetOnStateChanged([&](const auto& status) {
    if (status.state == AvMediaSourceState::kRunning) recovered = true;
  });
  input.SetOnPacket([&](const ffmpeg::Packet& packet) {
    if (saw_recovered_packet) return;
    saw_recovered_packet = true;
    const auto status = input.status();
    recovered_packet_status_matches =
        status.generation == 0 && status.info &&
        packet->stream_index == status.info->video_stream_index;
  });
  REQUIRE(input.Start(temporary.path()));
  REQUIRE(WaitFor([&] {
    return input.status().state == AvMediaSourceState::kWaitingRetry;
  }));
  CHECK((input.status().retry_count == 1));
  CHECK((input.status().retry_delay == 1s));
  CHECK((input.status().generation == 0));
  REQUIRE((input.status().error != nullptr));
  temporary.RestoreVideo();
  // A short source may already be draining when the test thread wakes.
  REQUIRE(WaitFor([&] { return recovered.load(); }));
  CHECK((input.status().retry_count == 0));
  CHECK((input.status().generation == 0));
  CHECK((input.status().error == nullptr));
  CheckSource(input, ReadNative(temporary.path()));
  input.Stop();
  CHECK(saw_recovered_packet);
  CHECK(recovered_packet_status_matches);
}

TEST_CASE(
    "AvMediaSource receives connection state events without input packets",
    "[av-media-source][retry][notification]") {
  TemporaryMedia missing;
  AvMediaSource input(SourceConfig());
  std::mutex mutex;
  std::condition_variable changed;
  bool waiting_retry = false;
  std::thread::id observer_thread;
  std::atomic<int> packets{0};
  input.SetOnPacket([&](const ffmpeg::Packet&) { ++packets; });
  input.SetOnStateChanged([&](const auto& status) {
    if (status.state == AvMediaSourceState::kWaitingRetry) {
      std::lock_guard lock(mutex);
      waiting_retry = true;
      observer_thread = std::this_thread::get_id();
      changed.notify_all();
    }
  });
  REQUIRE(input.Start(missing.path()));
  bool notified;
  {
    std::unique_lock lock(mutex);
    notified = changed.wait_for(lock, 500ms, [&] { return waiting_retry; });
  }
  input.Stop();
  CHECK(notified);
  CHECK(packets.load() == 0);
  CHECK(observer_thread != std::this_thread::get_id());
}

TEST_CASE(
    "AvMediaSource Stop cancels retry backoff without callbacks afterwards",
    "[av-media-source][retry][stop]") {
  TemporaryMedia missing;
  std::atomic<std::size_t> callbacks{0};
  AvMediaSource input(SourceConfig());
  input.SetOnStateChanged([&](const auto&) { ++callbacks; });
  REQUIRE(input.Start(missing.path()));
  REQUIRE(WaitFor([&] {
    return input.status().state == AvMediaSourceState::kWaitingRetry;
  }));
  const auto started = std::chrono::steady_clock::now();
  input.Stop();
  CHECK((std::chrono::steady_clock::now() - started < 500ms));
  CHECK((input.status().state == AvMediaSourceState::kStopped));
  const auto count = callbacks.load();
  std::this_thread::sleep_for(20ms);
  CHECK((callbacks.load() == count));
  CHECK((input.TryReadVideo().status == AvDecoderReadStatus::kNull));
  CHECK((input.TryReadAudio().status == AvDecoderReadStatus::kNull));
  input.Stop();
}

TEST_CASE(
    "AvMediaSource retains original asynchronous failures and publishes no "
    "fake "
    "EOF",
    "[av-media-source][error]") {
  bool missing = false;
  SECTION("unknown configured decoder") {}
  SECTION("opening fails with retries disabled") { missing = true; }
  TemporaryMedia temporary;
  auto config = SourceConfig();
  config.proxy.max_retries = 0;
  if (!missing) config.video_decoder.decoder_name = "mw_missing_decoder";
  std::exception_ptr observed;
  std::size_t failed_callbacks = 0;
  AvMediaSource input(config);
  input.SetOnStateChanged([&](const auto& status) {
    if (status.state == AvMediaSourceState::kFailed) {
      observed = status.error;
      ++failed_callbacks;
    }
  });
  REQUIRE(input.Start(missing ? temporary.path() : SamplePath()));
  REQUIRE(WaitFor(
      [&] { return input.status().state == AvMediaSourceState::kFailed; }));
  input.Stop();
  CHECK((failed_callbacks == 1));
  CHECK((input.status().state == AvMediaSourceState::kFailed));
  CHECK((observed == input.status().error));
  REQUIRE((observed != nullptr));
  CHECK((input.TryReadVideo().status == AvDecoderReadStatus::kNull));
  CHECK((input.TryReadAudio().status == AvDecoderReadStatus::kNull));
  try {
    std::rethrow_exception(observed);
  } catch (const ffmpeg::FfmpegException& error) {
    CHECK((error.error_code() ==
           (missing ? AVERROR(ENOENT) : AVERROR_DECODER_NOT_FOUND)));
  }
}

TEST_CASE(
    "AvMediaSource serial observers can query, throw and request cancellation",
    "[av-media-source][notification]") {
  bool cancel = false;
  SECTION("observer exceptions do not stop data processing") {}
  SECTION("observer RequestStop is cooperative") { cancel = true; }
  std::mutex mutex;
  std::vector<AvMediaSourceState> events;
  std::thread::id worker;
  bool serial_thread = true;
  AvMediaSource input(SourceConfig());
  input.SetOnStateChanged([&](const auto& status) {
    static_cast<void>(input.status());
    static_cast<void>(input.info());
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (events.empty()) worker = std::this_thread::get_id();
      serial_thread &= worker == std::this_thread::get_id();
      events.push_back(status.state);
    }
    if (cancel && status.state == AvMediaSourceState::kRunning)
      input.RequestStop();
    throw std::runtime_error("observer failure");
  });
  REQUIRE(input.Start(SamplePath()));
  if (cancel) {
    REQUIRE(WaitFor(
        [&] { return input.status().state == AvMediaSourceState::kStopped; }));
  } else {
    CheckSource(input, ReadNative(SamplePath()));
    REQUIRE(WaitFor(
        [&] { return input.status().state == AvMediaSourceState::kEnded; }));
  }
  input.Stop();
  std::lock_guard<std::mutex> lock(mutex);
  CHECK(serial_thread);
  CHECK((worker != std::this_thread::get_id()));
  REQUIRE_FALSE(events.empty());
  CHECK((events.front() == AvMediaSourceState::kConnecting));
  CHECK((events.back() ==
         (cancel ? AvMediaSourceState::kStopped : AvMediaSourceState::kEnded)));
}

TEST_CASE(
    "AvMediaSource returned frames and info survive Stop and a fresh Start",
    "[av-media-source][ownership][restart]") {
  const auto path = SamplePath("h264_video.mp4");
  AvMediaSource input(SourceConfig());
  REQUIRE(input.Start(path));
  mw::streamer::AvDecoderReadResult retained;
  REQUIRE(WaitFor([&] {
    retained = input.TryReadVideo();
    return retained.status == AvDecoderReadStatus::kFrame;
  }));
  REQUIRE(retained.frame.has_value());
  const auto before = Record(*retained.frame->get());
  const auto info = input.info();
  REQUIRE((info != nullptr));
  input.Stop();
  input.Stop();
  CHECK((input.TryReadVideo().status == AvDecoderReadStatus::kNull));
  CHECK((Record(*retained.frame->get()) == before));
  CHECK((info->video_stream_index == 0));
  REQUIRE(input.Start(path));
  CHECK_FALSE(input.Start(path));
  CheckSource(input, ReadNative(path));
  REQUIRE(WaitFor(
      [&] { return input.status().state == AvMediaSourceState::kEnded; }));
  CHECK((Record(*retained.frame->get()) == before));
  CHECK((info->streams.front().codec_parameters.get()->codec_id ==
         AV_CODEC_ID_H264));
}

FrameRecord DownloadVideo(const ffmpeg::Frame& gpu) {
  ffmpeg::Frame downloaded;
  REQUIRE((av_hwframe_transfer_data(downloaded.get(), gpu.get(), 0) >= 0));
  REQUIRE((av_frame_copy_props(downloaded.get(), gpu.get()) >= 0));
  if (downloaded->format == AV_PIX_FMT_YUV420P)
    return Record(*downloaded.get());
  REQUIRE((downloaded->format == AV_PIX_FMT_NV12));
  ffmpeg::Frame planar;
  planar->format = AV_PIX_FMT_YUV420P;
  planar->width = downloaded->width;
  planar->height = downloaded->height;
  REQUIRE((av_frame_get_buffer(planar.get(), 0) >= 0));
  REQUIRE((av_frame_copy_props(planar.get(), downloaded.get()) >= 0));
  for (int row = 0; row < planar->height; ++row) {
    std::memcpy(planar->data[0] + row * planar->linesize[0],
                downloaded->data[0] + row * downloaded->linesize[0],
                static_cast<std::size_t>(planar->width));
  }
  for (int row = 0; row < planar->height / 2; ++row) {
    for (int column = 0; column < planar->width / 2; ++column) {
      const auto* sample =
          downloaded->data[1] + row * downloaded->linesize[1] + column * 2;
      planar->data[1][row * planar->linesize[1] + column] = sample[0];
      planar->data[2][row * planar->linesize[2] + column] = sample[1];
    }
  }
  return Record(*planar.get());
}

TEST_CASE("AvMediaSource rejects replay when disabled",
          "[av-media-source][video-replay]") {
  AvMediaSource input(SourceConfig());
  CHECK_THROWS_AS(input.ReplayVideoFrame(0, 0), std::logic_error);
}

TEST_CASE("AvMediaSource replays source video in frame order",
          "[av-media-source][video-replay]") {
  auto config = SourceConfig();
  auto type = ffmpeg::HwDeviceType::kCpu;
  std::size_t generations = 1;
  std::uint64_t first_target = 0;
  SECTION("CPU decodes and drains reordered video") {}
  SECTION("the first request can skip the entire prefetched frame queue") {
    first_target = 12;
  }
  SECTION("replay survives input loops") {
    config.proxy.loop = true;
    generations = 2;
  }
#if MW_ENABLE_CUDA
  SECTION("CUDA shares the primary decoder's device") {
    type = ffmpeg::HwDeviceType::kCuda;
  }
#endif

  std::optional<ffmpeg::HwDeviceContext> device;
  try {
    device.emplace(type);
  } catch (const ffmpeg::FfmpegException&) {
    if (type == ffmpeg::HwDeviceType::kCpu) throw;
    SKIP("CUDA device unavailable");
  }
  config.video_decoder.retain_source_packet = true;
  config.video_replay_cache_bytes = 1024 * 1024;
  const auto path = SamplePath("h264_cuda_dpb.mp4");
  const auto native = ReadNative(path);
  REQUIRE(native.video);
  const auto expected = DecodeNative(*native.video);
  REQUIRE(expected.size() > 2);
  AvMediaSource input(*device, config);
  REQUIRE(input.Start(path));
  for (std::size_t generation = 0; generation < generations; ++generation) {
    CAPTURE(generation);
    std::uint64_t index = 0;
    const bool reached_eof = WaitFor([&] {
      REQUIRE(input.status().state != AvMediaSourceState::kFailed);
      const auto original = input.TryReadVideo();
      if (original.status == AvDecoderReadStatus::kNull) return false;
      REQUIRE(original.generation == generation);
      if (original.status == AvDecoderReadStatus::kEof) return true;
      REQUIRE(original.frame);
      CHECK(original.frame->source_frame_index() == index);
      const auto requested = index++;
      if (requested < first_target || requested == 1) return false;

      const auto copy = input.ReplayVideoFrame(generation, index - 1);
      CHECK(copy.source_generation() == generation);
      CHECK(copy.source_frame_index() == index - 1);
      CHECK(copy->pts == original.frame->get()->pts);
      CHECK(copy->pkt_dts == original.frame->get()->pkt_dts);
      CHECK(copy->duration == original.frame->get()->duration);
      CHECK(av_cmp_q(copy->time_base, original.frame->get()->time_base) == 0);
      const auto* source_packet = original.frame->GetSourcePacket();
      const auto* replay_packet = copy.GetSourcePacket();
      REQUIRE(source_packet);
      REQUIRE(replay_packet);
      REQUIRE(source_packet->get()->buf);
      REQUIRE(replay_packet->get()->buf);
      CHECK(source_packet->get()->buf->buffer ==
            replay_packet->get()->buf->buffer);
      if (type == ffmpeg::HwDeviceType::kCuda) {
        REQUIRE(copy->format == AV_PIX_FMT_CUDA);
        REQUIRE(copy->hw_frames_ctx);
        const auto* frames = reinterpret_cast<const AVHWFramesContext*>(
            copy->hw_frames_ctx->data);
        REQUIRE(frames->device_ref);
        CHECK(frames->device_ref->data == device->get()->data);
        CheckRecord(DownloadVideo(copy), DownloadVideo(*original.frame));
      } else {
        CheckRecord(Record(*copy.get()), Record(*original.frame->get()));
      }
      if (index == 3)
        CHECK_THROWS_AS(input.ReplayVideoFrame(generation, 1),
                        std::out_of_range);
      return false;
    });
    REQUIRE(reached_eof);
    CHECK(index == expected.size());
    CHECK_THROWS_AS(input.ReplayVideoFrame(generation, index),
                    std::out_of_range);
    CHECK_THROWS_AS(input.ReplayVideoFrame(generation, index),
                    std::out_of_range);
    input.RetireVideoReplayThrough(generation);
    CHECK_THROWS_AS(input.ReplayVideoFrame(generation, 0), std::out_of_range);
  }
  input.Stop();
}

TEST_CASE("AvMediaSource drains available replay frames on stop request",
          "[av-media-source][video-replay]") {
  auto config = SourceConfig();
  config.video_decoder.frame_capacity = 1;
  config.video_decoder.packet_capacity = 1;
  config.video_replay_cache_bytes = 1024 * 1024;
  AvMediaSource input(config);
  REQUIRE(input.Start(SamplePath("h264_cuda_dpb.mp4")));
  std::optional<ffmpeg::Frame> original;
  REQUIRE(WaitFor([&] {
    original = input.TryReadVideo().frame;
    return original.has_value();
  }));
  SECTION("an already delivered frame can still be replayed") {
    input.RequestStop();
    const auto copy = input.ReplayVideoFrame(0, 0);
    CHECK(copy->pts == original->get()->pts);
  }
  SECTION("an unavailable target stops waiting for more packets") {
    auto read = std::async(std::launch::async,
                           [&] { return input.ReplayVideoFrame(0, 23); });
    const auto before_stop = read.wait_for(30ms);
    input.RequestStop();
    REQUIRE(read.wait_for(5s) == std::future_status::ready);
    CHECK(before_stop == std::future_status::timeout);
    CHECK_THROWS_AS(read.get(), std::out_of_range);
  }
  input.Stop();
}

TEST_CASE(
    "AvMediaSource preserves decoded pixels, samples and source timestamps",
    "[av-media-source][oracle]") {
  AvMediaSource input(SourceConfig());
  REQUIRE(input.Start(SamplePath()));
  CheckSource(input, ReadNative(SamplePath()));
  REQUIRE(WaitFor(
      [&] { return input.status().state == AvMediaSourceState::kEnded; }));
  input.Stop();
  CHECK((input.status().state == AvMediaSourceState::kEnded));
}

TEST_CASE("AvMediaSource loops retain frame contents and per-track EOF order",
          "[av-media-source][loop][eof]") {
  bool video_first = false;
  SECTION("both tracks are consumed together") {}
  SECTION("audio retains old frames while video completes two loops") {
    video_first = true;
  }
  const auto reference = ReadNative(SamplePath());
  auto config = SourceConfig(true);
  config.video_decoder.retain_source_packet = true;
  if (video_first) {
    REQUIRE(reference.audio.has_value());
    config.audio_decoder.frame_capacity =
        DecodeNative(*reference.audio).size() * 2 + 2;
  }
  std::vector<std::uint64_t> packet_generations;
  std::vector<std::shared_ptr<const mw::streamer::AvInputInfo>> descriptions;
  bool has_matching_stream_descriptions = true;
  AvMediaSource input(config);
  input.SetOnPacket([&](const ffmpeg::Packet& packet) {
    const auto status = input.status();
    packet_generations.push_back(status.generation);
    descriptions.push_back(status.info);
    if (!status.info || packet.source_generation() != status.generation) {
      has_matching_stream_descriptions = false;
      return;
    }
    const auto& info = *status.info;
    const auto stream = std::find_if(
        info.streams.begin(), info.streams.end(), [&](const auto& candidate) {
          return candidate.stream_index == packet->stream_index;
        });
    const auto& track = packet->stream_index == info.video_stream_index
                            ? reference.video
                            : reference.audio;
    if (stream == info.streams.end() || !track || !(*stream == track->stream)) {
      has_matching_stream_descriptions = false;
    }
  });
  REQUIRE(input.Start(SamplePath()));
  CheckSource(input, reference, 2, video_first);
  CHECK((input.status().generation >= 1));
  CHECK((input.status().state != AvMediaSourceState::kEnded));
  input.Stop();
  CHECK((input.status().state == AvMediaSourceState::kStopped));
  CHECK(has_matching_stream_descriptions);
  const auto packets_per_loop =
      (reference.video ? reference.video->packets.size() : 0) +
      (reference.audio ? reference.audio->packets.size() : 0);
  REQUIRE(packets_per_loop > 0);
  REQUIRE(packet_generations.size() >= 2 * packets_per_loop);
  for (std::size_t index = 0; index < packet_generations.size(); ++index) {
    CHECK(packet_generations[index] == index / packets_per_loop);
    if (index > 0) {
      CHECK((descriptions[index] == descriptions[index - 1]) ==
            (index % packets_per_loop != 0));
    }
  }
}

TEST_CASE("AvMediaSource bounded packet queues preserve compressed loop output",
          "[av-media-source][backpressure][loop][oracle]") {
  auto config = SourceConfig(true);
  config.video_decoder.packet_capacity = 1;
  config.audio_decoder.packet_capacity = 1;
  config.video_decoder.frame_capacity = 1;
  config.audio_decoder.frame_capacity = 1;
  AvMediaSource input(config);
  REQUIRE(input.Start(SamplePath()));
  REQUIRE(WaitFor(
      [&] { return input.status().state == AvMediaSourceState::kRunning; }));
  std::this_thread::sleep_for(50ms);
  CheckSource(input, ReadNative(SamplePath()), 3);
  CHECK((input.status().state != AvMediaSourceState::kEnded));
  input.Stop();
}

TEST_CASE("AvMediaSource blocks EOF and Reset without duplicating input",
          "[av-media-source][backpressure][eof][reset][oracle]") {
  bool loop = false;
  SECTION("final EOF waits for both consumers") {}
  SECTION("loop reset follows both accepted EOFs") { loop = true; }
  TemporaryMedia temporary;
  temporary.CreateOrderedAv();
  const auto native = ReadNative(temporary.path());
  REQUIRE(native.video.has_value());
  REQUIRE(native.audio.has_value());
  const std::size_t cycles = loop ? 3 : 1;
  const std::array<std::vector<std::vector<FrameRecord>>, 2> expected{
      DecodeNativeCycles(*native.video, cycles),
      DecodeNativeCycles(*native.audio, cycles)};
  REQUIRE((expected[0][0].size() == 1));
  REQUIRE((expected[1][0].size() == 3));
  auto config = SourceConfig(loop);
  config.video_decoder.packet_capacity = 1;
  config.audio_decoder.packet_capacity = 1;
  config.video_decoder.frame_capacity = 1;
  config.audio_decoder.frame_capacity = 1;
  AvMediaSource input(config);
  REQUIRE(input.Start(temporary.path()));
  std::array<std::size_t, 2> eof_counts{};
  std::array<std::size_t, 2> frame_counts{};
  const auto consume = [&](std::size_t track) {
    REQUIRE((input.status().state != AvMediaSourceState::kFailed));
    const auto result =
        track == 0 ? input.TryReadVideo() : input.TryReadAudio();
    if (result.status == AvDecoderReadStatus::kNull) return false;
    REQUIRE((eof_counts[track] < cycles));
    CHECK((result.generation == eof_counts[track]));
    const auto& frames = expected[track][eof_counts[track]];
    if (result.status == AvDecoderReadStatus::kEof) {
      CHECK((frame_counts[track] == frames.size()));
      CHECK_FALSE(result.frame.has_value());
      ++eof_counts[track];
      frame_counts[track] = 0;
    } else {
      REQUIRE((result.status == AvDecoderReadStatus::kFrame));
      REQUIRE(result.frame.has_value());
      REQUIRE((frame_counts[track] < frames.size()));
      CheckRecord(Record(*result.frame->get()), frames[frame_counts[track]++]);
    }
    return true;
  };
  REQUIRE(WaitFor([&] {
    consume(0);
    return eof_counts[0] == 1;
  }));
  const auto check_stalled_video = [&] {
    const auto until = std::chrono::steady_clock::now() + 30ms;
    do {
      CHECK_FALSE(consume(0));
      CHECK((input.status().state != AvMediaSourceState::kEnded));
      std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < until);
  };
  // The video's accepted EOF must not be repeated while audio's Push blocks.
  check_stalled_video();
  REQUIRE(WaitFor([&] { return consume(1); }));
  REQUIRE((frame_counts[1] == 1));
  // Freeing one audio frame lets its EOF enter the queue, but Reset is still
  // blocked behind it. A partial Reset must not release next-cycle video.
  check_stalled_video();
  REQUIRE(WaitFor([&] {
    for (std::size_t track = 0; track < 2; ++track) {
      if (eof_counts[track] < cycles) consume(track);
    }
    return eof_counts[0] == cycles && eof_counts[1] == cycles;
  }));
  if (loop) {
    CHECK((input.status().state != AvMediaSourceState::kEnded));
  } else {
    REQUIRE(WaitFor(
        [&] { return input.status().state == AvMediaSourceState::kEnded; }));
  }
  input.Stop();
}

TEST_CASE("AvMediaSource validates arguments without introducing output modes",
          "[av-media-source][validation]") {
  AvMediaSource input;
  static_assert(noexcept(input.Start("")));
  CHECK_FALSE(input.Start(""));
  CHECK_FALSE(input.Start("  \t\n"));
  CHECK_FALSE(input.Start(std::string_view("a\0b", 3)));
  CHECK((input.status().state == AvMediaSourceState::kStopped));
  CHECK((input.status().error == nullptr));
  CHECK((input.TryReadVideo().status == AvDecoderReadStatus::kNull));
  CHECK((input.TryReadAudio().status == AvDecoderReadStatus::kNull));
  AvMediaSourceConfig config;
  SECTION("zero packet capacity") { config.proxy.input.packet_capacity = 0; }
  SECTION("zero video packet capacity") {
    config.video_decoder.packet_capacity = 0;
  }
  SECTION("zero audio packet capacity") {
    config.audio_decoder.packet_capacity = 0;
  }
  SECTION("zero video frame capacity") {
    config.video_decoder.frame_capacity = 0;
  }
  SECTION("negative audio codec threads") {
    config.audio_decoder.thread_count = -1;
  }
  CHECK_THROWS_AS(AvMediaSource(config), std::invalid_argument);
}

TEST_CASE("AvMediaSource stops under unread-track backpressure and restarts",
          "[av-media-source][backpressure][restart]") {
  auto config = SourceConfig(true);
  config.video_decoder.packet_capacity = 1;
  config.audio_decoder.packet_capacity = 1;
  config.video_decoder.frame_capacity = 1;
  config.audio_decoder.frame_capacity = 1;
  AvMediaSource input(config);
  REQUIRE(input.Start(SamplePath()));
  REQUIRE(WaitFor(
      [&] { return input.status().state == AvMediaSourceState::kRunning; }));
  // Leave both capacity-one output queues unread so decoder workers encounter
  // backpressure. Stop must cancel their queue waits and packet dispatch.
  std::this_thread::sleep_for(50ms);
  const auto before = std::chrono::steady_clock::now();
  input.Stop();
  CHECK((std::chrono::steady_clock::now() - before < 500ms));
  CHECK((input.status().state == AvMediaSourceState::kStopped));
  REQUIRE(input.Start(SamplePath()));
  CheckSource(input, ReadNative(SamplePath()), 2);
  input.Stop();
}

TEST_CASE("AvMediaSource supports independent concurrent readers during Stop",
          "[av-media-source][concurrency][stop]") {
  const auto native = ReadNative(SamplePath());
  REQUIRE(native.video.has_value());
  REQUIRE(native.audio.has_value());
  const std::array<std::vector<FrameRecord>, 2> expected{
      DecodeNative(*native.video), DecodeNative(*native.audio)};
  AvMediaSource input(SourceConfig(true));
  REQUIRE(input.Start(SamplePath()));
  std::atomic<bool> stop_readers{false};
  std::array<std::atomic<std::size_t>, 2> frames_read{};
  std::array<std::vector<mw::streamer::AvDecoderReadResult>, 2> results;
  std::array<std::exception_ptr, 2> errors;
  const auto read_track = [&](std::size_t index) {
    try {
      while (!stop_readers.load()) {
        auto result = index == 0 ? input.TryReadVideo() : input.TryReadAudio();
        if (result.status == AvDecoderReadStatus::kNull) {
          std::this_thread::sleep_for(100us);
          continue;
        }
        const bool frame = result.status == AvDecoderReadStatus::kFrame;
        results[index].push_back(std::move(result));
        if (frame) ++frames_read[index];
      }
    } catch (...) {
      errors[index] = std::current_exception();
    }
  };
  std::thread video_reader(read_track, 0);
  std::thread audio_reader(read_track, 1);
  const bool received = WaitFor([&] {
    return frames_read[0].load() >= expected[0].size() + 1 &&
           frames_read[1].load() >= expected[1].size() + 1;
  });
  // Readers remain active throughout Stop and are joined before assertions.
  const auto before = std::chrono::steady_clock::now();
  input.Stop();
  const auto elapsed = std::chrono::steady_clock::now() - before;
  stop_readers = true;
  video_reader.join();
  audio_reader.join();
  REQUIRE(received);
  CHECK((elapsed < 500ms));
  CHECK((input.status().state == AvMediaSourceState::kStopped));
  for (std::size_t index = 0; index < results.size(); ++index) {
    CAPTURE(index);
    REQUIRE((errors[index] == nullptr));
    std::size_t count = 0;
    std::size_t eof_count = 0;
    const auto& track = index == 0 ? *native.video : *native.audio;
    for (const auto& result : results[index]) {
      CHECK((result.stream_index == track.stream.stream_index));
      CHECK((result.time_base.num == track.stream.time_base.num));
      CHECK((result.time_base.den == track.stream.time_base.den));
      if (result.status == AvDecoderReadStatus::kEof) {
        CHECK((count == expected[index].size()));
        ++eof_count;
        count = 0;
      } else {
        REQUIRE((result.status == AvDecoderReadStatus::kFrame));
        REQUIRE(result.frame.has_value());
        REQUIRE((count < expected[index].size()));
        CHECK((result.frame->get()->pts == expected[index][count++].pts));
      }
    }
    CHECK((eof_count >= 1));
  }
}

TEST_CASE(
    "AvMediaSource observes native packets once under decoder backpressure",
    "[av-media-source][packet]") {
  const auto native = ReadNative(SamplePath());
  auto config = SourceConfig();
  config.video_decoder.packet_capacity = 1;
  config.audio_decoder.packet_capacity = 1;
  config.video_decoder.frame_capacity = 1;
  config.audio_decoder.frame_capacity = 1;
  AvMediaSource input(config);
  std::vector<ffmpeg::Packet> packets;
  std::atomic<std::size_t> observed{0};
  input.SetOnPacket([&](const ffmpeg::Packet& packet) {
    static_cast<void>(input.status());
    static_cast<void>(input.info());
    packets.push_back(packet.Ref());
    ++observed;
  });
  REQUIRE(input.Start(SamplePath()));
  REQUIRE(WaitFor([&] { return observed.load() >= 3; }));
  REQUIRE_THROWS_AS(input.SetOnPacket({}), std::logic_error);
  // With no frame consumer, both bounded decoder queues eventually stall.
  std::this_thread::sleep_for(30ms);
  CHECK((observed.load() < native.packets.size()));
  CheckSource(input, native);
  input.Stop();
  REQUIRE((packets.size() == native.packets.size()));
  for (std::size_t index = 0; index < packets.size(); ++index) {
    CAPTURE(index);
    const auto& packet = packets[index];
    const auto& expected = native.packets[index];
    CHECK((packet->stream_index == expected->stream_index));
    CHECK((packet->pts == expected->pts));
    CHECK((packet->dts == expected->dts));
    CHECK((packet->duration == expected->duration));
    CHECK((packet->flags == expected->flags));
    CHECK((packet->time_base.num == expected->time_base.num));
    CHECK((packet->time_base.den == expected->time_base.den));
    REQUIRE((packet->size == expected->size));
    REQUIRE((packet->size >= 0));
    CHECK((std::memcmp(packet->data, expected->data,
                       static_cast<std::size_t>(packet->size)) == 0));
  }
  const auto previous_count = observed.load();
  std::atomic<std::size_t> replacement_count{0};
  input.SetOnPacket([&](const ffmpeg::Packet&) { ++replacement_count; });
  REQUIRE(input.Start(SamplePath()));
  CheckSource(input, native);
  input.Stop();
  CHECK((observed.load() == previous_count));
  CHECK((replacement_count.load() == native.packets.size()));
}

TEST_CASE("AvMediaSource packet observer exceptions fail the source",
          "[av-media-source][packet]") {
  AvMediaSource input(SourceConfig());
  std::atomic<int> calls{0};
  auto signal = std::make_shared<WaitSignal>();
  input.SetReadSignal(signal);
  input.SetOnPacket([&](const ffmpeg::Packet&) {
    ++calls;
    throw std::logic_error("packet observer failed");
  });
  REQUIRE(input.Start(SamplePath()));
  const bool failed_wakeup = WaitForSignal(*signal, [&] {
    return input.status().state == AvMediaSourceState::kFailed;
  });
  const auto failure = input.status().error;
  input.Stop();
  CHECK(failed_wakeup);
  REQUIRE(failure);
  CHECK_THROWS_AS(std::rethrow_exception(failure), std::logic_error);
  CHECK((calls.load() == 1));
  CHECK((input.status().state == AvMediaSourceState::kFailed));
}

TEST_CASE("AvMediaSource packet observers may request stop without joining",
          "[av-media-source][packet]") {
  AvMediaSource input(SourceConfig());
  std::atomic<int> calls{0};
  input.SetOnPacket([&](const ffmpeg::Packet&) {
    ++calls;
    input.RequestStop();
  });
  REQUIRE(input.Start(SamplePath()));
  REQUIRE(WaitFor([&] { return calls.load() != 0; }));
  input.Stop();
  CHECK((calls.load() == 1));
  CHECK((input.status().state == AvMediaSourceState::kStopped));
}

TEST_CASE(
    "AvMediaSource weak read signals support replacement and ready binding",
    "[av-media-source][notification]") {
  auto original = std::make_shared<WaitSignal>();
  AvMediaSource input(SourceConfig());
  input.SetReadSignal(original);
  REQUIRE(input.Start(SamplePath()));
  const bool started = WaitForSignal(*original, [&] {
    const auto state = input.status().state;
    return state == AvMediaSourceState::kRunning ||
           state == AvMediaSourceState::kDraining;
  });
  auto replacement = std::make_shared<WaitSignal>();
  const auto revision = replacement->GetRevision();
  input.SetReadSignal(replacement);
  const bool bound =
      replacement->WaitUntil(revision, std::chrono::steady_clock::now() + 1s);
  original.reset();
  CheckSource(input, ReadNative(SamplePath()));
  const bool ended = WaitForSignal(*replacement, [&] {
    return input.status().state == AvMediaSourceState::kEnded;
  });
  input.Stop();
  CHECK(started);
  CHECK(bound);
  CHECK(ended);
  CHECK(input.status().error == nullptr);
  input.SetReadSignal({});
  replacement.reset();
  REQUIRE(input.Start(SamplePath()));
  CheckSource(input, ReadNative(SamplePath()));
  input.Stop();
  CHECK(input.status().error == nullptr);
}

TEST_CASE("AvMediaSource signaled consumers can read frames and request stop",
          "[av-media-source][notification]") {
  auto signal = std::make_shared<WaitSignal>();
  AvMediaSource input(SourceConfig());
  input.SetReadSignal(signal);
  REQUIRE(input.Start(SamplePath()));
  const bool received = WaitForSignal(*signal, [&] {
    const auto video = input.TryReadVideo();
    const auto audio = input.TryReadAudio();
    return video.status == AvDecoderReadStatus::kFrame ||
           audio.status == AvDecoderReadStatus::kFrame;
  });
  input.RequestStop();
  input.Stop();
  CHECK(received);
  CHECK(input.status().state == AvMediaSourceState::kStopped);
  CHECK(input.status().error == nullptr);
}

#if MW_ENABLE_CUDA
TEST_CASE("AvMediaSource CUDA frames share and retain the supplied device",
          "[.][av-media-source][cuda]") {
  std::optional<ffmpeg::Frame> retained;
  std::optional<FrameRecord> retained_record;
  {
    ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kCuda);
    const auto native = ReadNative(SamplePath());
    REQUIRE(native.video.has_value());
    const auto expected = DecodeNative(*native.video);
    auto config = SourceConfig();
    AvMediaSource input(device, config);
    REQUIRE(input.Start(SamplePath()));
    std::size_t count = 0;
    bool video_eof = false;
    bool audio_eof = false;
    const bool ready = WaitFor([&] {
      REQUIRE((input.status().state != AvMediaSourceState::kFailed));
      if (!audio_eof) {
        const auto audio = input.TryReadAudio();
        audio_eof = audio.status == AvDecoderReadStatus::kEof;
        if (audio.frame) CHECK((audio.frame->get()->hw_frames_ctx == nullptr));
      }
      if (!video_eof) {
        auto video = input.TryReadVideo();
        video_eof = video.status == AvDecoderReadStatus::kEof;
        if (video.frame) {
          REQUIRE((video.frame->get()->format == AV_PIX_FMT_CUDA));
          REQUIRE((video.frame->get()->hw_frames_ctx != nullptr));
          const auto* frames = reinterpret_cast<const AVHWFramesContext*>(
              video.frame->get()->hw_frames_ctx->data);
          REQUIRE((frames->device_ref != nullptr));
          CHECK((frames->device_ref->data == device.get()->data));
          REQUIRE((count < expected.size()));
          const auto actual = DownloadVideo(*video.frame);
          CheckRecord(actual, expected[count++]);
          if (!retained) {
            retained = video.frame->Ref();
            retained_record = actual;
          }
        }
      }
      return video_eof && audio_eof;
    });
    REQUIRE(ready);
    CHECK((count == expected.size()));
    input.Stop();
  }
  REQUIRE(retained.has_value());
  REQUIRE(retained_record.has_value());
  CHECK((DownloadVideo(*retained) == *retained_record));
}
#endif

}  // namespace
