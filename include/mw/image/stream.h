#ifndef MW_IMAGE_STREAM_H_
#define MW_IMAGE_STREAM_H_

#include "mw/image/image.h"

namespace mw::image {

// One caller-controlled execution queue. Keep submitted resources alive until
// Wait succeeds, including when a later submission throws. No implicit wait.
class MW_FRAME_CONVTER_API Stream {
 public:
  virtual ~Stream() = default;
  virtual ImageBackend backend() const noexcept = 0;
  virtual void Wait() = 0;
  Stream(const Stream&) = delete;
  Stream& operator=(const Stream&) = delete;

 protected:
  Stream() = default;
};

class MW_FRAME_CONVTER_API CpuStream final : public Stream {
 public:
  ImageBackend backend() const noexcept override { return ImageBackend::kMat; }
  void Wait() override {}
};

}  // namespace mw::image

#endif  // MW_IMAGE_STREAM_H_
