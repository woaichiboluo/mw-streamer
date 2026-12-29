#ifndef MW_IMAGE_IMAGE_H_
#define MW_IMAGE_IMAGE_H_

#include <cstddef>
#include <memory>

#include "mw/export.h"

namespace mw::image {

enum class ImageBackend { kMat, kUMat, kGpuMat };
enum class ImageDepth { kU8, kS8, kU16, kS16, kS32, kF32, kF64, kF16 };
struct ImageType {
  ImageDepth depth;
  int channels;
};
constexpr bool operator==(ImageType a, ImageType b) noexcept {
  return a.depth == b.depth && a.channels == b.channels;
}
constexpr bool operator!=(ImageType a, ImageType b) noexcept {
  return !(a == b);
}
inline constexpr ImageType kU8C1{ImageDepth::kU8, 1};
inline constexpr ImageType kU8C3{ImageDepth::kU8, 3};
inline constexpr ImageType kF32C2{ImageDepth::kF32, 2};

struct ImageSize {
  int width;
  int height;
};
struct ImageRect {
  int x;
  int y;
  int width;
  int height;
};

// Copies and ROIs share pixels without copy-on-write. Synchronize writes and
// bind the appropriate device/context on each thread before native operations.
class MW_FRAME_CONVTER_API Image final {
 public:
  Image() noexcept = default;

  // The allocator is used only for this call. Image never stores it.
  template <typename Allocator>
  Image(int width, int height, ImageType type, const Allocator& allocator)
      : Image(ImageSize{width, height}, type, allocator) {}

  template <typename Allocator>
  Image(ImageSize size, ImageType type, const Allocator& allocator)
      : Image(allocator.Allocate(size, type)) {}

  template <typename Allocator>
  void Create(ImageSize size, ImageType type, const Allocator& allocator) {
    allocator.Create(*this, size, type);
  }

  void Release() noexcept { storage_.reset(); }
  Image Roi(ImageRect rect) const;
  // Deep-copy the pixels using the source backend. Empty stays
  // empty. DMA-BUFs may be mapped for CPU access. Native views retain
  // chroma alignment by cloning all full planes and preserving the ROI.
  Image Clone() const;

  bool empty() const noexcept { return !storage_; }
  ImageSize size() const noexcept;
  int width() const noexcept { return size().width; }
  int height() const noexcept { return size().height; }
  // Native frames use the absolute first-plane stride and byte offset from
  // its lowest row address. Use NativeFrameRoi for exact pixel coordinates
  // and AsNativeFrame for signed per-plane strides.
  std::size_t stride() const noexcept;
  std::size_t offset() const noexcept;
  // An empty image has no backend or type. These queries throw logic_error.
  ImageBackend backend() const;
  // Native frames have no single ImageType and throw logic_error.
  ImageType type() const;

 private:
  friend struct ImageAccess;
  struct Storage;
  std::shared_ptr<const Storage> storage_;
};

// Native frames are read-only and cannot be reused as Mat storage.
MW_FRAME_CONVTER_API bool IsNativeFrame(const Image& image) noexcept;

// Compile-time choice of storage, independent of other callers. Create
// reuses matching storage (including a shared ROI) without detaching it.
template <ImageBackend Backend>
struct ImageAllocator {
  static_assert(
#if MW_CONVTER_ENABLE_UMAT
      Backend == ImageBackend::kUMat ||
#endif
#if MW_CONVTER_ENABLE_GPUMAT
          Backend == ImageBackend::kGpuMat ||
#endif
          Backend == ImageBackend::kMat,
      "Image backend is not enabled");
  static Image Allocate(ImageSize size, ImageType type);
  static void Create(Image& image, ImageSize size, ImageType type) {
    if (!image.empty() && image.backend() == Backend && !IsNativeFrame(image) &&
        image.type() == type && image.width() == size.width &&
        image.height() == size.height)
      return;
    image = Allocate(size, type);
  }
};

using MatAllocator = ImageAllocator<ImageBackend::kMat>;
template <>
MW_FRAME_CONVTER_API Image MatAllocator::Allocate(ImageSize size,
                                                  ImageType type);
#if MW_CONVTER_ENABLE_UMAT
using UMatAllocator = ImageAllocator<ImageBackend::kUMat>;
template <>
MW_FRAME_CONVTER_API Image UMatAllocator::Allocate(ImageSize size,
                                                   ImageType type);
#endif
#if MW_CONVTER_ENABLE_GPUMAT
using GpuMatAllocator = ImageAllocator<ImageBackend::kGpuMat>;
template <>
MW_FRAME_CONVTER_API Image GpuMatAllocator::Allocate(ImageSize size,
                                                     ImageType type);
#endif

}  // namespace mw::image
#endif  // MW_IMAGE_IMAGE_H_
