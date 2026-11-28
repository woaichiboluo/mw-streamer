#include "mw/streamer/ffmpeg/frame.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

#include "mw/streamer/ffmpeg/error.h"

namespace mw::streamer::ffmpeg {
namespace {

bool IsSei(const AVFrameSideData& side_data) {
  return side_data.type == AV_FRAME_DATA_SEI_UNREGISTERED &&
         side_data.size >= SeiUuid{}.size();
}

AVFrameSideData* FindSeiSideData(const AVFrame& frame, const SeiUuid& uuid) {
  for (int index = 0; index < frame.nb_side_data; ++index) {
    auto* side_data = frame.side_data[index];
    if (IsSei(*side_data) &&
        std::equal(uuid.begin(), uuid.end(), side_data->data)) {
      return side_data;
    }
  }
  return nullptr;
}

std::string_view SeiData(const AVFrameSideData& side_data) {
  constexpr auto uuid_size = SeiUuid{}.size();
  return {reinterpret_cast<const char*>(side_data.data + uuid_size),
          side_data.size - uuid_size};
}

}  // namespace

Frame::Frame() : frame_(av_frame_alloc()) {
  if (!frame_) {
    throw std::bad_alloc();
  }
}

Frame::Frame(AVFrame* frame) : frame_(frame) {
  if (!frame_) {
    throw std::invalid_argument("不能接管空 AVFrame");
  }
}

Frame::~Frame() { av_frame_free(&frame_); }

Frame::Frame(const Frame& other) : Frame() {
  if (!other.frame_) {
    throw std::logic_error("不能引用已移动的 Frame");
  }
  FfmpegException::throwIfError(av_frame_ref(frame_, other.frame_),
                                "引用 AVFrame");
}

Frame& Frame::operator=(const Frame& other) {
  if (this != &other) {
    Frame copy(other);
    std::swap(frame_, copy.frame_);
  }
  return *this;
}

Frame::Frame(Frame&& other) noexcept
    : frame_(std::exchange(other.frame_, nullptr)) {}

Frame& Frame::operator=(Frame&& other) noexcept {
  if (this != &other) {
    av_frame_free(&frame_);
    frame_ = std::exchange(other.frame_, nullptr);
  }
  return *this;
}

Frame Frame::Clone(const AVFrame& source) {
  auto* frame = av_frame_clone(&source);
  if (!frame) {
    throw std::bad_alloc();
  }
  return Frame(frame);
}

Frame Frame::Clone() const {
  if (!frame_) {
    throw std::logic_error("不能 Clone 已移动的 Frame");
  }
  return Clone(*frame_);
}

Frame Frame::Ref() const { return Frame(*this); }

void Frame::CopyPropertiesFrom(const Frame& source) {
  if (!frame_ || !source.frame_) {
    throw std::logic_error("不能复制已移动 Frame 的属性");
  }
  FfmpegException::throwIfError(av_frame_copy_props(frame_, source.frame_),
                                "复制 AVFrame 属性");
}

void Frame::ClearCrop() noexcept {
  if (!frame_) {
    return;
  }
  frame_->crop_top = 0;
  frame_->crop_bottom = 0;
  frame_->crop_left = 0;
  frame_->crop_right = 0;
}

std::vector<SeiView> Frame::GetSei() const {
  std::vector<SeiView> messages;
  if (!frame_) return messages;
  for (int index = 0; index < frame_->nb_side_data; ++index) {
    const auto& side_data = *frame_->side_data[index];
    if (!IsSei(side_data)) continue;
    SeiView& message = messages.emplace_back();
    std::copy_n(side_data.data, message.uuid.size(), message.uuid.begin());
    message.data = SeiData(side_data);
  }
  return messages;
}

std::optional<std::string_view> Frame::FindSei(const SeiUuid& uuid) const {
  if (!frame_) return std::nullopt;
  if (const auto* message = FindSeiSideData(*frame_, uuid)) {
    return SeiData(*message);
  }
  return std::nullopt;
}

void Frame::SetSei(const SeiUuid& uuid, std::string_view data) {
  if (!frame_) throw std::logic_error("不能设置已移动 Frame 的 SEI");
  if (data.size() > std::numeric_limits<std::size_t>::max() - uuid.size())
    throw std::length_error("SEI 数据长度溢出");
  const auto size = uuid.size() + data.size();
  auto* buffer = av_buffer_alloc(size);
  if (!buffer) throw std::bad_alloc();
  std::memcpy(buffer->data, uuid.data(), uuid.size());
  if (!data.empty()) {
    std::memcpy(buffer->data + uuid.size(), data.data(), data.size());
  }
  if (auto* message = FindSeiSideData(*frame_, uuid)) {
    av_buffer_unref(&message->buf);
    message->buf = buffer;
    message->data = buffer->data;
    message->size = buffer->size;
  } else if (!av_frame_new_side_data_from_buf(
                 frame_, AV_FRAME_DATA_SEI_UNREGISTERED, buffer)) {
    av_buffer_unref(&buffer);
    throw std::bad_alloc();
  }
}

const AVFrame* Frame::get() const noexcept { return frame_; }

AVFrame* Frame::get() noexcept { return frame_; }

const AVFrame* Frame::operator->() const noexcept { return frame_; }

AVFrame* Frame::operator->() noexcept { return frame_; }

void Frame::Unref() noexcept {
  if (frame_) {
    av_frame_unref(frame_);
  }
}

}  // namespace mw::streamer::ffmpeg
