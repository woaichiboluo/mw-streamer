#include <cstdint>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <variant>

#include "image/native_frame.h"
#include "mw/image/opencv.h"
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}
#if MW_CONVTER_ENABLE_UMAT && MW_ENABLE_RKMPP
#include <libdrm/drm_fourcc.h>

extern "C" {
#include <libavutil/hwcontext_drm.h>
}
#endif

namespace mw::image {
namespace {
struct FrameView {
  std::shared_ptr<const streamer::ffmpeg::Frame> frame;
  int x, y, cols, rows;
  std::size_t step;

  FrameView(const streamer::ffmpeg::Frame& source, ImageRect roi)
      : frame(std::make_shared<const streamer::ffmpeg::Frame>(source)),
        x(roi.x),
        y(roi.y),
        cols(roi.width),
        rows(roi.height),
        step(static_cast<std::size_t>(
            std::abs(static_cast<std::int64_t>(source->linesize[0])))) {
#if MW_CONVTER_ENABLE_UMAT && MW_ENABLE_RKMPP
    if (source->format == AV_PIX_FMT_DRM_PRIME)
      step = static_cast<std::size_t>(
          reinterpret_cast<const AVDRMFrameDescriptor*>(source->data[0])
              ->layers[0]
              .planes[0]
              .pitch);
#endif
  }
  FrameView operator()(cv::Rect roi) const {
    auto view = *this;
    view.x += roi.x;
    view.y += roi.y;
    view.cols = roi.width;
    view.rows = roi.height;
    return view;
  }
  FrameView clone() const {
#if MW_CONVTER_ENABLE_UMAT && MW_ENABLE_RKMPP
    if ((*frame)->format == AV_PIX_FMT_DRM_PRIME)
      return FrameView(internal::CloneNativeFrame(*frame), {x, y, cols, rows});
#endif
    auto copy = frame->Ref();
    if (av_frame_make_writable(copy.get()) < 0)
      throw std::runtime_error("Native frame copy failed");
    return FrameView(copy, {x, y, cols, rows});
  }
};
std::size_t NativeOffset(const FrameView& view) {
#if MW_CONVTER_ENABLE_GPUMAT
  if ((*view.frame)->format == AV_PIX_FMT_CUDA) {
    const auto* ctx = reinterpret_cast<const AVHWFramesContext*>(
        (*view.frame)->hw_frames_ctx->data);
    return static_cast<std::size_t>(view.y) * view.step +
           static_cast<std::size_t>(view.x) *
               (ctx->sw_format == AV_PIX_FMT_P010LE ? 2 : 1);
  }
#endif
#if MW_CONVTER_ENABLE_UMAT && MW_ENABLE_RKMPP
  if ((*view.frame)->format == AV_PIX_FMT_DRM_PRIME) {
    const auto format =
        reinterpret_cast<const AVDRMFrameDescriptor*>((*view.frame)->data[0])
            ->layers[0]
            .format;
    const auto x = static_cast<std::size_t>(view.x);
    return static_cast<std::size_t>(view.y) * view.step +
           (format == DRM_FORMAT_NV12   ? x
            : format == DRM_FORMAT_P010 ? x * 2
                                        : x * 5 / 4);
  }
#endif
  const auto& frame = *view.frame;
  const auto* desc =
      av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
  const auto row = frame->linesize[0] < 0 ? frame->height - 1 - view.y : view.y;
  auto column = static_cast<std::size_t>(view.x) *
                static_cast<std::size_t>(desc->comp[0].step);
  if (desc->flags & AV_PIX_FMT_FLAG_BITSTREAM) column /= 8;
  return static_cast<std::size_t>(row) * view.step + column;
}
using Native = std::variant<FrameView,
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
  static const FrameView* View(const Image& image) noexcept {
    return image.storage_ ? std::get_if<FrameView>(&image.storage_->native)
                          : nullptr;
  }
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

bool IsNativeFrame(const Image& image) noexcept {
  return ImageAccess::View(image) != nullptr;
}
const streamer::ffmpeg::Frame& AsNativeFrame(const Image& image) {
  const auto* view = ImageAccess::View(image);
  if (!view) throw std::invalid_argument("Expected a native frame");
  return *view->frame;
}
ImageRect NativeFrameRoi(const Image& image) {
  const auto* view = ImageAccess::View(image);
  if (!view) throw std::invalid_argument("Expected a native frame");
  return {view->x, view->y, view->cols, view->rows};
}
Image internal::WrapNativeFrame(const streamer::ffmpeg::Frame& frame) {
  auto backend = ImageBackend::kMat;
  if (frame->format == AV_PIX_FMT_CUDA) backend = ImageBackend::kGpuMat;
  if (frame->format == AV_PIX_FMT_DRM_PRIME) backend = ImageBackend::kUMat;
  return ImageAccess::Wrap(
      FrameView(frame, {0, 0, frame->width, frame->height}), backend);
}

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
      [](const auto& mat) -> ImageType {
        if constexpr (std::is_same_v<std::decay_t<decltype(mat)>, FrameView>)
          throw std::logic_error("Native frames have no packed ImageType");
        else
          return ImageType{static_cast<ImageDepth>(mat.depth()),
                           mat.channels()};
      },
      storage_->native);
}
}  // namespace mw::image
