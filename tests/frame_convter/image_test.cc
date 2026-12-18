#include <catch2/catch_test_macros.hpp>
#include <limits>
#include <opencv2/core.hpp>
#include <stdexcept>

#include "mw/image/opencv.h"
#if MW_CONVTER_ENABLE_UMAT
#include <opencv2/core/ocl.hpp>
#endif

namespace {
using namespace mw::image;

TEST_CASE("Image accepts a compile-time allocator without retaining it",
          "[image][allocator]") {
  constexpr MatAllocator ImageAllocator{};
  Image image(1920, 1080, kU8C3, ImageAllocator);
  REQUIRE(image.backend() == ImageBackend::kMat);
  REQUIRE(image.width() == 1920);
  REQUIRE(image.height() == 1080);
  Image mask(image.size(), kU8C1, MatAllocator{});
  auto original = AsMat(mask);
  mask.Create(image.size(), kU8C1, ImageAllocator);
  CHECK(AsMat(mask).data == original.data);
  REQUIRE_THROWS_AS(mask.Create({0, 1}, kU8C1, ImageAllocator),
                    std::invalid_argument);
  CHECK(AsMat(mask).data == original.data);
  Image flow;
  flow.Create({64, 32}, kF32C2, ImageAllocator);
  CHECK(AsMat(flow).type() == CV_32FC2);
}

TEST_CASE("Image clone owns only the visible pixels", "[image][clone]") {
  REQUIRE(Image{}.Clone().empty());
  auto image = WrapMat(cv::Mat(8, 12, CV_8UC3, cv::Scalar(1, 2, 3)));
  auto roi = image.Roi({2, 3, 5, 4});
  auto copy = roi.Clone();
  CHECK(copy.backend() == ImageBackend::kMat);
  CHECK(copy.type() == kU8C3);
  CHECK(copy.width() == 5);
  CHECK(copy.height() == 4);
  CHECK(copy.offset() == 0);
  AsMat(roi).setTo(cv::Scalar::all(0));
  CHECK(AsMat(copy).at<cv::Vec3b>(3, 4)[2] == 3);
}

TEST_CASE("Image reuses matching buffers and preserves existing views",
          "[image]") {
  Image image;
  REQUIRE(image.empty());
  REQUIRE_THROWS_AS(image.type(), std::logic_error);
  MatAllocator::Create(image, {17, 8}, kU8C3);
  auto original = AsMat(image);
  MatAllocator::Create(image, {17, 8}, kU8C3);
  REQUIRE(AsMat(image).data == original.data);
  auto view = image.Roi({2, 1, 10, 6}).Roi({3, 1, 5, 4});
  CHECK(view.stride() == original.step[0]);
  CHECK(view.offset() == 2 * original.step[0] + 15);
  CHECK(view.width() == 5);
  CHECK(view.height() == 4);
  MatAllocator::Create(image, {17, 8}, kF32C2);
  CHECK(AsMat(image).type() == CV_32FC2);
  CHECK(image.type() == kF32C2);
  AsMat(view).setTo(cv::Scalar::all(19));
  CHECK(original.at<cv::Vec3b>(2, 5)[1] == 19);
  original.release();
  auto alias = view;
  view.Release();
  CHECK(AsMat(alias).at<cv::Vec3b>(0, 0)[1] == 19);
  CHECK(WrapMat(AsMat(alias)).offset() == alias.offset());
}

TEST_CASE("Image rejects invalid input without losing existing storage",
          "[image]") {
  auto image = MatAllocator::Allocate({10, 10}, kU8C1);
  REQUIRE_THROWS_AS(MatAllocator::Create(image, {-1, 1}, kU8C1),
                    std::invalid_argument);
  REQUIRE_THROWS_AS(MatAllocator::Create(image, {1, 1}, {ImageDepth::kU8, 0}),
                    std::invalid_argument);
  CHECK(image.width() == 10);
  REQUIRE_THROWS_AS(image.Roi({std::numeric_limits<int>::max(), 0, 2, 2}),
                    std::out_of_range);
  REQUIRE_THROWS_AS(image.Roi({0, 0, 1, 0}), std::out_of_range);
  unsigned char buffer[4]{};
  REQUIRE_THROWS_AS(WrapMat(cv::Mat(2, 2, CV_8UC1, buffer)),
                    std::invalid_argument);
}

#if MW_CONVTER_ENABLE_UMAT
TEST_CASE("Image clones ordinary UMat storage independently",
          "[image][clone][umat]") {
  auto image = WrapUMat(cv::UMat(32, 64, CV_8UC1, cv::Scalar(17)));
  auto copy = image.Clone();
  REQUIRE(copy.backend() == ImageBackend::kUMat);
  REQUIRE(AsUMat(copy).u != AsUMat(image).u);
  AsUMat(image).setTo(cv::Scalar(0));
  CHECK(AsUMat(copy).getMat(cv::ACCESS_READ).at<unsigned char>(0, 0) == 17);
}

TEST_CASE("Image allocates UMat and preserves OpenCL ROI storage",
          "[image][umat]") {
  constexpr UMatAllocator ImageAllocator{};
  Image image(64, 32, kU8C1, ImageAllocator);
  REQUIRE(image.backend() == ImageBackend::kUMat);
  REQUIRE_THROWS_AS(AsMat(image), std::invalid_argument);
  auto roi = image.Roi({3, 2, 16, 16});
  auto native = AsUMat(roi);
  CHECK(native.offset == roi.offset());
  CHECK(native.u == AsUMat(image).u);
  native.setTo(cv::Scalar(23));
  if (cv::ocl::useOpenCL()) {
    REQUIRE(native.handle(cv::ACCESS_READ) != nullptr);
  }
  image.Create({64, 32}, kU8C1, MatAllocator{});
  CHECK(image.backend() == ImageBackend::kMat);
  CHECK(AsUMat(roi).getMat(cv::ACCESS_READ).at<unsigned char>(0, 0) == 23);
}
#endif

#if MW_CONVTER_ENABLE_GPUMAT
TEST_CASE("Image allocates GpuMat and preserves pitched ROIs",
          "[image][cuda]") {
  if (cv::cuda::getCudaEnabledDeviceCount() <= 0)
    SKIP("CUDA device unavailable");
  constexpr GpuMatAllocator ImageAllocator{};
  Image image({61, 32}, kU8C1, ImageAllocator);
  REQUIRE(image.backend() == ImageBackend::kGpuMat);
  REQUIRE_THROWS_AS(AsMat(image), std::invalid_argument);
  auto roi = image.Roi({5, 1, 10, 8});
  image.Create(image.size(), kU8C1, ImageAllocator);
  CHECK(AsGpuMat(roi).data == AsGpuMat(image).data + image.stride() + 5);
  CHECK(roi.offset() == image.stride() + 5);
  image.Release();
  AsGpuMat(roi).setTo(cv::Scalar(77));
  cv::Mat result;
  AsGpuMat(roi).download(result);
  CHECK(result.at<unsigned char>(0, 0) == 77);
  auto copy = roi.Clone();
  REQUIRE(copy.backend() == ImageBackend::kGpuMat);
  AsGpuMat(roi).setTo(cv::Scalar(0));
  AsGpuMat(copy).download(result);
  CHECK(result.at<unsigned char>(7, 9) == 77);
}
#endif
}  // namespace
