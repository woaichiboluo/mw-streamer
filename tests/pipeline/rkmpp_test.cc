#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/mathematics.h>
}

#include "mw/streamer/init/init.h"
#include "mw/streamer/pipeline/offline_pipeline.h"
#include "mw/streamer/writer/writer.h"

namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace ffmpeg = mw::streamer::ffmpeg;
using mw::streamer::OfflinePipeline;
using mw::streamer::OfflinePipelineState;

struct TemporaryOutput {
  fs::path path =
      fs::temp_directory_path() /
      ("mw-rkmpp-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()) +
       ".mp4");
  ~TemporaryOutput() {
    std::error_code error;
    fs::remove(path, error);
  }
};

void Run(OfflinePipeline& pipeline, const fs::path& path) {
  const bool started = pipeline.Start(path.generic_u8string());
  const auto deadline = std::chrono::steady_clock::now() + 40s;
  while (started && pipeline.state() != OfflinePipelineState::kEnded &&
         pipeline.state() != OfflinePipelineState::kFailed &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(5ms);
  }
  pipeline.Stop();
  if (auto error = pipeline.error()) std::rethrow_exception(error);
  REQUIRE(started);
  REQUIRE(pipeline.state() == OfflinePipelineState::kEnded);
}

TEST_CASE("RKMPP transcodes all 300 H.264 frames through DRM PRIME to MP4",
          "[pipeline][integration][rkmpp]") {
  const std::string codec = GENERATE("h264", "hevc");
  CAPTURE(codec);
  mw::streamer::InitConfig init;
  init.enable_cpu_affinity = false;
  const std::unique_ptr<mw::streamer::MwStreamerContext,
                        decltype(&mw::streamer::Shutdown)>
      runtime(mw::streamer::Init(init), &mw::streamer::Shutdown);
  const TemporaryOutput output;
  const ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  mw::streamer::AvEncoderConfig encoder;
  encoder.video_encoder_name = codec + "_rkmpp";
  encoder.video_pixel_format = AV_PIX_FMT_NV12;
  encoder.width = 1920;
  encoder.height = 1080;
  encoder.fps = {30, 1};
  encoder.audio_sample_format = AV_SAMPLE_FMT_NONE;
  mw::streamer::Writer writer(device);
  writer.Open(output.path.generic_u8string(), encoder);

  mw::streamer::OfflinePipelineConfig input;
  input.video_decoder.decoder_name = "h264_rkmpp";
  int submitted = 0;
  OfflinePipeline source(device, input);
  source.media_filter().SetOnVideo([&](const ffmpeg::Frame& frame) {
    if (frame->format != AV_PIX_FMT_DRM_PRIME || !frame->hw_frames_ctx ||
        !frame->data[0]) {
      throw std::runtime_error("Expected a DRM PRIME hardware frame");
    }
    const auto* pool =
        reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
    if (pool->sw_format != AV_PIX_FMT_NV12) {
      throw std::runtime_error("Expected NV12 hardware surfaces");
    }
    writer.WriteVideo(frame);
    ++submitted;
    return ffmpeg::Frame{};
  });
  Run(source,
      fs::u8path(MW_STREAMER_TEST_DATA_DIR) / "h264_aac_1080p_30fps.mp4");
  writer.Finish();
  REQUIRE(submitted == 300);

  // Decode the finalized file independently with FFmpeg's software decoder.
  mw::streamer::OfflinePipelineConfig verify;
  verify.video_decoder.decoder_name = codec;
  int decoded = 0;
  OfflinePipeline playback(verify);
  playback.media_filter().SetOnVideo([&](const ffmpeg::Frame& frame) {
    if (frame->width != encoder.width || frame->height != encoder.height ||
        frame->pts == AV_NOPTS_VALUE || frame->time_base.num <= 0 ||
        frame->time_base.den <= 0 ||
        av_rescale_q(frame->pts, frame->time_base, AVRational{1, 30}) !=
            decoded) {
      throw std::runtime_error(
          "Unexpected output dimensions or presentation time");
    }
    ++decoded;
    return ffmpeg::Frame{};
  });
  Run(playback, output.path);
  REQUIRE(decoded == submitted);
}

}  // namespace
