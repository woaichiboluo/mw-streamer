#include "mw/frame_convter/rockchip_convter.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstdint>
#include <opencv2/core.hpp>
#include <opencv2/core/ocl.hpp>
#include <stdexcept>
#include <vector>

#include "mw/frame_convter/opencv_cpu_convter.h"
#include "mw/image/native_frame.h"
#include "mw/image/opencv.h"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/intreadwrite.h>
}

#include "mw/streamer/ffmpeg/frame.h"
#include "mw/streamer/ffmpeg/hw_device_context.h"

namespace {

using mw::frame_convter::RockchipConvter;
namespace ffmpeg = mw::streamer::ffmpeg;

ffmpeg::Frame AllocateFrame(ffmpeg::HwDeviceContext& device,
                            AVPixelFormat format, int width, int height) {
  ffmpeg::Frame reference;
  reference->hw_frames_ctx = av_hwframe_ctx_alloc(device.get());
  REQUIRE(reference->hw_frames_ctx != nullptr);
  auto* pool =
      reinterpret_cast<AVHWFramesContext*>(reference->hw_frames_ctx->data);
  pool->format = AV_PIX_FMT_DRM_PRIME;
  pool->sw_format = format;
  pool->width = width;
  pool->height = height;
  REQUIRE(av_hwframe_ctx_init(reference->hw_frames_ctx) == 0);
  ffmpeg::Frame frame;
  REQUIRE(av_hwframe_get_buffer(reference->hw_frames_ctx, frame.get(), 0) == 0);
  return frame;
}

ffmpeg::Frame UploadSample(ffmpeg::HwDeviceContext& device, int luma = 100,
                           int width = 640, int height = 480,
                           int bright_rows = 0) {
  ffmpeg::Frame cpu;
  cpu->format = AV_PIX_FMT_NV12;
  cpu->width = width;
  cpu->height = height;
  REQUIRE(av_frame_get_buffer(cpu.get(), 64) == 0);
  for (int y = 0; y < cpu->height; ++y) {
    std::fill_n(cpu->data[0] + y * cpu->linesize[0], cpu->width,
                y < bright_rows ? 160 : luma);
  }
  for (int y = 0; y < cpu->height / 2; ++y) {
    auto* uv = cpu->data[1] + y * cpu->linesize[1];
    for (int x = 0; x < cpu->width; x += 2) {
      uv[x] = 96;
      uv[x + 1] = 190;
    }
  }

  auto frame = AllocateFrame(device, AV_PIX_FMT_NV12, width, height);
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

TEST_CASE("Wide NV12 frames preserve both bands and their shared boundary",
          "[image][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
  for (const int width : {5800, 7680}) {
    CAPTURE(width);
    auto frame = UploadSample(device, 100, width, 1082, 540);
    const auto image = converter.ToMat(frame);
    const auto pixels = image.getMat(cv::ACCESS_READ);
    for (int y : {0, 539, 540, 541, 1081}) {
      for (int x : {0, width / 2, width - 1}) {
        CAPTURE(x, y);
        const auto bgr = pixels.at<cv::Vec3b>(y, x);
        CHECK(std::abs(bgr[1] - (y < 540 ? 142 : 72)) <= 4);
      }
    }
  }
}

TEST_CASE("Image retains OpenCL output and passes it back without remapping",
          "[image][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
  const auto source = UploadSample(device);
  auto image = mw::image::WrapUMat(converter.ToMat(source));
  auto roi = image.Roi({64, 32, 160, 120});
  REQUIRE(AsUMat(roi).u == AsUMat(image).u);
  auto output = converter.ToFrame(AsUMat(image), source);
  CHECK(output->pts == source->pts);
  image.Release();
  CheckSample(AsUMat(roi));
}

TEST_CASE("Image clone survives recycling the OpenCL source",
          "[image][clone][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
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

TEST_CASE("OpenCL retains BGR pixels in a UMat ROI after releasing its parent",
          "[frame_convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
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

TEST_CASE("OpenCL recycles imports only after the last image and CPU view",
          "[frame_convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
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

TEST_CASE("OpenCL leaves retained frames intact beyond cache capacity",
          "[frame_convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  const auto source = UploadSample(device);
  std::vector<cv::UMat> pending;
  {
    RockchipConvter converter(device);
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

TEST_CASE("OpenCL reads see alternating OpenCL frames after reuse",
          "[frame_convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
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

TEST_CASE("OpenCL converts edited native BGR storage back to NV12",
          "[frame_convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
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

TEST_CASE("BT709 NV12 averages chroma across each pitched BGR block",
          "[frame-convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
  auto source = UploadSample(device);
  cv::UMat storage(250, 352, CV_8UC3, cv::Scalar::all(0));
  auto image = storage(cv::Rect(3, 5, 320, 240));
  image(cv::Rect(319, 239, 1, 1)).setTo(cv::Scalar(0, 0, 255));
  auto output = converter.ToFrame(image, source);
  ffmpeg::Frame cpu;
  REQUIRE(av_hwframe_transfer_data(cpu.get(), output.get(), 0) == 0);
  const auto* y = cpu->data[0] + 239 * cpu->linesize[0];
  const auto* uv = cpu->data[1] + 119 * cpu->linesize[1];
  CHECK(y[318] == 16);
  CHECK(y[319] == 63);
  CHECK(uv[316] == 128);
  CHECK(uv[317] == 128);
  CHECK(uv[318] == 122);
  CHECK(uv[319] == 156);
}

TEST_CASE("OpenCL accepts independent BGR UMat storage and pitched ROIs",
          "[frame-convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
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
  SECTION("OpenCL ROI") {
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

TEST_CASE(
    "OpenCL shared images retain mapped storage beyond converter lifetime",
    "[frame-convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  const auto source = UploadSample(device);
  cv::UMat image;
  {
    RockchipConvter converter(device);
    image = converter.ToMat(source);
  }
  CheckSample(image);
  {
    auto mapped = image.getMat(cv::ACCESS_WRITE);
    mapped.setTo(cv::Scalar(255, 0, 0));
  }
  RockchipConvter converter(device);
  const auto restored = converter.ToMat(converter.ToFrame(image, source));
  const auto cpu = mw::frame_convter::OpencvCpuConvter::ToMat(restored);
  CHECK(cpu.at<cv::Vec3b>(240, 320)[0] >= 250);
  CHECK(cpu.at<cv::Vec3b>(240, 320)[2] <= 5);
}

// NV15 packs each four components into five bytes, least significant bit
// first. Only the visible samples of the final partial group are accessed.
void WriteSample(std::uint8_t* row, AVPixelFormat format, int x, int value) {
  if (format == AV_PIX_FMT_NV12) {
    row[x] = static_cast<std::uint8_t>(value);
  } else if (format == AV_PIX_FMT_P010LE) {
    AV_WL16(row + 2 * x, static_cast<std::uint16_t>(value << 6));
  } else {
    auto* data = row + x * 10 / 8;
    const int shift = x * 10 % 8;
    const int old = AV_RL16(data);
    AV_WL16(data, static_cast<std::uint16_t>((old & ~(1023 << shift)) |
                                             (value << shift)));
  }
}

int ReadSample(const std::uint8_t* row, AVPixelFormat format, int x) {
  if (format == AV_PIX_FMT_NV12) return row[x];
  if (format == AV_PIX_FMT_P010LE) {
    const int value = AV_RL16(row + 2 * x);
    CHECK((value & 63) == 0);
    return value >> 6;
  }
  return (AV_RL16(row + x * 10 / 8) >> (x * 10 % 8)) & 1023;
}

TEST_CASE("OpenCL converts SDR matrices and ranges in both directions",
          "[frame-convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
  // Reference vectors use BT.709 or BT.601 coefficients. Decode YUV
  // (100,96,190) or (401,383,759), independently encode BGR (83,156,241).
  struct Sample {
    AVColorSpace matrix;
    AVColorRange range;
    cv::Vec3i bgr8, bgr10, yuv8, yuv10;
  };
  const Sample samples[] = {
      {AVCOL_SPC_BT709,
       AVCOL_RANGE_MPEG,
       {30, 72, 209},
       {30, 72, 209},
       {161, 87, 168},
       {644, 350, 673}},
      {AVCOL_SPC_BT709,
       AVCOL_RANGE_JPEG,
       {41, 77, 198},
       {40, 77, 197},
       {169, 82, 174},
       {677, 327, 696}},
      {AVCOL_SPC_SMPTE170M,
       AVCOL_RANGE_MPEG,
       {33, 60, 197},
       {33, 61, 197},
       {165, 83, 171},
       {659, 333, 682}},
      {AVCOL_SPC_BT470BG,
       AVCOL_RANGE_JPEG,
       {43, 67, 187},
       {43, 67, 186},
       {173, 77, 176},
       {694, 308, 706}},
  };
  constexpr int width = 642, height = 242;
  cv::UMat storage(height + 6, width + 14, CV_8UC3, cv::Scalar::all(0));
  auto roi = storage(cv::Rect(3, 5, width, height));
  roi.setTo(cv::Scalar(83, 156, 241));
  roi(cv::Rect(0, 0, 2, 2)).setTo(cv::Scalar::all(0));
  roi(cv::Rect(2, 0, 2, 2)).setTo(cv::Scalar::all(255));
  for (const auto format :
       {AV_PIX_FMT_NV12, AV_PIX_FMT_NV15, AV_PIX_FMT_P010LE}) {
    CAPTURE(format);
    const bool ten = format != AV_PIX_FMT_NV12;
    auto source = AllocateFrame(device, format, width, height);
    source->pts = 3456;
    {
      ffmpeg::Frame mapped;
      REQUIRE(av_hwframe_map(mapped.get(), source.get(),
                             AV_HWFRAME_MAP_DIRECT | AV_HWFRAME_MAP_WRITE) ==
              0);
      for (int plane : {0, 1}) {
        for (int y = 0; y < (height >> plane); ++y) {
          auto* row = mapped->data[plane] + y * mapped->linesize[plane];
          std::fill_n(row, mapped->linesize[plane], 0);
          for (int x = 0; x < width; ++x) {
            const int sample =
                plane == 0 ? (ten ? 401 : 100)
                           : (x % 2 ? (ten ? 759 : 190) : (ten ? 383 : 96));
            WriteSample(row, format, x, sample);
          }
        }
      }
    }
    for (const auto& sample : samples) {
      CAPTURE(sample.matrix, sample.range);
      source->colorspace = sample.matrix;
      source->color_range = sample.range;
      mw::image::OpenClStream stream;
      const auto native = converter.ToImage(source, stream);
      CHECK(converter.ToFrame(native, source, stream)->data[0] ==
            source->data[0]);
      const auto image = converter.ToMat(source);
      const auto pixels = image.getMat(cv::ACCESS_READ);
      const auto& expected = ten ? sample.bgr10 : sample.bgr8;
      for (int x : {0, 1, 2, 3, width - 2, width - 1}) {
        const auto pixel = pixels.at<cv::Vec3b>(height - 1, x);
        for (int i = 0; i < 3; ++i)
          CHECK(std::abs(pixel[i] - expected[i]) <= 1);
      }
      const auto output = converter.ToFrame(roi, source);
      CHECK(output->colorspace == sample.matrix);
      CHECK(output->color_range == sample.range);
      CHECK(output->pts == source->pts);
      ffmpeg::Frame mapped;
      REQUIRE(av_hwframe_map(mapped.get(), output.get(),
                             AV_HWFRAME_MAP_DIRECT | AV_HWFRAME_MAP_READ) == 0);
      REQUIRE(mapped->format == format);
      const bool full = sample.range == AVCOL_RANGE_JPEG;
      CHECK(ReadSample(mapped->data[0], format, 0) ==
            (full ? 0 : (ten ? 64 : 16)));
      CHECK(ReadSample(mapped->data[0], format, 2) ==
            (full ? (ten ? 1023 : 255) : (ten ? 940 : 235)));
      for (int x = 0; x < 4; ++x)
        CHECK(ReadSample(mapped->data[1], format, x) == (ten ? 512 : 128));
      const auto& yuv = ten ? sample.yuv10 : sample.yuv8;
      for (int plane : {0, 1}) {
        const auto* row = mapped->data[plane] +
                          ((height >> plane) - 1) * mapped->linesize[plane];
        for (int x : {0, 1, 2, 3, width - 2, width - 1}) {
          const auto index = plane == 0 ? 0 : 1 + x % 2;
          CHECK(std::abs(ReadSample(row, format, x) - yuv[index]) <= 1);
        }
      }
    }
  }
}

TEST_CASE("OpenCL allocates NV12 surfaces and rejects invalid inputs",
          "[frame_convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter converter(device);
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
    "OpenCL ImageConvter supports direct frames and imported BGR render "
    "targets",
    "[image-convter][rockchip]") {
  ffmpeg::HwDeviceContext device(ffmpeg::HwDeviceType::kRkmpp);
  RockchipConvter rockchip(device);
  mw::frame_convter::ImageConvter& converter = rockchip;
  mw::image::OpenClStream stream;
  auto source = UploadSample(device);
  auto direct = converter.Allocate(source, 320, 240);
  CHECK(direct->width == 320);
  CHECK(direct->pts == source->pts);
  auto native = converter.ToImage(source, stream);
  REQUIRE(IsNativeFrame(native));
  CHECK(AsNativeFrame(native)->data[0] == source->data[0]);
  CHECK_THROWS_AS(AsUMat(native), std::invalid_argument);
  CHECK_THROWS_AS(native.type(), std::logic_error);
  auto roi = native.Roi({11, 17, 110, 130}).Roi({2, 6, 51, 97});
  CHECK(NativeFrameRoi(roi).x == 13);
  CHECK(NativeFrameRoi(roi).y == 23);
  CHECK(roi.offset() == 23 * native.stride() + 13);
  CHECK_THROWS_AS(converter.ToFrame(roi, source, stream),
                  std::invalid_argument);
  auto clone = roi.Clone();
  CHECK(AsNativeFrame(clone)->data[0] != source->data[0]);
  CHECK(NativeFrameRoi(clone).y == 23);
  CheckSample(rockchip.ToMat(AsNativeFrame(clone)));
  auto reference = source.Ref();
  reference->pts = 9876;
  auto retained = converter.ToFrame(native, reference, stream);
  CHECK(retained->pts == source->pts);
  CHECK(retained->data[0] == source->data[0]);
  auto input = converter.ToBgrImage(source, stream);
  REQUIRE_FALSE(IsNativeFrame(input));
  REQUIRE(input.backend() == converter.backend());
  auto target = converter.AllocateImage(320, 240);
  REQUIRE(AsUMat(input).u->currAllocator == AsUMat(target).u->currAllocator);
  REQUIRE(AsUMat(input).u != AsUMat(target).u);
  AsUMat(target).setTo(cv::Scalar(30, 72, 209));
  auto output = converter.ToFrame(target, source, stream);
  stream.Wait();
  CHECK(output->width == 320);
  CHECK(output->pts == source->pts);
  CheckSample(AsUMat(converter.ToBgrImage(output, stream)));
  mw::image::CpuStream cpu;
  REQUIRE_THROWS_AS(converter.ToImage(source, cpu), std::invalid_argument);
  source.Unref();
  retained.Unref();
  reference.Unref();
  native.Release();
  CheckSample(rockchip.ToMat(AsNativeFrame(roi)));
  REQUIRE_THROWS_AS(
      converter.ToFrame(mw::image::WrapMat(cv::Mat(2, 2, CV_8UC3)), output,
                        stream),
      std::invalid_argument);
}

}  // namespace
