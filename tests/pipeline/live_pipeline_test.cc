#include "mw/streamer/pipeline/live_pipeline.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
}

#include "../platform/loopback_port.h"
#include "mw/streamer/ffmpeg/av_dictionary.h"
#include "mw/streamer/init/init.h"

namespace {

using namespace std::chrono_literals;
using mw::streamer::AvMediaSourceState;
using mw::streamer::LivePipeline;
using mw::streamer::LivePipelineConfig;
using mw::streamer::LivePipelineState;
namespace ffmpeg = mw::streamer::ffmpeg;
namespace fs = std::filesystem;
using Runtime = std::unique_ptr<mw::streamer::MwStreamerContext,
                                decltype(&mw::streamer::Shutdown)>;

Runtime InitRuntime() {
  mw::streamer::InitConfig config;
  config.event_poller_threads = 2;
  config.work_threads = 1;
  config.enable_cpu_affinity = false;
  config.log.console.enabled = false;
  return Runtime(mw::streamer::Init(config), &mw::streamer::Shutdown);
}

std::string SamplePath() {
  return (fs::u8path(MW_STREAMER_TEST_DATA_DIR) / "h264_aac.mp4")
      .generic_u8string();
}

LivePipelineConfig Config() {
  LivePipelineConfig config;
  config.input.proxy.max_retries = 0;
  config.input.proxy.input.packet_capacity = 2;
  config.input.video_decoder.thread_count = 1;
  config.input.audio_decoder.thread_count = 1;
  config.input.video_decoder.frame_capacity = 2;
  config.input.audio_decoder.frame_capacity = 2;
  auto& encoder = config.encoder;
  encoder.width = 64;
  encoder.height = 64;
  encoder.video_pixel_format = AV_PIX_FMT_YUV420P;
  encoder.fps = {25, 1};
  // The output callback exposes packets, not the encoder's global extradata.
  // Keep SPS/PPS in this fixture's bitstream for standalone memory decoding.
  encoder.video_options = {{"preset", "ultrafast"},
                           {"tune", "zerolatency"},
                           {"x264-params", "repeat-headers=1"}};
  encoder.audio_sample_format = AV_SAMPLE_FMT_FLTP;
  encoder.audio_sample_rate = 48000;
  config.syncer.timeout = 20ms;
  config.syncer.freeze = 20ms;
  config.syncer.forward_start_shift = true;
  return config;
}

class OutputDirectory final {
 public:
  OutputDirectory()
      : path_(fs::temp_directory_path() /
              ("mw-pipeline-" + std::to_string(std::chrono::steady_clock::now()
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
  bool empty() const { return fs::is_empty(path_); }

 private:
  fs::path path_;
};

struct FormatCloser {
  void operator()(AVFormatContext* context) const {
    avformat_close_input(&context);
  }
};

std::unique_ptr<AVFormatContext, FormatCloser> OpenMedia(
    const std::string& path, AVDictionary** options = nullptr) {
  AVFormatContext* context = nullptr;
  REQUIRE(avformat_open_input(&context, path.c_str(), nullptr, options) >= 0);
  std::unique_ptr<AVFormatContext, FormatCloser> input(context);
  REQUIRE(avformat_find_stream_info(input.get(), nullptr) >= 0);
  return input;
}

struct Observations final {
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<ffmpeg::Packet> input;
  std::vector<ffmpeg::Packet> output;
  std::vector<std::exception_ptr> errors;

  void Input(const ffmpeg::Packet& packet) {
    std::lock_guard<std::mutex> lock(mutex);
    input.push_back(packet.Ref());
    changed.notify_all();
  }
  void Output(const ffmpeg::Packet& packet) {
    std::lock_guard<std::mutex> lock(mutex);
    output.push_back(packet.Ref());
    changed.notify_all();
  }
  void Error(std::exception_ptr error) {
    std::lock_guard<std::mutex> lock(mutex);
    errors.push_back(error);
    changed.notify_all();
  }
  std::size_t ErrorCount() {
    std::lock_guard<std::mutex> lock(mutex);
    return errors.size();
  }
  template <typename Predicate>
  bool Wait(Predicate predicate, std::chrono::milliseconds timeout = 8s) {
    std::unique_lock<std::mutex> lock(mutex);
    return changed.wait_for(lock, timeout, predicate);
  }
};

void Observe(LivePipeline& pipeline, Observations& observations) {
  pipeline.SetOnInputPacket(
      [&](const ffmpeg::Packet& packet) { observations.Input(packet); });
  pipeline.SetOnOutputPacket(
      [&](const ffmpeg::Packet& packet) { observations.Output(packet); });
  pipeline.SetOnError(
      [&](std::exception_ptr error) { observations.Error(error); });
}

struct CodecCloser {
  void operator()(AVCodecContext* context) const {
    avcodec_free_context(&context);
  }
};

std::vector<ffmpeg::Frame> DecodePackets(
    const std::vector<ffmpeg::Packet>& packets, bool video,
    std::size_t begin = 0, const AVCodecParameters* parameters = nullptr) {
  const int stream_index = video ? 0 : 1;
  const auto* codec = avcodec_find_decoder(parameters ? parameters->codec_id
                                           : video    ? AV_CODEC_ID_H264
                                                      : AV_CODEC_ID_AAC);
  REQUIRE(codec != nullptr);
  std::unique_ptr<AVCodecContext, CodecCloser> decoder(
      avcodec_alloc_context3(codec));
  REQUIRE(decoder != nullptr);
  decoder->thread_count = 1;
  if (parameters) {
    REQUIRE(avcodec_parameters_to_context(decoder.get(), parameters) >= 0);
  } else if (!video) {
    // Config() fixes AAC-LC at 48 kHz stereo. Raw AAC packets need the matching
    // AudioSpecificConfig; H264 carries SPS/PPS in its Annex B packets.
    decoder->sample_rate = 48000;
    av_channel_layout_default(&decoder->ch_layout, 2);
    decoder->extradata = static_cast<std::uint8_t*>(
        av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE));
    REQUIRE(decoder->extradata != nullptr);
    decoder->extradata_size = 2;
    decoder->extradata[0] = 0x11;
    decoder->extradata[1] = 0x90;
  }
  REQUIRE(avcodec_open2(decoder.get(), codec, nullptr) >= 0);
  std::vector<ffmpeg::Frame> frames;
  const auto receive = [&] {
    while (true) {
      ffmpeg::Frame frame;
      const int result = avcodec_receive_frame(decoder.get(), frame.get());
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      REQUIRE(result >= 0);
      frames.push_back(std::move(frame));
    }
  };
  for (std::size_t index = begin; index < packets.size(); ++index) {
    const auto& packet = packets[index];
    if (packet->stream_index != stream_index) continue;
    decoder->pkt_timebase = packet->time_base;
    REQUIRE(avcodec_send_packet(decoder.get(), packet.get()) >= 0);
    receive();
  }
  REQUIRE(avcodec_send_packet(decoder.get(), nullptr) >= 0);
  receive();
  return frames;
}

void CheckEncoded(const std::vector<ffmpeg::Packet>& packets, bool video,
                  bool audio, std::size_t begin = 0) {
  REQUIRE(begin < packets.size());
  std::size_t video_packets = 0;
  std::size_t audio_packets = 0;
  for (std::size_t index = begin; index < packets.size(); ++index) {
    const auto& packet = packets[index];
    CHECK(packet->size > 0);
    CHECK(packet->time_base.num > 0);
    CHECK(packet->time_base.den > 0);
    CHECK(packet->pts != AV_NOPTS_VALUE);
    CHECK(packet->stream_index >= 0);
    CHECK(packet->stream_index <= 1);
    if (packet->stream_index == 0) ++video_packets;
    if (packet->stream_index == 1) ++audio_packets;
  }
  CHECK((video_packets > 0) == video);
  CHECK((audio_packets > 0) == audio);
  if (video) {
    const auto frames = DecodePackets(packets, true, begin);
    REQUIRE_FALSE(frames.empty());
    for (const auto& frame : frames) {
      CHECK(frame->format == AV_PIX_FMT_YUV420P);
      CHECK(frame->width == 64);
      CHECK(frame->height == 64);
    }
  }
  if (audio) {
    const auto frames = DecodePackets(packets, false, begin);
    REQUIRE_FALSE(frames.empty());
    for (const auto& frame : frames) {
      CHECK(frame->sample_rate == 48000);
      CHECK(frame->ch_layout.nb_channels == 2);
      CHECK(frame->nb_samples > 0);
    }
  }
}

void CheckRecording(const std::string& path, bool video, bool audio,
                    bool decode = true) {
  REQUIRE(fs::exists(fs::u8path(path)));
  const auto input = OpenMedia(path);
  CHECK((av_find_best_stream(input.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr,
                             0) >= 0) == video);
  CHECK((av_find_best_stream(input.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr,
                             0) >= 0) == audio);
  if (!decode) return;
  std::vector<std::unique_ptr<AVCodecContext, CodecCloser>> decoders;
  std::vector<std::size_t> frames(input->nb_streams, 0);
  for (unsigned int index = 0; index < input->nb_streams; ++index) {
    const auto* parameters = input->streams[index]->codecpar;
    const auto* codec = avcodec_find_decoder(parameters->codec_id);
    REQUIRE(codec != nullptr);
    auto& decoder = decoders.emplace_back(avcodec_alloc_context3(codec));
    REQUIRE(decoder != nullptr);
    REQUIRE(avcodec_parameters_to_context(decoder.get(), parameters) >= 0);
    decoder->thread_count = 1;
    REQUIRE(avcodec_open2(decoder.get(), codec, nullptr) >= 0);
  }
  const auto receive = [&](std::size_t index) {
    for (;;) {
      ffmpeg::Frame frame;
      const int result =
          avcodec_receive_frame(decoders[index].get(), frame.get());
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      REQUIRE(result >= 0);
      ++frames[index];
    }
  };
  for (;;) {
    ffmpeg::Packet packet;
    const int result = av_read_frame(input.get(), packet.get());
    if (result == AVERROR_EOF) break;
    REQUIRE(result >= 0);
    const auto index = static_cast<std::size_t>(packet->stream_index);
    REQUIRE(index < decoders.size());
    REQUIRE(avcodec_send_packet(decoders[index].get(), packet.get()) >= 0);
    receive(index);
  }
  for (std::size_t index = 0; index < decoders.size(); ++index) {
    REQUIRE(avcodec_send_packet(decoders[index].get(), nullptr) >= 0);
    receive(index);
    CHECK(frames[index] > 0);
  }
}

TEST_CASE("LivePipeline catches up after video overload without shifting AV",
          "[pipeline][integration][recovery]") {
  using Clock = std::chrono::steady_clock;
  const auto runtime = InitRuntime();
  const auto buffered_frames = GENERATE(0, 96);
  CAPTURE(buffered_frames);
  OutputDirectory directory;
  auto config = Config();
  config.encoder.fps = {50, 1};
  config.syncer = {};
  Observations observations;
  std::vector<std::int64_t> video_source_pts;
  std::vector<std::int64_t> audio_source_pts;
  std::vector<std::int64_t> video_lateness;
  std::deque<ffmpeg::Frame> video_buffer;
  std::deque<ffmpeg::Frame> audio_buffer;
  std::atomic<bool> video_ready{false};
  std::int64_t latest_video_pts = -1;
  std::int64_t latest_audio_pts = -1;
  LivePipeline pipeline(config);
  Observe(pipeline, observations);
  pipeline.media_filter().SetOnVideo(
      [&](const ffmpeg::Frame& frame) -> std::optional<ffmpeg::Frame> {
        video_source_pts.push_back(
            av_rescale_q(frame->pts, frame->time_base, AVRational{1, 1000000}));
        video_buffer.push_back(frame.Ref());
        const auto produced =
            static_cast<int>(video_source_pts.size()) - buffered_frames;
        // Establish output cadence before injecting over 250 ms of lateness.
        // Recovery must retain the business FIFO's original delay.
        std::this_thread::sleep_for(produced > 3 && produced <= 13 ? 60ms
                                                                   : 2ms);
        if (produced <= 0) return std::nullopt;
        if (produced == 1) video_ready.store(true);
        auto output = std::move(video_buffer.front());
        video_buffer.pop_front();
        return output;
      });
  pipeline.media_filter().SetOnAudio(
      [&](const ffmpeg::Frame& frame) -> std::optional<ffmpeg::Frame> {
        audio_source_pts.push_back(
            av_rescale_q(frame->pts, frame->time_base, AVRational{1, 1000000}));
        audio_buffer.push_back(frame.Ref());
        if (!video_ready.load()) return std::nullopt;
        auto output = std::move(audio_buffer.front());
        audio_buffer.pop_front();
        return output;
      });
  const auto started = Clock::now();
  pipeline.SetOnOutputPacket([&](const ffmpeg::Packet& packet) {
    const auto pts =
        av_rescale_q(packet->pts, packet->time_base, AVRational{1, 1000000});
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                             Clock::now() - started)
                             .count();
    {
      std::lock_guard lock(observations.mutex);
      if (packet->stream_index == 0) {
        latest_video_pts = pts;
        video_lateness.push_back(elapsed - pts);
      } else {
        latest_audio_pts = pts;
      }
      observations.output.push_back(packet.Ref());
    }
    observations.changed.notify_all();
  });
  const auto input =
      (fs::u8path(MW_STREAMER_TEST_DATA_DIR) / "h264_aac_30fps.mp4")
          .generic_u8string();
  const auto recording = pipeline.AddPushUrl(directory.File("recovery.mp4"));
  REQUIRE(pipeline.Start(input));
  const bool delivered = observations.Wait([&] {
    return (latest_video_pts >= 1600000 && latest_audio_pts >= 1600000) ||
           !observations.errors.empty();
  });
  pipeline.Stop();
  REQUIRE(delivered);
  REQUIRE(observations.errors.empty());
  CHECK_FALSE(pipeline.error());
  REQUIRE(video_lateness.size() >= 80);
  const auto maximum_lateness =
      *std::max_element(video_lateness.begin(), video_lateness.end());
  INFO("Initial/max/final video lateness (us): "
       << video_lateness.front() << "/" << maximum_lateness << "/"
       << video_lateness.back());
  CHECK(maximum_lateness - video_lateness.front() >= 250000);
  // Allow scheduler/encoder jitter while rejecting a retained >=250 ms
  // realtime reanchor. Compare multiple recovered frames rather than one wake.
  for (auto frame = video_lateness.end() - 10; frame != video_lateness.end();
       ++frame) {
    CHECK(*frame - video_lateness.front() < 120000);
  }
  std::vector<std::int64_t> video_output_pts;
  std::vector<std::int64_t> audio_output_pts;
  for (const auto& packet : observations.output) {
    const auto pts =
        av_rescale_q(packet->pts, packet->time_base, AVRational{1, 1000000});
    auto& output =
        packet->stream_index == 0 ? video_output_pts : audio_output_pts;
    if (!output.empty()) CHECK(pts > output.back());
    output.push_back(pts);
  }
  REQUIRE_FALSE(video_source_pts.empty());
  REQUIRE_FALSE(audio_source_pts.empty());
  REQUIRE(video_source_pts.size() > static_cast<std::size_t>(buffered_frames));
  const auto video_time_base = av_inv_q(config.encoder.fps);
  const auto first_slot = av_rescale_q(video_source_pts.front(),
                                       AVRational{1, 1000000}, video_time_base);
  for (std::size_t index = 0; index < video_output_pts.size(); ++index) {
    // Filtering observes 30 FPS source frames; ForceFps then supplies the
    // 50 FPS output slots without shifting the source media timeline.
    CHECK(video_output_pts[index] ==
          av_rescale_q(first_slot + static_cast<std::int64_t>(index),
                       video_time_base, AVRational{1, 1000000}));
  }
  const auto last_returned =
      video_source_pts.size() - static_cast<std::size_t>(buffered_frames) - 1;
  const auto last_slot = av_rescale_q(video_source_pts[last_returned],
                                      AVRational{1, 1000000}, video_time_base);
  CHECK(video_output_pts.back() <=
        av_rescale_q(last_slot, video_time_base, AVRational{1, 1000000}));
  // AAC emits an initial encoder-delay packet before the source's first
  // sample. Every subsequent packet retains the same source-to-output mapping
  // as video; lateness recovery must not retime either track independently.
  const auto first_audio =
      std::lower_bound(audio_output_pts.begin(), audio_output_pts.end(),
                       audio_source_pts.front());
  REQUIRE(first_audio != audio_output_pts.end());
  const auto audio_count =
      static_cast<std::size_t>(audio_output_pts.end() - first_audio);
  REQUIRE(audio_count <= audio_source_pts.size());
  for (std::size_t index = 0; index < audio_count; ++index) {
    CHECK(*(first_audio + static_cast<std::ptrdiff_t>(index)) ==
          audio_source_pts[index]);
  }
  CheckRecording(recording, true, true);
  const auto recorded = OpenMedia(recording);
  std::size_t video_recorded = 0;
  std::size_t audio_recorded = 0;
  std::optional<std::int64_t> video_shift;
  std::optional<std::int64_t> audio_shift;
  for (;;) {
    ffmpeg::Packet packet;
    const int result = av_read_frame(recorded.get(), packet.get());
    if (result == AVERROR_EOF) break;
    REQUIRE(result >= 0);
    const bool video =
        recorded->streams[packet->stream_index]->codecpar->codec_type ==
        AVMEDIA_TYPE_VIDEO;
    auto& count = video ? video_recorded : audio_recorded;
    const auto& encoded = video ? video_output_pts : audio_output_pts;
    REQUIRE(count < encoded.size());
    const auto pts = av_rescale_q(
        packet->pts, recorded->streams[packet->stream_index]->time_base,
        AVRational{1, 1000000});
    const auto shift = pts - encoded[count++];
    auto& track_shift = video ? video_shift : audio_shift;
    if (!track_shift) track_shift = shift;
    // Subtracting independently rounded microsecond timestamps can differ by
    // one microsecond, but the container mapping must remain constant.
    CHECK(shift >= *track_shift - 1);
    CHECK(shift <= *track_shift + 1);
  }
  CHECK(video_recorded == video_output_pts.size());
  CHECK(audio_recorded == audio_output_pts.size());
  REQUIRE(video_shift.has_value());
  REQUIRE(audio_shift.has_value());
  // Recorder quantizes its shared origin to each encoder's time base before
  // container rescaling. Allow half a video tick, rather than normalizing the
  // tracks separately and losing AAC's initial encoder-delay relationship.
  const auto tolerance =
      av_rescale_q(1, av_inv_q(config.encoder.fps), AVRational{1, 1000000}) /
          2 +
      1;
  const auto shift_difference = *video_shift - *audio_shift;
  CHECK(shift_difference >= -tolerance);
  CHECK(shift_difference <= tolerance);
}

TEST_CASE("LivePipeline delivers decodable AV and continues after input EOF",
          "[pipeline][integration][eof]") {
  const auto runtime = InitRuntime();
  OutputDirectory directory;
  Observations observations;
  std::atomic<int> resets{0};
  LivePipeline pipeline(Config());
  Observe(pipeline, observations);
  pipeline.media_filter().SetOnReset([&] { ++resets; });
  CHECK(pipeline.state() == LivePipelineState::kStopped);
  const auto output = pipeline.AddPushUrl(directory.File("live.mp4"));
  REQUIRE(pipeline.Start(SamplePath()));
  CHECK_FALSE(pipeline.Start(SamplePath()));
  REQUIRE(observations.Wait([&] {
    return pipeline.input_status().state == AvMediaSourceState::kEnded ||
           !observations.errors.empty();
  }));
  REQUIRE(observations.ErrorCount() == 0);
  REQUIRE(pipeline.input_status().state == AvMediaSourceState::kEnded);
  std::size_t before = 0;
  {
    std::lock_guard<std::mutex> lock(observations.mutex);
    before = observations.output.size();
  }
  REQUIRE(observations.Wait(
      [&] { return observations.output.size() >= before + 8; }));
  REQUIRE(observations.Wait([&] { return resets.load() == 1; }));
  const auto snapshot = pipeline.status();
  CHECK(snapshot.state == LivePipelineState::kRunning);
  CHECK(snapshot.input.state == AvMediaSourceState::kEnded);
  CHECK(snapshot.remuxer.empty());
  CHECK(pipeline.remuxer_status().empty());
  CHECK(snapshot.error == nullptr);
  const std::string target = "rtsp://127.0.0.1:1/live_pipeline/unavailable";
  CHECK(pipeline.AddPushUrl(target) == target);
  // Leaving recording-only mode needs subsequent frames to register the
  // protocol source. Pending targets are excluded from pusher snapshots.
  REQUIRE(
      observations.Wait([&] { return !pipeline.remuxer_status().empty(); }));
  const auto pushes = pipeline.remuxer_status();
  REQUIRE(pushes.size() == 1);
  CHECK(pushes.front().url == target);
  CHECK(pushes.front().status == 1);
  REQUIRE(pipeline.status().remuxer.size() == 1);
  pipeline.Stop();
  CHECK(resets.load() == 1);
  CHECK(pipeline.state() == LivePipelineState::kStopped);
  REQUIRE(observations.errors.empty());
  REQUIRE_FALSE(observations.input.empty());
  REQUIRE_FALSE(observations.output.empty());

  // Every observer sees the native input header, before conversion/encoding.
  const auto native = OpenMedia(SamplePath());
  ffmpeg::Packet packet;
  std::size_t index = 0;
  while (av_read_frame(native.get(), packet.get()) >= 0) {
    REQUIRE(index < observations.input.size());
    const auto& observed = observations.input[index++];
    CHECK(observed->stream_index == packet->stream_index);
    CHECK(observed->pts == packet->pts);
    CHECK(observed->dts == packet->dts);
    CHECK(observed->size == packet->size);
    packet.Unref();
  }
  CHECK(index == observations.input.size());
  CheckEncoded(observations.output, true, true);
  CheckRecording(output, true, true);
}

TEST_CASE(
    "LivePipeline forwards fixed audio blocks and the encoder target format",
    "[pipeline][integration][audio][frame-size]") {
  const auto runtime = InitRuntime();
  auto config = Config();
  int expected_samples = 1024;
  SECTION("default block size") {}
  SECTION("custom block size") {
    config.output_samples_per_frame = 256;
    expected_samples = 256;
  }
  config.encoder.audio_sample_rate = 32000;
  config.encoder.audio_channel_layout = AV_CHANNEL_LAYOUT_MONO;
  Observations observations;
  std::vector<ffmpeg::Frame> filtered;
  LivePipeline pipeline(config);
  Observe(pipeline, observations);
  pipeline.media_filter().SetOnAudio([&](const ffmpeg::Frame& frame) {
    std::lock_guard<std::mutex> lock(observations.mutex);
    filtered.push_back(frame.Ref());
    observations.changed.notify_all();
    return frame.Ref();
  });
  REQUIRE(pipeline.Start(SamplePath()));
  const bool received = observations.Wait([&] {
    return (filtered.size() >= 8 && !observations.output.empty()) ||
           !observations.errors.empty();
  });
  pipeline.Stop();
  REQUIRE(received);
  REQUIRE(observations.errors.empty());
  REQUIRE(filtered.size() >= 8);
  CHECK(std::any_of(
      observations.output.begin(), observations.output.end(),
      [](const ffmpeg::Packet& packet) { return packet->stream_index == 1; }));
  for (const auto& frame : filtered) {
    CHECK(frame->sample_rate == config.encoder.audio_sample_rate);
    CHECK(frame->format == config.encoder.audio_sample_format);
    CHECK(av_channel_layout_compare(&frame->ch_layout,
                                    &config.encoder.audio_channel_layout) == 0);
    CHECK(frame->nb_samples == expected_samples);
    CHECK(frame->time_base.num == 1);
    CHECK(frame->time_base.den == config.encoder.audio_sample_rate);
  }
  CHECK(pipeline.state() == LivePipelineState::kStopped);
  CHECK_FALSE(pipeline.error());
}

TEST_CASE("LivePipeline records local MP4 before and during a session",
          "[pipeline][integration][local-output]") {
  const auto runtime = InitRuntime();
  OutputDirectory directory;
  Observations observations;
  LivePipeline pipeline(Config());
  Observe(pipeline, observations);
  const auto before = pipeline.AddPushUrl(directory.File("before.mp4"));
  REQUIRE_THROWS_AS(pipeline.AddPushUrl(directory.File("before.m3u8")),
                    std::invalid_argument);
  CHECK(directory.empty());
  REQUIRE(pipeline.Start(SamplePath()));
  REQUIRE(observations.Wait([&] {
    const auto video_packets = std::count_if(
        observations.output.begin(), observations.output.end(),
        [](const auto& packet) { return packet->stream_index == 0; });
    const auto audio_packets = std::count_if(
        observations.output.begin(), observations.output.end(),
        [](const auto& packet) { return packet->stream_index == 1; });
    return (video_packets >= 2 && audio_packets >= 2) ||
           !observations.errors.empty();
  }));
  const auto during = pipeline.AddPushUrl(directory.File("during.mp4"));
  REQUIRE_THROWS_AS(pipeline.AddPushUrl(directory.File("during.m3u8")),
                    std::invalid_argument);
  std::size_t previous = 0;
  {
    std::lock_guard<std::mutex> lock(observations.mutex);
    previous = observations.output.size();
  }
  REQUIRE(observations.Wait([&] {
    return observations.output.size() >= previous + 8 ||
           !observations.errors.empty();
  }));
  CHECK(pipeline.remuxer_status().empty());
  CHECK(pipeline.state() == LivePipelineState::kRunning);
  pipeline.Stop();
  REQUIRE(observations.errors.empty());
  CheckEncoded(observations.output, true, true);
  CheckRecording(before, true, true);
  // Dynamic registration keeps subsequent packets without keyframe selection.
  CheckRecording(during, true, true, false);
}

TEST_CASE("LivePipeline continues encoding after local recording fails",
          "[pipeline][integration][local-output][error]") {
  const auto runtime = InitRuntime();
  OutputDirectory directory;
  const auto parent_file = directory.File("not-a-directory");
  {
    std::ofstream file(parent_file);
    REQUIRE(file.is_open());
  }
  Observations observations;
  LivePipeline pipeline(Config());
  Observe(pipeline, observations);
  pipeline.AddPushUrl(parent_file + "/failed.mp4");
  REQUIRE(pipeline.Start(SamplePath()));
  REQUIRE(observations.Wait([&] {
    return observations.output.size() >= 20 || !observations.errors.empty();
  }));
  CHECK(pipeline.state() == LivePipelineState::kRunning);
  CHECK(pipeline.error() == nullptr);
  pipeline.Stop();
  REQUIRE(observations.errors.empty());
  CheckEncoded(observations.output, true, true);
}

void CheckBufferedAvMarkers(
    const std::vector<ffmpeg::Packet>& packets, int width, int height,
    const std::array<ffmpeg::CodecParameters, 2>* parameters = nullptr) {
  const auto frames = DecodePackets(
      packets, true, 0, parameters ? (*parameters)[0].get() : nullptr);
  REQUIRE_FALSE(frames.empty());
  if (!parameters) REQUIRE(frames.front()->pts == 0);
  const auto marker_luma = [](const ffmpeg::Frame& frame) {
    int sum = 0;
    for (int row = 8; row < 24; ++row)
      for (int column = 8; column < 24; ++column)
        sum += frame->data[0][row * frame->linesize[0] + column];
    return sum / 256.0;
  };
  for (std::size_t index = 1; index < frames.size(); ++index)
    REQUIRE(frames[index]->pts > frames[index - 1]->pts);
  CHECK(marker_luma(frames.front()) >= 170);
  CHECK(marker_luma(frames.front()) <= 190);
  std::vector<std::int64_t> video_events;
  bool was_marked = false;
  for (const auto& frame : frames) {
    REQUIRE(frame->width == width);
    REQUIRE(frame->height == height);
    const bool marked = marker_luma(frame) >= 140;
    if (marked && !was_marked) video_events.push_back(frame->pts);
    was_marked = marked;
  }
  const auto audio = DecodePackets(
      packets, false, 0, parameters ? (*parameters)[1].get() : nullptr);
  REQUIRE_FALSE(audio.empty());
  double energy = 0;
  std::vector<std::int64_t> audio_events;
  bool was_audible = false;
  std::int64_t previous_audio_pts = AV_NOPTS_VALUE;
  for (const auto& frame : audio) {
    REQUIRE(frame->format == AV_SAMPLE_FMT_FLTP);
    REQUIRE(frame->sample_rate == 48000);
    if (previous_audio_pts != AV_NOPTS_VALUE)
      REQUIRE(frame->pts > previous_audio_pts);
    previous_audio_pts = frame->pts;
    double frame_energy = 0;
    for (int channel = 0; channel < frame->ch_layout.nb_channels; ++channel) {
      const auto* samples =
          reinterpret_cast<const float*>(frame->extended_data[channel]);
      for (int sample = 0; sample < frame->nb_samples; ++sample)
        frame_energy += static_cast<double>(samples[sample] * samples[sample]);
    }
    energy += frame_energy;
    const bool audible = frame_energy > 0.01;
    if (audible && !was_audible) audio_events.push_back(frame->pts);
    was_audible = audible;
  }
  REQUIRE(energy > 1.0);
  const std::size_t event_count = parameters ? 3 : 2;
  REQUIRE(video_events.size() >= event_count);
  REQUIRE(audio_events.size() >= event_count);
  const auto video_packet = std::find_if(
      packets.begin(), packets.end(),
      [](const ffmpeg::Packet& packet) { return packet->stream_index == 0; });
  const auto audio_packet = std::find_if(
      packets.begin(), packets.end(),
      [](const ffmpeg::Packet& packet) { return packet->stream_index == 1; });
  REQUIRE(video_packet != packets.end());
  REQUIRE(audio_packet != packets.end());
  for (std::size_t event = 0; event < event_count; ++event) {
    const auto video_us =
        av_rescale_q(video_events[event], (*video_packet)->time_base,
                     AVRational{1, 1000000});
    const auto audio_us =
        av_rescale_q(audio_events[event], (*audio_packet)->time_base,
                     AVRational{1, 1000000});
    CAPTURE(event, video_us, audio_us);
    // A late RTSP subscriber can wait for the next IDR. Subsequent media
    // markers must agree within video quantization and AAC priming/preecho.
    const auto tolerance_us = parameters && event == 0 ? 276000 : 76000;
    CHECK(std::abs(video_us - audio_us) <= tolerance_us);
  }
}

struct PushedAv {
  std::array<ffmpeg::CodecParameters, 2> parameters;
  std::vector<ffmpeg::Packet> packets;
};

PushedAv ReadPushedAv(const std::string& url) {
  ffmpeg::AvDictionary options({{"rtsp_transport", "tcp"},
                                {"timeout", "4000000"},
                                {"analyzeduration", "250000"}});
  const auto input = OpenMedia(url, options.address());
  REQUIRE(input->nb_streams == 2);
  const int video =
      av_find_best_stream(input.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  const int audio =
      av_find_best_stream(input.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
  REQUIRE(video >= 0);
  REQUIRE(audio >= 0);
  PushedAv pushed{{ffmpeg::CodecParameters(*input->streams[video]->codecpar),
                   ffmpeg::CodecParameters(*input->streams[audio]->codecpar)},
                  {}};
  std::array<int, 2> counts{};
  while (pushed.packets.size() < 280 && (counts[0] < 75 || counts[1] < 115)) {
    ffmpeg::Packet packet;
    REQUIRE(av_read_frame(input.get(), packet.get()) >= 0);
    REQUIRE((packet->stream_index == video || packet->stream_index == audio));
    packet->time_base = input->streams[packet->stream_index]->time_base;
    packet->stream_index = packet->stream_index == video ? 0 : 1;
    ++counts[static_cast<std::size_t>(packet->stream_index)];
    pushed.packets.push_back(std::move(packet));
  }
  CHECK(counts[0] >= 75);
  CHECK(counts[1] >= 115);
  const auto keys = std::count_if(pushed.packets.begin(), pushed.packets.end(),
                                  [](const ffmpeg::Packet& packet) {
                                    return packet->stream_index == 0 &&
                                           (packet->flags & AV_PKT_FLAG_KEY);
                                  });
  CAPTURE(counts, keys);
  REQUIRE(keys > 0);
  return pushed;
}

void CheckBufferedAv(int buffered_frames, bool full_hd,
                     std::optional<bool> stall_video = std::nullopt,
                     bool verify_push = false) {
  using Clock = std::chrono::steady_clock;
  CAPTURE(buffered_frames, full_hd, stall_video);
  const auto runtime = InitRuntime();
  auto config = Config();
  config.syncer = {};
  config.encoder.fps = {30, 1};
  config.encoder.width = full_hd ? 1920 : 64;
  config.encoder.height = full_hd ? 1080 : 64;
  if (verify_push) config.encoder.gop_size = 6;
  Observations observations;
  std::deque<ffmpeg::Frame> video_buffer;
  std::deque<ffmpeg::Frame> audio_buffer;
  std::atomic<bool> ready{false};
  std::atomic<bool> premature_packet{false};
  std::atomic<int> video_returned{0};
  std::atomic<int> audio_returned{0};
  int video_calls = 0;
  bool unexpected_dimensions = false;
  std::int64_t first_video_input_pts = AV_NOPTS_VALUE;
  std::int64_t first_video_output_pts = AV_NOPTS_VALUE;
  std::optional<ffmpeg::Frame> first_audio_input;
  std::optional<ffmpeg::Frame> first_audio_output;
  Clock::time_point first_video_input_at;
  Clock::time_point opened;
  struct PacketGate {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool released = false;
    int peer_packets = 0;
    void Release() {
      {
        std::lock_guard lock(mutex);
        released = true;
      }
      changed.notify_all();
    }
  } gate;
  LivePipeline pipeline(config);
  struct ReleaseBeforeStop {
    PacketGate& gate;
    ~ReleaseBeforeStop() { gate.Release(); }
  } release_before_stop{gate};
  Observe(pipeline, observations);
  pipeline.SetOnOutputPacket([&](const ffmpeg::Packet& packet) {
    if (!ready.load()) premature_packet.store(true);
    if (stall_video) {
      std::unique_lock lock(gate.mutex);
      const bool stalled_track = packet->stream_index == (*stall_video ? 0 : 1);
      if (!gate.entered && stalled_track) {
        gate.entered = true;
        gate.changed.notify_all();
        gate.changed.wait(lock, [&] { return gate.released; });
      } else if (gate.entered && !gate.released && !stalled_track) {
        ++gate.peer_packets;
        gate.changed.notify_all();
      }
    }
    observations.Output(packet);
  });
  pipeline.media_filter().SetOnVideo(
      [&](const ffmpeg::Frame& frame) -> std::optional<ffmpeg::Frame> {
        if (++video_calls == 1) {
          first_video_input_pts = frame->pts;
          first_video_input_at = Clock::now();
        }
        unexpected_dimensions |= frame->width != config.encoder.width ||
                                 frame->height != config.encoder.height;
        video_buffer.push_back(frame.Ref());
        if (video_calls <= buffered_frames) return std::nullopt;
        auto output = std::move(video_buffer.front());
        video_buffer.pop_front();
        if (av_frame_make_writable(output.get()) < 0)
          throw std::runtime_error("Cannot mark buffered video");
        const auto source_us =
            av_rescale_q(output->pts - first_video_input_pts, output->time_base,
                         AVRational{1, 1000000});
        // Mark the start of each source second in a small patch.
        const int luma = source_us % 1000000 < 500000 ? 180 : 96;
        for (int plane = 0; plane < 3; ++plane) {
          const int dimension = plane == 0 ? 32 : 16;
          for (int row = 0; row < dimension; ++row)
            std::fill_n(output->data[plane] + row * output->linesize[plane],
                        dimension, plane == 0 ? luma : 128);
        }
        ++video_returned;
        if (!ready.load()) {
          first_video_output_pts = output->pts;
          opened = Clock::now();
          ready.store(true);
        }
        return output;
      });
  pipeline.media_filter().SetOnAudio(
      [&](const ffmpeg::Frame& frame) -> std::optional<ffmpeg::Frame> {
        if (!first_audio_input) first_audio_input = frame.Ref();
        audio_buffer.push_back(frame.Ref());
        if (!ready.load()) return std::nullopt;
        auto output = std::move(audio_buffer.front());
        audio_buffer.pop_front();
        if (!first_audio_output) first_audio_output = output.Ref();
        const int rate = output->sample_rate;
        const auto begin = av_rescale_q(output->pts - (*first_audio_input)->pts,
                                        output->time_base, AVRational{1, rate});
        const auto slot = begin % rate;
        const auto silence_begin = std::max<std::int64_t>(0, rate / 2 - slot);
        const auto silence_end =
            std::min<std::int64_t>(output->nb_samples, rate - slot);
        if (silence_begin < silence_end) {
          if (av_frame_make_writable(output.get()) < 0 ||
              av_samples_set_silence(
                  output->extended_data, static_cast<int>(silence_begin),
                  static_cast<int>(silence_end - silence_begin),
                  output->ch_layout.nb_channels,
                  static_cast<AVSampleFormat>(output->format)) < 0)
            throw std::runtime_error("Cannot mark buffered audio");
        }
        ++audio_returned;
        return output;
      });
  auto input = (fs::u8path(MW_STREAMER_TEST_DATA_DIR) /
                (full_hd ? "h264_aac_1080p_30fps.mp4" : "h264_aac_30fps.mp4"))
                   .generic_u8string();
  std::optional<OutputDirectory> directory;
  std::string push_url;
  if (verify_push) {
    // The ten-second fixture needs a continuous tail beyond the warmup.
    directory.emplace();
    fs::copy_file(fs::u8path(input), fs::u8path(directory->File("source.mp4")));
    input = directory->File("input.ffconcat");
    std::ofstream playlist(fs::u8path(input), std::ios::binary);
    playlist << "ffconcat version 1.0\nfile source.mp4\nfile source.mp4\n";
    playlist.close();
    REQUIRE(playlist);

    const auto port = mw::streamer::test::ReservePort();
    pipeline.AddRtspPublish("127.0.0.1", port);
    push_url = "rtsp://127.0.0.1:" + std::to_string(port) +
               "/live_pipeline/forwarded_buffered_av";
    pipeline.AddPushUrl(push_url);
  }
  REQUIRE(pipeline.Start(input));
  std::optional<PushedAv> pushed;
  if (verify_push) {
    CHECK_FALSE(observations.Wait(
        [&] {
          return !observations.output.empty() || !observations.errors.empty();
        },
        9s));
    REQUIRE(observations.ErrorCount() == 0);
    CHECK(pipeline.remuxer_status().empty());
    pushed = ReadPushedAv(push_url);
    const auto pushes = pipeline.remuxer_status();
    REQUIRE(pushes.size() == 1);
    CHECK(pushes.front().status == 0);
    REQUIRE(observations.ErrorCount() == 0);
  }
  bool stalled = true;
  bool peer_advanced = true;
  if (stall_video) {
    std::unique_lock lock(gate.mutex);
    stalled = gate.changed.wait_for(lock, 12s, [&] { return gate.entered; });
    if (stalled) {
      // Hold one encoding worker beyond the three-frame queue's capacity at
      // 30 fps, while the other worker and shared scheduler keep advancing.
      gate.changed.wait_for(lock, 300ms, [] { return false; });
      peer_advanced = gate.peer_packets >= 4;
    }
    gate.released = true;
    lock.unlock();
    gate.changed.notify_all();
  }
  const bool received = observations.Wait(
      [&] {
        const auto video_packets = std::count_if(
            observations.output.begin(), observations.output.end(),
            [](const ffmpeg::Packet& packet) {
              return packet->stream_index == 0;
            });
        const auto audio_packets = std::count_if(
            observations.output.begin(), observations.output.end(),
            [](const ffmpeg::Packet& packet) {
              return packet->stream_index == 1;
            });
        return (video_returned.load() >= 40 && audio_returned.load() >= 60 &&
                video_packets >= 8 && audio_packets >= 8) ||
               !observations.errors.empty();
      },
      12s);
  pipeline.Stop();
  REQUIRE(stalled);
  CHECK(peer_advanced);
  REQUIRE(received);
  REQUIRE(observations.errors.empty());
  REQUIRE(ready.load());
  REQUIRE_FALSE(unexpected_dimensions);
  video_buffer.clear();
  audio_buffer.clear();
  const auto buffering_us =
      std::chrono::duration_cast<std::chrono::microseconds>(
          opened - first_video_input_at)
          .count();
  CAPTURE(buffering_us);
  REQUIRE_FALSE(premature_packet.load());
  if (buffered_frames == 100) {
    CHECK(buffering_us >= 3200000);
    CHECK(buffering_us < 4000000);
  } else if (buffered_frames == 200) {
    CHECK(buffering_us >= 6500000);
    CHECK(buffering_us < 7500000);
  } else {
    CHECK(buffering_us >= 9800000);
    CHECK(buffering_us < 11500000);
  }
  REQUIRE(video_calls > buffered_frames);
  REQUIRE(first_video_output_pts == first_video_input_pts);
  REQUIRE(first_audio_input);
  REQUIRE(first_audio_output);
  REQUIRE((*first_audio_output)->data[0] == (*first_audio_input)->data[0]);
  REQUIRE((*first_audio_output)->pts == (*first_audio_input)->pts);
  CheckBufferedAvMarkers(observations.output, config.encoder.width,
                         config.encoder.height);
  if (pushed)
    CheckBufferedAvMarkers(pushed->packets, config.encoder.width,
                           config.encoder.height, &pushed->parameters);
}

TEST_CASE("LivePipeline waits for buffered AV at thirty fps before output",
          "[pipeline][integration][buffering]") {
  CheckBufferedAv(GENERATE(100, 200), false);
}

TEST_CASE("LivePipeline waits for buffered 1080p AV before output",
          "[pipeline][integration][buffering][1080p]") {
  CheckBufferedAv(GENERATE(100, 200), true);
}

TEST_CASE("LivePipeline pushes synchronized AV after ten seconds of buffering",
          "[pipeline][integration][buffering][rtsp]") {
  CheckBufferedAv(300, false, std::nullopt, true);
}

TEST_CASE("LivePipeline restores AV markers after either encoder track stalls",
          "[pipeline][integration][backpressure][av-sync]") {
  CheckBufferedAv(100, false, GENERATE(false, true));
}

TEST_CASE("LivePipeline remains silent before input and uses standby after EOF",
          "[pipeline][integration][backup]") {
  const auto runtime = InitRuntime();
  OutputDirectory directory;
  Observations observations;
  auto config = Config();
  config.input.proxy.max_retries = -1;
  config.encoder.audio_sample_format = AV_SAMPLE_FMT_NONE;
  ffmpeg::Frame backup;
  backup->format = AV_PIX_FMT_YUV420P;
  backup->width = 64;
  backup->height = 64;
  REQUIRE(av_frame_get_buffer(backup.get(), 0) >= 0);
  for (int plane = 0; plane < 3; ++plane) {
    const int dimension = plane == 0 ? 64 : 32;
    for (int row = 0; row < dimension; ++row) {
      std::fill_n(backup->data[plane] + row * backup->linesize[plane],
                  dimension, plane == 0 ? 180 : 128);
    }
  }
  config.backup_video = backup.Ref();
  LivePipeline pipeline(config);
  // The pipeline owns its headers and buffer references independently.
  config.backup_video.reset();
  backup.Unref();
  Observe(pipeline, observations);
  SECTION("before the first valid frame") {
    pipeline.AddPushUrl("rtsp://127.0.0.1:1/live_pipeline/not_started");
    REQUIRE(pipeline.Start(directory.File("missing.mp4")));
    CHECK_FALSE(observations.Wait(
        [&] {
          return !observations.output.empty() || !observations.errors.empty();
        },
        2500ms));
    CHECK(pipeline.remuxer_status().empty());
    pipeline.Stop();
    CHECK(observations.input.empty());
    CHECK(observations.output.empty());
    CHECK(observations.errors.empty());
    CHECK_FALSE(pipeline.error());
  }

  SECTION("after the source reaches EOF") {
    const auto output = pipeline.AddPushUrl(directory.File("standby.mp4"));
    REQUIRE(pipeline.Start(SamplePath()));
    REQUIRE(observations.Wait([&] {
      return pipeline.input_status().state == AvMediaSourceState::kEnded ||
             !observations.errors.empty();
    }));
    REQUIRE(pipeline.input_status().state == AvMediaSourceState::kEnded);
    std::size_t packets_at_eof;
    {
      std::lock_guard<std::mutex> lock(observations.mutex);
      packets_at_eof = observations.output.size();
    }
    REQUIRE(observations.Wait(
        [&] {
          return observations.output.size() >= packets_at_eof + 16 ||
                 !observations.errors.empty();
        },
        4s));
    pipeline.Stop();
    REQUIRE(observations.errors.empty());
    CHECK(pipeline.error() == nullptr);
    CHECK_FALSE(observations.input.empty());
    REQUIRE(observations.output.size() >= packets_at_eof + 16);

    CheckRecording(output, true, false);
    const auto frames = DecodePackets(observations.output, true);
    REQUIRE_FALSE(frames.empty());
    const auto& decoded = frames.back();
    REQUIRE(decoded->format == AV_PIX_FMT_YUV420P);
    REQUIRE(decoded->width == 64);
    REQUIRE(decoded->height == 64);
    for (int row = 0; row < decoded->height; ++row) {
      for (int column = 0; column < decoded->width; ++column) {
        const int luma = decoded->data[0][row * decoded->linesize[0] + column];
        REQUIRE(luma >= 178);
        REQUIRE(luma <= 182);
      }
    }
  }
}

TEST_CASE("LivePipeline waits for standby video before publishing audio",
          "[pipeline][integration][backup]") {
  const auto runtime = InitRuntime();
  OutputDirectory directory;
  Observations observations;
  auto config = Config();
  config.syncer.timeout = 750ms;
  std::atomic<int> video_inputs{0};
  std::optional<bool> push_started_before_video;
  LivePipeline pipeline(config);
  pipeline.media_filter().SetOnVideo(
      [&](const ffmpeg::Frame&) -> std::optional<ffmpeg::Frame> {
        ++video_inputs;
        return std::nullopt;
      });
  Observe(pipeline, observations);
  pipeline.SetOnOutputPacket([&](const ffmpeg::Packet& packet) {
    if (packet->stream_index == 0 && !push_started_before_video) {
      push_started_before_video = !pipeline.remuxer_status().empty();
    }
    observations.Output(packet);
  });
  const auto recording = pipeline.AddPushUrl(directory.File("audio-first.mp4"));
  pipeline.AddPushUrl("rtsp://127.0.0.1:1/live_pipeline/audio_first");

  REQUIRE(pipeline.Start(SamplePath()));
  const bool publishing = observations.Wait([&] {
    return !pipeline.remuxer_status().empty() || !observations.errors.empty();
  });
  const auto push_status = pipeline.remuxer_status();
  pipeline.Stop();

  REQUIRE(publishing);
  REQUIRE_FALSE(push_status.empty());
  REQUIRE(observations.errors.empty());
  CHECK_FALSE(pipeline.error());
  CHECK(video_inputs.load() > 0);
  REQUIRE_FALSE(observations.output.empty());
  CHECK(observations.output.front()->stream_index == 1);
  REQUIRE(push_started_before_video.has_value());
  CHECK_FALSE(*push_started_before_video);
  const auto video = DecodePackets(observations.output, true);
  REQUIRE_FALSE(video.empty());
  CHECK(video.front()->data[0][0] == 16);
  CheckRecording(recording, true, true);
}

TEST_CASE("LivePipeline exposes video PTS mapping with clipping disabled",
          "[pipeline][integration][mapping]") {
  const auto runtime = InitRuntime();
  auto config = Config();
  config.encoder.audio_sample_format = AV_SAMPLE_FMT_NONE;
  config.syncer.start_ts = 30s;
  config.syncer.timeout = 2s;
  struct Mapping {
    std::uint64_t generation;
    std::int64_t source_pts;
    AVRational source_base;
    std::int64_t output_pts;
    AVRational output_base;
  };
  std::vector<Mapping> mappings;
  Observations observations;
  LivePipeline pipeline(config);
  Observe(pipeline, observations);
  pipeline.SetOnVideoMapping([&](std::uint64_t generation,
                                 const ffmpeg::Frame& source,
                                 const ffmpeg::Frame& output) {
    std::lock_guard<std::mutex> lock(observations.mutex);
    mappings.push_back({generation, source->pts, source->time_base, output->pts,
                        output->time_base});
  });
  REQUIRE(pipeline.Start(SamplePath()));
  REQUIRE(observations.Wait([&] {
    return (!mappings.empty() && observations.output.size() >= 3) ||
           !observations.errors.empty();
  }));
  REQUIRE_THROWS_AS(pipeline.SetOnVideoMapping({}), std::logic_error);
  pipeline.Stop();

  REQUIRE(observations.errors.empty());
  REQUIRE_FALSE(mappings.empty());
  const auto& first = mappings.front();
  CHECK(first.generation == 0);
  CHECK(av_compare_ts(first.source_pts, first.source_base, first.output_pts,
                      first.output_base) != 0);
  CHECK(std::any_of(observations.output.begin(), observations.output.end(),
                    [&](const ffmpeg::Packet& packet) {
                      return av_compare_ts(packet->pts, packet->time_base,
                                           first.output_pts,
                                           first.output_base) == 0;
                    }));
  CHECK_NOTHROW(pipeline.SetOnVideoMapping({}));
}

TEST_CASE("LivePipeline supports single-track output and restart",
          "[pipeline][integration][restart]") {
  const auto runtime = InitRuntime();
  auto config = Config();
  bool video = true;
  SECTION("video only") {
    config.encoder.audio_sample_format = AV_SAMPLE_FMT_NONE;
  }
  SECTION("audio only") {
    video = false;
    config.encoder.video_pixel_format = AV_PIX_FMT_NONE;
    config.encoder.fps = {0, 0};
  }
  OutputDirectory directory;
  Observations observations;
  LivePipeline pipeline(config);
  Observe(pipeline, observations);
  CHECK(pipeline.output_streams().empty());
  for (int session = 0; session < 2; ++session) {
    const auto output = pipeline.AddPushUrl(
        directory.File("session-" + std::to_string(session) + ".mp4"));
    std::size_t before = 0;
    {
      std::lock_guard<std::mutex> lock(observations.mutex);
      before = observations.output.size();
    }
    REQUIRE(pipeline.Start(SamplePath()));
    const auto streams = pipeline.output_streams();
    REQUIRE(streams.size() == 1);
    CHECK(streams.front().codec_parameters.get()->codec_type ==
          (video ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO));
    REQUIRE(observations.Wait([&] {
      return observations.output.size() >= before + 6 ||
             !observations.errors.empty();
    }));
    REQUIRE_THROWS_AS(pipeline.SetOnInputPacket({}), std::logic_error);
    REQUIRE_THROWS_AS(pipeline.SetOnOutputPacket({}), std::logic_error);
    REQUIRE_THROWS_AS(pipeline.SetOnError({}), std::logic_error);
    REQUIRE_THROWS_AS(pipeline.media_filter(), std::logic_error);
    pipeline.RequestStop();
    pipeline.Stop();
    pipeline.Stop();
    REQUIRE(observations.errors.empty());
    CHECK(pipeline.error() == nullptr);
    CheckEncoded(observations.output, video, !video, before);
    CheckRecording(output, video, !video);
    // Completed Stop provides a callback barrier; retained packets stay valid.
    const auto count = observations.output.size();
    pipeline.Stop();
    CHECK(observations.output.size() == count);
  }
}

class SessionError final : public std::runtime_error {
 public:
  SessionError() : std::runtime_error("pipeline callback failure") {}
};

TEST_CASE(
    "LivePipeline reports the first component failure and permits snapshots",
    "[pipeline][error]") {
  const auto runtime = InitRuntime();
  OutputDirectory directory;
  Observations observations;
  LivePipeline pipeline(Config());
  std::string input = SamplePath();
  bool callback_error = true;
  bool remuxer_error = false;
  std::optional<std::int64_t> first_video_dts;
  SECTION("source terminal failure") {
    callback_error = false;
    input = directory.File("missing.mp4");
  }
  SECTION("scheduler business filter failure") {
    pipeline.media_filter().SetOnVideo(
        [](const ffmpeg::Frame&) -> ffmpeg::Frame { throw SessionError(); });
  }
  SECTION("input observer failure") {
    pipeline.SetOnInputPacket(
        [](const ffmpeg::Packet&) { throw SessionError(); });
  }
  SECTION("encoded output observer failure") {
    pipeline.SetOnOutputPacket(
        [](const ffmpeg::Packet&) { throw SessionError(); });
  }
  SECTION("remuxer retains the original asynchronous DTS failure") {
    callback_error = false;
    remuxer_error = true;
    pipeline.SetOnOutputPacket([&](const ffmpeg::Packet& packet) {
      if (packet->stream_index != 0) return;
      if (!first_video_dts) {
        first_video_dts = packet->dts;
      } else {
        // Fault injection only: corrupt the encoder-owned packet before the
        // pipeline submits it, so the poller reports an asynchronous failure.
        const_cast<AVPacket*>(packet.get())->dts = *first_video_dts - 1;
      }
    });
  }
  bool snapshot_failed = false;
  pipeline.SetOnError([&](std::exception_ptr error) {
    const auto snapshot = pipeline.status();
    snapshot_failed =
        snapshot.state == LivePipelineState::kFailed && snapshot.error == error;
    pipeline.RequestStop();
    observations.Error(error);
  });
  const bool started = pipeline.Start(input);
  REQUIRE(observations.Wait([&] { return !observations.errors.empty(); }));
  pipeline.Stop();
  CHECK(snapshot_failed);
  CHECK(pipeline.state() == LivePipelineState::kFailed);
  CHECK(observations.errors.size() == 1);
  REQUIRE(pipeline.error() != nullptr);
  CHECK(pipeline.error() == observations.errors.front());
  if (callback_error) {
    CHECK_THROWS_AS(std::rethrow_exception(pipeline.error()), SessionError);
  }
  if (remuxer_error) {
    CHECK_THROWS_AS(std::rethrow_exception(pipeline.error()),
                    std::invalid_argument);
    try {
      std::rethrow_exception(pipeline.error());
    } catch (const std::invalid_argument& failure) {
      CHECK(std::string(failure.what()) == "编码包 DTS 回退");
    }
  }
  static_cast<void>(started);
}

TEST_CASE("LivePipeline rolls back startup failure before restarting",
          "[pipeline][startup][restart]") {
  const auto runtime = InitRuntime();
  OutputDirectory directory;
  Observations observations;
  LivePipeline pipeline(Config());
  Observe(pipeline, observations);
  pipeline.media_filter().SetOnStart([] { throw SessionError(); });
  pipeline.AddPushUrl(directory.File("failed.mp4"));
  CHECK_FALSE(pipeline.Start(SamplePath()));
  CHECK(pipeline.state() == LivePipelineState::kFailed);
  REQUIRE(observations.errors.size() == 1);
  CHECK_THROWS_AS(std::rethrow_exception(pipeline.error()), SessionError);
  pipeline.Stop();
  pipeline.media_filter().SetOnStart({});
  const auto output = pipeline.AddPushUrl(directory.File("recovered.mp4"));
  REQUIRE(pipeline.Start(SamplePath()));
  CHECK(pipeline.error() == nullptr);
  REQUIRE(observations.Wait([&] { return observations.output.size() >= 10; }));
  pipeline.Stop();
  CHECK(observations.errors.size() == 1);
  CHECK(pipeline.state() == LivePipelineState::kStopped);
  CheckEncoded(observations.output, true, true);
  CheckRecording(output, true, true);
}

TEST_CASE("LivePipeline honors RequestStop during startup without an error",
          "[pipeline][startup][cancel]") {
  const auto runtime = InitRuntime();
  Observations observations;
  LivePipeline pipeline(Config());
  Observe(pipeline, observations);
  pipeline.media_filter().SetOnStart([&] { pipeline.RequestStop(); });
  CHECK_FALSE(pipeline.Start(SamplePath()));
  CHECK(pipeline.state() == LivePipelineState::kStopped);
  CHECK(pipeline.error() == nullptr);
  pipeline.Stop();
  CHECK(observations.errors.empty());
  CHECK(observations.output.empty());
  const auto input_count = observations.input.size();
  pipeline.Stop();
  CHECK(observations.input.size() == input_count);
}

}  // namespace

namespace {

void CheckProcessorClip(ffmpeg::HwDeviceType type, int output_fps = 25) {
  const auto runtime = InitRuntime();
  const OutputDirectory directory;
  auto config = Config();
  config.encoder.fps = {output_fps, 1};
  config.encoder.gop_size = 5;
  config.clip.enabled = true;
  config.syncer.timeout = 2s;
  config.syncer.start_ts = 30s;
  const bool hardware = type != ffmpeg::HwDeviceType::kCpu;
  AVPixelFormat surface = AV_PIX_FMT_NONE;
  if (hardware) {
    config.encoder.width = 1920;
    config.encoder.height = 1080;
    config.encoder.fps = {30, 1};
    config.encoder.video_pixel_format = AV_PIX_FMT_NV12;
#if MW_ENABLE_RKMPP
    if (type == ffmpeg::HwDeviceType::kRkmpp) {
      surface = AV_PIX_FMT_DRM_PRIME;
      config.encoder.video_options.clear();
      config.encoder.video_encoder_name = "h264_rkmpp";
    }
#endif
#if MW_ENABLE_CUDA
    if (type == ffmpeg::HwDeviceType::kCuda) {
      surface = AV_PIX_FMT_CUDA;
      config.encoder.video_encoder_name = "h264_nvenc";
      config.encoder.video_options = {{"preset", "p1"}, {"tune", "ull"}};
    }
#endif
  }
  const ffmpeg::HwDeviceContext device(type);
  std::atomic<bool> received_mapping{false};
  LivePipeline pipeline(device, config);
  std::atomic<int> inputs{0};
  std::atomic<bool> submitted{false};
  std::atomic<bool> invalid_surface{false};
  std::atomic<bool> event_off_grid{false};
  std::atomic<bool> event_dropped{false};
  std::optional<std::int64_t> previous_slot;
  pipeline.SetOnVideoMapping(
      [&](std::uint64_t, const ffmpeg::Frame&, const ffmpeg::Frame&) {
        received_mapping = true;
      });
  pipeline.media_filter().SetOnVideo(
      [&](const ffmpeg::Frame& input) -> std::optional<ffmpeg::Frame> {
        if (hardware) {
          if (input->format == surface && input->hw_frames_ctx) {
            const auto* frames = reinterpret_cast<const AVHWFramesContext*>(
                input->hw_frames_ctx->data);
            if (frames->sw_format != AV_PIX_FMT_NV12) invalid_surface = true;
          } else {
            invalid_surface = true;
          }
        }
        const auto target_time_base = av_inv_q(config.encoder.fps);
        const auto slot =
            av_rescale_q(input->pts, input->time_base, target_time_base);
        if (inputs.fetch_add(1) == 10) {
          event_off_grid = av_compare_ts(input->pts, input->time_base, slot,
                                         target_time_base) != 0;
          event_dropped = previous_slot && *previous_slot == slot;
          mw::streamer::ClipRequest request;
          request.event_id = "processor-goal";
          request.time = {pipeline.clip_generation(), input->pts,
                          input->time_base};
          request.before = 80ms;
          request.after = 80ms;
          request.path = directory.File("event.mp4");
          pipeline.SubmitClip(request);
          submitted = true;
        }
        previous_slot = slot;
        return input.Ref();
      });
  Observations observations;
  Observe(pipeline, observations);
  const auto source =
      hardware
          ? (fs::u8path(MW_STREAMER_TEST_DATA_DIR) / "h264_aac_1080p_30fps.mp4")
                .generic_u8string()
          : (fs::u8path(MW_STREAMER_TEST_DATA_DIR) / "h264_aac_30fps.mp4")
                .generic_u8string();
  const bool started = pipeline.Start(source);
  if (!started && pipeline.error()) std::rethrow_exception(pipeline.error());
  REQUIRE(started);
  REQUIRE(observations.Wait([&] { return inputs.load() >= 35; }));
  pipeline.Stop();
  CHECK(submitted.load());
  CHECK(received_mapping.load());
  CHECK_FALSE(pipeline.error());
  if (hardware) {
    CHECK_FALSE(invalid_surface.load());
  } else {
    CHECK(event_off_grid.load());
    CHECK(event_dropped.load() == (output_fps < 30));
  }
  CheckRecording(directory.File("event.mp4"), true, true);
}

}  // namespace

TEST_CASE("LivePipeline clips processor source time on its output timeline",
          "[live_pipeline][clip][integration]") {
  CheckProcessorClip(ffmpeg::HwDeviceType::kCpu, GENERATE(10, 25, 50));
}

#if MW_ENABLE_RKMPP
TEST_CASE("LivePipeline clips DRM PRIME frames with RKMPP",
          "[live_pipeline][clip][rkmpp]") {
  CheckProcessorClip(ffmpeg::HwDeviceType::kRkmpp);
}
#endif

#if MW_ENABLE_CUDA
TEST_CASE("LivePipeline clips CUDA frames through NVENC without downloading",
          "[.][live_pipeline][clip][cuda]") {
  CheckProcessorClip(ffmpeg::HwDeviceType::kCuda);
}
#endif

TEST_CASE("LivePipeline rejects disabled clip requests without failing live",
          "[live_pipeline][clip]") {
  const auto runtime = InitRuntime();
  const OutputDirectory directory;
  LivePipeline pipeline(Config());
  mw::streamer::ClipRequest request;
  request.event_id = "disabled";
  request.path = directory.File("disabled.mp4");
  pipeline.SubmitClip(request);
  CHECK_FALSE(pipeline.error());
  Observations observations;
  Observe(pipeline, observations);
  REQUIRE(pipeline.Start(SamplePath()));
  pipeline.SubmitClip(request);
  REQUIRE(observations.Wait([&] { return observations.output.size() >= 10; }));
  pipeline.Stop();
  CHECK_FALSE(pipeline.error());
  CHECK(directory.empty());
}

TEST_CASE("LivePipeline loop epochs reject events from a previous source pass",
          "[live_pipeline][clip][loop][generation]") {
  const auto runtime = InitRuntime();
  const OutputDirectory directory;
  auto config = Config();
  config.input.proxy.loop = true;
  config.encoder.gop_size = 5;
  config.clip.enabled = true;
  config.syncer.timeout = 2s;
  LivePipeline pipeline(config);
  std::uint64_t first_generation = 0;
  std::uint64_t last_video_generation = 0;
  int generation_inputs = 0;
  mw::streamer::ClipRequest first_event;
  std::int64_t repeated_pts = AV_NOPTS_VALUE;
  std::atomic<int> second_inputs{0};
  std::atomic<std::uint64_t> eof_generation{0};
  std::atomic<std::uint64_t> second_generation{0};
  std::atomic<std::uint64_t> first_unfinished_generation{0};
  std::atomic<bool> source_generation_matches{true};
  pipeline.SetOnInputGenerationFinished([&](std::uint64_t generation) {
    first_unfinished_generation = generation + 1;
  });
  pipeline.media_filter().SetOnReset([&] {
    if (first_generation != 0 && pipeline.clip_generation() == first_generation)
      eof_generation = pipeline.clip_generation();
  });
  pipeline.media_filter().SetOnVideo(
      [&](const ffmpeg::Frame& input) -> std::optional<ffmpeg::Frame> {
        const auto generation = pipeline.clip_generation();
        if (input.source_generation() != generation ||
            generation != first_unfinished_generation.load()) {
          source_generation_matches = false;
        }
        if (first_generation == 0) first_generation = generation;
        if (generation != last_video_generation) {
          generation_inputs = 0;
          last_video_generation = generation;
        }
        const int index = generation_inputs++;
        if (generation != first_generation) {
          second_generation = generation;
          ++second_inputs;
        }
        if (index == 10) {
          mw::streamer::ClipRequest request;
          request.event_id = "loop-goal";
          request.time = {generation, input->pts, input->time_base};
          request.before = 80ms;
          request.after = 80ms;
          request.path = directory.File("current-loop.mp4");
          if (generation == first_generation) {
            first_event = request;
            first_event.path = directory.File("stale-loop.mp4");
          } else {
            repeated_pts = input->pts;
            pipeline.SubmitClip(first_event);
            pipeline.SubmitClip(request);
          }
        }
        return input.Ref();
      });
  Observations observations;
  Observe(pipeline, observations);
  REQUIRE(pipeline.Start(SamplePath()));
  REQUIRE(observations.Wait([&] { return second_inputs.load() >= 35; }));
  pipeline.Stop();
  CHECK_FALSE(pipeline.error());
  CHECK(source_generation_matches.load());
  CHECK(eof_generation.load() == first_generation);
  CHECK(second_generation.load() > first_generation);
  CHECK(repeated_pts == first_event.time.pts);
  CHECK_FALSE(fs::exists(fs::u8path(directory.File("stale-loop.mp4"))));
  REQUIRE(fs::exists(fs::u8path(directory.File("current-loop.mp4"))));
  const auto recording = OpenMedia(directory.File("current-loop.mp4"));
  CHECK(recording->nb_streams == 2);
}
