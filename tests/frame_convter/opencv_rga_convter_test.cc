#include "mw/frame_convter/opencv_rga_convter.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <opencv2/core.hpp>
#include <opencv2/core/ocl.hpp>
#include <stdexcept>
#include <vector>

#include "mw/frame_convter/opencv_cpu_convter.h"
#include "mw/image/opencv.h"

extern "C" {
#include <libavutil/hwcontext.h>
}

#include "mw/streamer/ffmpeg/frame.h"
#include "mw/streamer/ffmpeg/hw_device_context.h"

namespace {

using mw::frame_convter::OpencvRgaConvter;
namespace ffmpeg = mw::streamer::ffmpeg;

ffmpeg::Frame UploadSample(ffmpeg::HwDeviceContext& device, int luma = 100) {
  ffmpeg::Frame cpu;
  cpu->format = AV_PIX_FMT_NV12;
  cpu->width = 640;
  cpu->height = 480;
  REQUIRE(av_frame_get_buffer(cpu.get(), 64) == 0);
  for (int y = 0; y < cpu->height; ++y) {
    std::fill_n(cpu->data[0] + y * cpu->linesize[0], cpu->width, luma);
  }
  for (int y = 0; y < cpu->height / 2; ++y) {
    auto* uv = cpu->data[1] + y * cpu->linesize[1];
    for (int x = 0; x < cpu->width; x += 2) {
      uv[x] = 96;
      uv[x + 1] = 190;
    }
  }

  ffmpeg::Frame reference;
  reference->hw_frames_ctx = av_hwframe_ctx_alloc(device.get());
  REQUIRE(reference->hw_frames_ctx != nullptr);
  auto* pool =
      reinterpret_cast<AVHWFramesContext*>(reference->hw_frames_ctx->data);
  pool->format = AV_PIX_FMT_DRM_PRIME;
  pool->sw_format = AV_PIX_FMT_NV12;
  pool->width = cpu->width;
  pool->height = cpu->height;
  REQUIRE(av_hwframe_ctx_init(reference->hw_frames_ctx) == 0);
  ffmpeg::Frame frame;
  REQUIRE(av_hwframe_get_buffer(reference->hw_frames_ctx, frame.get(), 0) == 0);
  REQUIRE(av_hwframe_transfer_data(frame.get(), cpu.get(), 0) == 0);
  frame->colorspace = AVCOL_SPC_BT709;
  frame->color_range = AVCOL_RANGE_MPEG;
  frame->pts = 12345;
  frame->time_base = {1, 90000};
  frame->duration = 3000;
  return frame;
}

void CheckSample(const cv::UMat& image) {
  REQUIRE(image.type() == CV_8UC3);
  const auto pixels = image.getMat(cv::ACCESS_READ);
  const auto bgr = pixels.at<cv::Vec3b>(pixels.rows / 2, pixels.cols / 2);
  // BT.709 limited-range YUV (100, 96, 190) distinguishes BGR from RGB
  // and the BT.709 matrix from BT.601.
  CHECK(std::abs(bgr[0] - 30) <= 4);
  CHECK(std::abs(bgr[1] - 72) <= 4);
  CHECK(std::abs(bgr[2] - 209) <= 4);
}

TEST_CASE("Image retains RGA output and passes it back without remapping",
          "[image][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  OpencvRgaConvter converter(device);
  const auto source = UploadSample(device);
  auto image = mw::image::WrapUMat(converter.ToMat(source));
  auto roi = image.Roi({64, 32, 160, 120});
  REQUIRE(AsUMat(roi).u == AsUMat(image).u);
  auto output = converter.ToFrame(AsUMat(image), source);
  CHECK(output->pts == source->pts);
  image.Release();
  CheckSample(AsUMat(roi));
}

TEST_CASE("Image clone survives recycling the RGA source",
          "[image][clone][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  OpencvRgaConvter converter(device);
  auto source = mw::image::WrapUMat(converter.ToMat(UploadSample(device)));
  auto* handle = AsUMat(source).handle(cv::ACCESS_READ);
  auto full = source.Clone();
  auto roi = source.Roi({13, 23, 157, 97}).Clone();
  REQUIRE(AsUMat(full).u->currAllocator != AsUMat(source).u->currAllocator);
  REQUIRE(AsUMat(roi).size() == cv::Size(157, 97));
  source.Release();
  auto next = converter.ToMat(UploadSample(device, 180));
  REQUIRE(next.handle(cv::ACCESS_READ) == handle);
  CheckSample(AsUMat(full));
  CheckSample(AsUMat(roi));
}

TEST_CASE("RGA retains BGR pixels in a UMat ROI after releasing its parent",
          "[frame_convter][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  OpencvRgaConvter converter(device);
  cv::UMat roi;
  {
    const auto frame = UploadSample(device);
    auto image = converter.ToMat(frame);
    REQUIRE(image.size() == cv::Size(640, 480));
    CheckSample(image);
    roi = image(cv::Rect(64, 32, 160, 120));
  }
  auto other = converter.ToMat(UploadSample(device));
  other.setTo(cv::Scalar::all(0));
  REQUIRE(roi.size() == cv::Size(160, 120));
  CheckSample(roi);
}

TEST_CASE("RGA recycles imports only after the last image and CPU view",
          "[frame_convter][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  OpencvRgaConvter converter(device);
  const auto source = UploadSample(device);
  const auto bright = UploadSample(device, 180);
  auto image = converter.ToMat(source);
  auto* handle = image.handle(cv::ACCESS_READ);
  REQUIRE(handle != nullptr);
  auto roi = image(cv::Rect(1, 1, 64, 32));
  image.release();
  auto other = converter.ToMat(bright);
  REQUIRE(other.handle(cv::ACCESS_READ) != handle);
  auto mapped = roi.getMat(cv::ACCESS_READ);
  roi.release();
  auto third = converter.ToMat(bright);
  REQUIRE(third.handle(cv::ACCESS_READ) != handle);
  CHECK(std::abs(mapped.at<cv::Vec3b>(0, 0)[1] - 72) <= 4);
  mapped.release();
  auto reused = converter.ToMat(bright);
  REQUIRE(reused.handle(cv::ACCESS_READ) == handle);
  CHECK(reused.getMat(cv::ACCESS_READ).at<cv::Vec3b>(0, 0)[1] > 150);
}

TEST_CASE("RGA leaves retained frames intact beyond cache capacity",
          "[frame_convter][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  const auto source = UploadSample(device);
  std::vector<cv::UMat> pending;
  {
    OpencvRgaConvter converter(device);
    for (int i = 0; i < 6; ++i) {
      auto image = converter.ToMat(source);
      for (const auto& prior : pending)
        REQUIRE(prior.handle(cv::ACCESS_READ) != image.handle(cv::ACCESS_READ));
      pending.push_back(image);
    }
    converter.ToMat(source).setTo(cv::Scalar::all(0));
  }
  for (const auto& image : pending) CheckSample(image);
}

TEST_CASE("OpenCL reads see alternating RGA frames after reuse",
          "[frame_convter][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  OpencvRgaConvter converter(device);
  const auto source = UploadSample(device);
  const auto bright = UploadSample(device, 180);
  const cv::ocl::ProgramSource program(R"CLC(
    __kernel void sample_bgr(__global const uchar* src, __global uchar* dst) {
      dst[0]=src[1];
    }
  )CLC");
  std::vector<cv::UMat> results;
  for (int i = 0; i < 12; ++i) {
    auto image = converter.ToMat(i % 2 ? bright : source);
    results.emplace_back(1, 1, CV_8UC1);
    cv::ocl::Kernel kernel("sample_bgr", program);
    REQUIRE_FALSE(kernel.empty());
    size_t size[] = {1};
    REQUIRE(kernel
                .args(cv::ocl::KernelArg::PtrReadOnly(image),
                      cv::ocl::KernelArg::PtrWriteOnly(results.back()))
                .run(1, size, size, false));
  }
  cv::ocl::finish();
  for (std::size_t i = 0; i < results.size(); ++i) {
    int value = results[i].getMat(cv::ACCESS_READ).at<unsigned char>(0, 0);
    CHECK(std::abs(value - (i % 2 ? 165 : 72)) <= 5);
  }
}

TEST_CASE("RGA converts edited native BGR storage back to NV12",
          "[frame_convter][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  OpencvRgaConvter converter(device);
  const auto source = UploadSample(device);
  auto image = converter.ToMat(source);
  image(cv::Rect(0, 0, 320, 480)).setTo(cv::Scalar(255, 0, 0));
  const auto output = converter.ToFrame(image, source);
  REQUIRE(output->format == AV_PIX_FMT_DRM_PRIME);
  REQUIRE(output->width == 640);
  REQUIRE(output->height == 480);
  CHECK(output->pts == source->pts);
  CHECK(output->duration == source->duration);
  CHECK(output->time_base.num == source->time_base.num);
  CHECK(output->time_base.den == source->time_base.den);
  CHECK(output->colorspace == AVCOL_SPC_BT709);
  CHECK(output->color_range == AVCOL_RANGE_MPEG);

  ffmpeg::Frame cpu;
  REQUIRE(av_hwframe_transfer_data(cpu.get(), output.get(), 0) == 0);
  REQUIRE(cpu->format == AV_PIX_FMT_NV12);
  const auto* y = cpu->data[0] + 240 * cpu->linesize[0];
  const auto* uv = cpu->data[1] + 120 * cpu->linesize[1];
  // Left half is blue; right half retains the source color.
  CHECK(std::abs(y[160] - 32) <= 4);
  CHECK(std::abs(uv[160] - 240) <= 4);
  CHECK(std::abs(uv[161] - 118) <= 4);
  CHECK(std::abs(y[480] - 100) <= 4);
  CHECK(std::abs(uv[480] - 96) <= 4);
  CHECK(std::abs(uv[481] - 190) <= 4);
}

TEST_CASE("RGA accepts independent BGR UMat storage and pitched ROIs",
          "[frame-convter][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  OpencvRgaConvter converter(device);
  auto source = UploadSample(device);
  cv::UMat image;
  SECTION("CPU upload") {
    image = mw::frame_convter::OpencvCpuConvter::ToUMat(
        cv::Mat(240, 320, CV_8UC3, cv::Scalar(30, 72, 209)));
  }
  SECTION("independent OpenCL ROI") {
    cv::UMat storage(480, 640, CV_8UC3, cv::Scalar::all(0));
    image = storage(cv::Rect(13, 23, 328, 240));
    image.setTo(cv::Scalar(30, 72, 209));
  }
  SECTION("RGA ROI") {
    auto original = converter.ToMat(source);
    image = original(cv::Rect(13, 23, 320, 240));
    original(cv::Rect(0, 0, 640, 22)).setTo(cv::Scalar::all(0));
  }
  const auto result = converter.ToFrame(image, source);
  REQUIRE(result->width == image.cols);
  REQUIRE(result->height == 240);
  auto round_trip = converter.ToMat(result);
  CheckSample(round_trip);
  const auto cpu = mw::frame_convter::OpencvCpuConvter::ToMat(round_trip);
  CHECK(std::abs(cpu.at<cv::Vec3b>(0, 0)[2] - 209) <= 5);
  CHECK(std::abs(cpu.at<cv::Vec3b>(239, image.cols - 1)[2] - 209) <= 5);
}

TEST_CASE("RGA shared images retain mapped storage beyond converter lifetime",
          "[frame-convter][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  const auto source = UploadSample(device);
  cv::UMat image;
  {
    OpencvRgaConvter converter(device);
    image = converter.ToMat(source);
  }
  CheckSample(image);
  {
    auto mapped = image.getMat(cv::ACCESS_WRITE);
    mapped.setTo(cv::Scalar(255, 0, 0));
  }
  OpencvRgaConvter converter(device);
  const auto restored = converter.ToMat(converter.ToFrame(image, source));
  const auto cpu = mw::frame_convter::OpencvCpuConvter::ToMat(restored);
  CHECK(cpu.at<cv::Vec3b>(240, 320)[0] >= 250);
  CHECK(cpu.at<cv::Vec3b>(240, 320)[2] <= 5);
}

TEST_CASE("RGA selects BT601 limited and full range from the frame",
          "[frame-convter][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  OpencvRgaConvter converter(device);
  auto source = UploadSample(device);
  source->colorspace = AVCOL_SPC_SMPTE170M;
  for (const auto range : {AVCOL_RANGE_MPEG, AVCOL_RANGE_JPEG}) {
    source->color_range = range;
    auto image = converter.ToMat(source);
    const auto cpu = mw::frame_convter::OpencvCpuConvter::ToMat(image);
    const auto bgr = cpu.at<cv::Vec3b>(240, 320);
    const auto expected = range == AVCOL_RANGE_MPEG ? cv::Vec3b(33, 60, 197)
                                                    : cv::Vec3b(43, 67, 187);
    for (int i = 0; i < 3; ++i) CHECK(std::abs(bgr[i] - expected[i]) <= 4);
    ffmpeg::Frame decoded;
    const auto output = converter.ToFrame(image, source);
    REQUIRE(av_hwframe_transfer_data(decoded.get(), output.get(), 0) == 0);
    CHECK(std::abs(decoded->data[0][0] - 100) <= 4);
    CHECK(std::abs(decoded->data[1][0] - 96) <= 4);
    CHECK(std::abs(decoded->data[1][1] - 190) <= 4);
  }
}

TEST_CASE("RGA allocates NV12 surfaces and rejects invalid inputs",
          "[frame_convter][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  OpencvRgaConvter converter(device);
  const auto source = UploadSample(device);
  const auto frame = converter.allocate(source, 320, 240);
  REQUIRE(frame->format == AV_PIX_FMT_DRM_PRIME);
  REQUIRE(frame->data[0] != nullptr);
  REQUIRE(frame->hw_frames_ctx != nullptr);
  const auto* pool =
      reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
  CHECK(pool->sw_format == AV_PIX_FMT_NV12);
  CHECK(frame->width == 320);
  CHECK(frame->height == 240);
  CHECK(frame->pts == source->pts);
  REQUIRE_THROWS_AS(converter.allocate(source, 319, 240),
                    std::invalid_argument);
  REQUIRE_THROWS_AS(converter.ToMat(ffmpeg::Frame{}), std::invalid_argument);
  REQUIRE_THROWS_AS(converter.ToFrame(cv::UMat{}, source),
                    std::invalid_argument);
  auto invalid = source.Ref();
  invalid->color_range = AVCOL_RANGE_UNSPECIFIED;
  REQUIRE_THROWS_AS(converter.ToMat(invalid), std::invalid_argument);
  invalid->color_range = AVCOL_RANGE_MPEG;
  invalid->color_trc = AVCOL_TRC_SMPTE2084;
  REQUIRE_THROWS_AS(converter.ToMat(invalid), std::invalid_argument);
}

TEST_CASE(
    "RGA ImageConvter supports direct frames and imported BGR render targets",
    "[image-convter][rga]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  OpencvRgaConvter rga(device);
  mw::frame_convter::ImageConvter& converter = rga;
  mw::image::OpenClStream stream;
  auto source = UploadSample(device);
  auto direct = converter.Allocate(source, 320, 240);
  CHECK(direct->width == 320);
  CHECK(direct->pts == source->pts);
  auto input = converter.ToImage(source, stream);
  REQUIRE(input.backend() == converter.backend());
  auto target = converter.AllocateImage(320, 240);
  REQUIRE(AsUMat(input).u->currAllocator == AsUMat(target).u->currAllocator);
  REQUIRE(AsUMat(input).u != AsUMat(target).u);
  AsUMat(target).setTo(cv::Scalar(30, 72, 209));
  auto output = converter.ToFrame(target, source, stream);
  stream.Wait();
  CHECK(output->width == 320);
  CHECK(output->pts == source->pts);
  CheckSample(AsUMat(converter.ToImage(output, stream)));
  mw::image::CpuStream cpu;
  REQUIRE_THROWS_AS(converter.ToImage(source, cpu), std::invalid_argument);
  REQUIRE_THROWS_AS(
      converter.ToFrame(mw::image::WrapMat(cv::Mat(2, 2, CV_8UC3)), source,
                        stream),
      std::invalid_argument);
}

}  // namespace
