#include <cmath>
#include <stdexcept>
#include <type_traits>

#include "mw/frame_convter.h"

#if !defined(MW_CONVTER_ENABLE_GPUMAT) || !defined(MW_CONVTER_ENABLE_UMAT) || \
    !defined(MW_ENABLE_RKMPP)
#error "Missing installed frame conversion feature definitions"
#endif

int main() {
  namespace ffmpeg = mw::streamer::ffmpeg;
  using mw::frame_convter::OpencvCpuConvter;
  ffmpeg::Frame reference;
  reference->format = AV_PIX_FMT_YUV420P;
  reference->colorspace = AVCOL_SPC_BT709;
  reference->color_range = AVCOL_RANGE_MPEG;
  reference->pts = 42;
  const cv::Mat image(48, 64, CV_8UC3, cv::Scalar(40, 120, 200));
  const auto frame = OpencvCpuConvter::ToFrame(image, reference);
  const auto restored = OpencvCpuConvter::ToMat(frame);
  OpencvCpuConvter cpu_converter;
  mw::frame_convter::ImageConvter& converter = cpu_converter;
  mw::image::CpuStream cpu_stream;
  mw::image::Stream& stream = cpu_stream;
  const mw::image::Image pixels = converter.ToImage(frame, stream);
  if (pixels.backend() != converter.backend() ||
      mw::image::AsNativeFrame(pixels)->data[0] != frame->data[0] ||
      mw::image::AsMat(converter.ToBgrImage(frame, stream)).size() !=
          image.size())
    return 1;
  const auto output = converter.ToFrame(pixels, reference, stream);
  stream.Wait();
  if (output->pts != reference->pts) return 1;
#if MW_CONVTER_ENABLE_UMAT
  static_assert(std::is_base_of_v<mw::image::Stream, mw::image::OpenClStream>);
  const auto umat = OpencvCpuConvter::ToUMat(frame);
  if (OpencvCpuConvter::ToFrame(umat, reference)->pts != 42) return 1;
#if MW_ENABLE_RKMPP
  auto volatile to_mat = &mw::frame_convter::RockchipConvter::ToMat;
  if (to_mat == nullptr) return 1;
#endif
#endif
#if MW_CONVTER_ENABLE_GPUMAT
  static_assert(std::is_base_of_v<mw::image::Stream, mw::image::CudaStream>);
  auto volatile allocate = &mw::frame_convter::OpencvCudaConvter::allocate;
  if (allocate == nullptr) return 1;
  // Resolve the instance API and its static dependencies without requiring a
  // GPU. A CPU device must be rejected before initializing CUDA.
  ffmpeg::HwDeviceContext cpu(ffmpeg::HwDeviceType::kCpu);
  try {
    mw::frame_convter::OpencvCudaConvter cuda_converter(cpu);
    return 1;
  } catch (const std::invalid_argument&) {
  }
#endif
  if (frame->pts != 42 || frame->width != 64 || frame->height != 48) return 1;
  const auto pixel = restored.at<cv::Vec3b>(0, 0);
  return std::abs(static_cast<int>(pixel[0]) - 40) <= 4 &&
                 std::abs(static_cast<int>(pixel[1]) - 120) <= 4 &&
                 std::abs(static_cast<int>(pixel[2]) - 200) <= 4
             ? 0
             : 1;
}
