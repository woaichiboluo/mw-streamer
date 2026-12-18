#include <limits>
#include <stdexcept>
#include <variant>

#include "mw/image/opencv.h"

namespace mw::image {
namespace {
using Native = std::variant<
#if MW_CONVTER_ENABLE_UMAT
    cv::UMat,
#endif
#if MW_CONVTER_ENABLE_GPUMAT
    cv::cuda::GpuMat,
#endif
    cv::Mat>;

int NativeType(ImageSize size, ImageType type) {
  const int depth = static_cast<int>(type.depth);
  if (size.width <= 0 || size.height <= 0 || depth < CV_8U || depth > CV_16F ||
      type.channels <= 0 || type.channels > CV_CN_MAX) {
    throw std::invalid_argument("Invalid image size or type");
  }
  const int code = CV_MAKETYPE(depth, type.channels);
  if (std::numeric_limits<std::size_t>::max() /
          static_cast<std::size_t>(size.width) /
          static_cast<std::size_t>(size.height) <
      static_cast<std::size_t>(CV_ELEM_SIZE(code))) {
    throw std::overflow_error("Image byte count overflow");
  }
  return code;
}

template <class T>
std::size_t NativeOffset(const T& mat) {
  return static_cast<std::size_t>(mat.data - mat.datastart);
}
#if MW_CONVTER_ENABLE_UMAT
std::size_t NativeOffset(const cv::UMat& mat) { return mat.offset; }
#endif
}  // namespace

struct Image::Storage {
  Native native;
  ImageBackend backend;
};

struct ImageAccess {
  template <class T>
  static Image Wrap(const T& mat, ImageBackend backend) {
    Image result;
    result.storage_ =
        std::make_shared<Image::Storage>(Image::Storage{mat, backend});
    return result;
  }

  template <class T>
  static T As(const Image& image) {
    if (image.storage_) {
      if (auto* mat = std::get_if<T>(&image.storage_->native)) return *mat;
    }
    throw std::invalid_argument("Empty image or incompatible backend");
  }
};

Image WrapMat(const cv::Mat& mat) {
  if (mat.empty()) return {};
  if (mat.dims != 2 || !mat.u)
    throw std::invalid_argument("Expected owned 2D Mat");
  return ImageAccess::Wrap(mat, ImageBackend::kMat);
}
cv::Mat AsMat(const Image& image) { return ImageAccess::As<cv::Mat>(image); }

#if MW_CONVTER_ENABLE_UMAT
Image WrapUMat(const cv::UMat& mat) {
  if (mat.empty()) return {};
  if (mat.dims != 2 || !mat.u)
    throw std::invalid_argument("Expected owned 2D UMat");
  return ImageAccess::Wrap(mat, ImageBackend::kUMat);
}
cv::UMat AsUMat(const Image& image) { return ImageAccess::As<cv::UMat>(image); }
#endif
#if MW_CONVTER_ENABLE_GPUMAT
Image WrapGpuMat(const cv::cuda::GpuMat& mat) {
  if (mat.empty()) return {};
  if (!mat.refcount) throw std::invalid_argument("Expected owned GpuMat");
  return ImageAccess::Wrap(mat, ImageBackend::kGpuMat);
}
cv::cuda::GpuMat AsGpuMat(const Image& image) {
  return ImageAccess::As<cv::cuda::GpuMat>(image);
}
#endif

template <>
Image MatAllocator::Allocate(ImageSize size, ImageType type) {
  return WrapMat(cv::Mat(size.height, size.width, NativeType(size, type)));
}
#if MW_CONVTER_ENABLE_UMAT
template <>
Image UMatAllocator::Allocate(ImageSize size, ImageType type) {
  return WrapUMat(cv::UMat(size.height, size.width, NativeType(size, type)));
}
#endif
#if MW_CONVTER_ENABLE_GPUMAT
template <>
Image GpuMatAllocator::Allocate(ImageSize size, ImageType type) {
  return WrapGpuMat(
      cv::cuda::GpuMat(size.height, size.width, NativeType(size, type)));
}
#endif

Image Image::Roi(ImageRect rect) const {
  if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 ||
      rect.x > width() - rect.width || rect.y > height() - rect.height)
    throw std::out_of_range("ROI outside image");
  const cv::Rect roi(rect.x, rect.y, rect.width, rect.height);
  return std::visit(
      [&](const auto& mat) { return ImageAccess::Wrap(mat(roi), backend()); },
      storage_->native);
}

Image Image::Clone() const {
  if (empty()) return {};
  return std::visit(
      [&](const auto& mat) {
        return ImageAccess::Wrap(mat.clone(), backend());
      },
      storage_->native);
}

ImageSize Image::size() const noexcept {
  if (empty()) return {};
  return std::visit(
      [](const auto& mat) { return ImageSize{mat.cols, mat.rows}; },
      storage_->native);
}
std::size_t Image::stride() const noexcept {
  if (empty()) return 0;
  return std::visit(
      [](const auto& mat) { return static_cast<std::size_t>(mat.step); },
      storage_->native);
}
std::size_t Image::offset() const noexcept {
  if (empty()) return 0;
  return std::visit([](const auto& mat) { return NativeOffset(mat); },
                    storage_->native);
}
ImageBackend Image::backend() const {
  if (empty()) throw std::logic_error("Empty image has no backend");
  return storage_->backend;
}
ImageType Image::type() const {
  if (empty()) throw std::logic_error("Empty image has no type");
  return std::visit(
      [](const auto& mat) {
        return ImageType{static_cast<ImageDepth>(mat.depth()), mat.channels()};
      },
      storage_->native);
}
}  // namespace mw::image
