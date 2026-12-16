#include <catch2/catch_test_macros.hpp>
#include <opencv2/core.hpp>
#include <stdexcept>

#include "mw/frame_convter/opencv_cpu_convter.h"

namespace {

using mw::frame_convter::OpencvCpuConvter;
namespace ffmpeg = mw::streamer::ffmpeg;

TEST_CASE("Mat and UMat conversions copy only the BGR ROI into owned storage",
          "[frame-convter][cpu][umat]") {
  cv::Mat storage(16, 32, CV_8UC3, cv::Scalar(0, 0, 0));
  const auto image = storage(cv::Rect(3, 2, 24, 12));
  const cv::Rect region(2, 1, 18, 10);
  image(region).setTo(cv::Scalar(17, 80, 220));
  const auto expected = image(region).clone();
  auto buffer = OpencvCpuConvter::ToUMat(image);
  storage.setTo(cv::Scalar::all(0));
  const auto roi = buffer(region);
  REQUIRE_FALSE(roi.isContinuous());
  const auto copy = OpencvCpuConvter::ToMat(roi);

  ffmpeg::Frame reference;
  reference->format = AV_PIX_FMT_RGB24;
  reference->colorspace = AVCOL_SPC_RGB;
  reference->color_range = AVCOL_RANGE_JPEG;
  reference->pts = 12345;
  reference->crop_left = 2;
  auto frame = OpencvCpuConvter::ToFrame(roi, reference);
  buffer.setTo(cv::Scalar::all(0));
  REQUIRE(cv::norm(copy, expected, cv::NORM_INF) == 0);
  REQUIRE(frame->width == region.width);
  REQUIRE(frame->height == region.height);
  REQUIRE(frame->pts == reference->pts);
  REQUIRE(frame->crop_left == 0);
  REQUIRE(frame->data[0][0] == 220);
  REQUIRE(frame->data[0][2] == 17);

  const auto converted = OpencvCpuConvter::ToUMat(frame);
  frame.Unref();
  REQUIRE(converted.type() == CV_8UC3);
  REQUIRE(cv::norm(converted.getMat(cv::ACCESS_READ), expected, cv::NORM_INF) ==
          0);
}

TEST_CASE("UMat conversions reject empty or non-BGR images",
          "[frame-convter][cpu][umat]") {
  ffmpeg::Frame reference;
  reference->format = AV_PIX_FMT_BGR24;
  REQUIRE_THROWS_AS(OpencvCpuConvter::ToUMat(cv::Mat{}), std::invalid_argument);
  REQUIRE_THROWS_AS(OpencvCpuConvter::ToUMat(cv::Mat(2, 4, CV_8UC4)),
                    std::invalid_argument);
  REQUIRE_THROWS_AS(OpencvCpuConvter::ToMat(cv::UMat{}), std::invalid_argument);
  const cv::UMat gray(2, 4, CV_8UC1);
  REQUIRE_THROWS_AS(OpencvCpuConvter::ToMat(gray), std::invalid_argument);
  REQUIRE_THROWS_AS(OpencvCpuConvter::ToFrame(gray, reference),
                    std::invalid_argument);
}

}  // namespace
