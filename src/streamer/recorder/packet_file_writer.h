#ifndef MW_SRC_STREAMER_RECORDER_PACKET_FILE_WRITER_H_
#define MW_SRC_STREAMER_RECORDER_PACKET_FILE_WRITER_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
}

#include "mw/streamer/ffmpeg/av_dictionary.h"
#include "mw/streamer/ffmpeg/error.h"
#include "mw/streamer/ffmpeg/packet.h"
#include "mw/streamer/ffmpeg/stream_info.h"
#include "mw/streamer/recorder/recorder.h"

namespace mw::streamer::internal {

using ffmpeg::FfmpegException;

struct FormatDeleter {
  void operator()(AVFormatContext* context) const noexcept {
    if (context->pb) avio_closep(&context->pb);
    avformat_free_context(context);
  }
};

struct BitstreamFilterDeleter {
  void operator()(AVBSFContext* context) const noexcept {
    av_bsf_free(&context);
  }
};

// The caller serializes file access and retains streams for this lifetime.
class PacketFileWriter final {
 public:
  PacketFileWriter(const std::vector<ffmpeg::StreamInfo>& streams,
                   const std::string& path, bool normalize_timestamps = true,
                   const std::map<std::string, std::string>& hls_metadata = {})
      : streams_(streams), normalize_timestamps_(normalize_timestamps) {
    const auto local_path = std::filesystem::u8path(path);
    const bool hls = local_path.extension() == ".m3u8";
    // Force the local file protocol even for names that contain a colon.
    const auto file_url = "file:" + path;
    const auto output_url =
        hls ? "file:" + std::filesystem::absolute(local_path).generic_u8string()
            : file_url;
    AVFormatContext* raw = nullptr;
    const int result = avformat_alloc_output_context2(
        &raw, nullptr, hls ? "hls" : "mp4", output_url.c_str());
    context_.reset(raw);
    FfmpegException::throwIfError(result, "创建录像封装上下文");
    if (!context_) throw std::bad_alloc();
    for (const auto& info : streams_) {
      auto* stream = avformat_new_stream(context_.get(), nullptr);
      if (!stream) throw std::bad_alloc();
      FfmpegException::throwIfError(
          avcodec_parameters_copy(stream->codecpar,
                                  info.codec_parameters.get()),
          "复制录像轨道参数");
      stream->codecpar->codec_tag = 0;
      if (hls && stream->codecpar->codec_id == AV_CODEC_ID_HEVC) {
        stream->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
      }
      stream->time_base = info.time_base;
      stream->avg_frame_rate = info.frame_rate;
      stream->sample_aspect_ratio = info.sample_aspect_ratio;
    }
    ffmpeg::AvDictionary options;
    if (hls) {
      // The recorder already subtracts the presentation origin. In particular,
      // a negative first video DTS due to B frames must not shift it again.
      context_->avoid_negative_ts = AVFMT_AVOID_NEG_TS_DISABLED;
      for (const auto& [key, value] : hls_metadata) {
        FfmpegException::throwIfError(
            av_dict_set(&context_->metadata, key.c_str(), value.c_str(), 0),
            "设置 HLS 初始化元数据");
      }
      options.Set("hls_playlist_type", hls_metadata.empty() ? "vod" : "event");
      options.Set("hls_segment_type", "fmp4");
      options.Set("hls_time", "5");
      options.Set("hls_segment_options",
                  hls_metadata.empty()
                      ? "movflags=+delay_moov:movie_timescale=1000000"
                      : "movflags=+delay_moov+use_metadata_tags:movie_"
                        "timescale=1000000");
      options.Set("hls_fmp4_init_filename",
                  local_path.stem().u8string() + "_init.mp4");
      auto segment = output_url.substr(0, output_url.size() - 5);
      for (std::size_t pos = 0;
           (pos = segment.find('%', pos)) != std::string::npos; pos += 2) {
        segment.insert(pos, 1, '%');
      }
      options.Set("hls_segment_filename", segment + "_%05d.m4s");
    } else {
      FfmpegException::throwIfError(
          avio_open(&context_->pb, file_url.c_str(), AVIO_FLAG_WRITE),
          "打开录像文件");
      // Delay moov so edit lists can represent audio padding and reorder delay.
      options.Set("movflags", "frag_keyframe+delay_moov+default_base_moof");
      options.Set("movie_timescale", "1000000");
      options.Set("frag_duration", "1000000");
    }
    FfmpegException::throwIfError(
        avformat_write_header(context_.get(), options.address()),
        "写入录像文件头");
    CheckIo();
  }

  PacketFileWriter(const PacketFileWriter&) = delete;
  PacketFileWriter& operator=(const PacketFileWriter&) = delete;

  // Use the first source packet even if transcoding delays its output.
  void SetOriginFrom(const AVPacket& packet, const ffmpeg::StreamInfo& stream) {
    if (!normalize_timestamps_ || origin_) return;
    origin_ = packet.pts != AV_NOPTS_VALUE ? packet.pts : packet.dts;
    origin_base_ = stream.time_base;
    // Padding is decoded but not presented. Keep it before presentation zero.
    const auto* codec = stream.codec_parameters.get();
    std::size_t size = 0;
    const auto* skip =
        av_packet_get_side_data(&packet, AV_PKT_DATA_SKIP_SAMPLES, &size);
    if (skip && size >= 4 && codec->sample_rate > 0) {
      *origin_ +=
          av_rescale_q(AV_RL32(skip), {1, codec->sample_rate}, origin_base_);
    }
  }

  std::optional<RecorderTimestampMapping> timestamp_mapping() const {
    if (!origin_ || !wrote_packet_) return std::nullopt;
    RecorderTimestampMapping mapping{*origin_, origin_base_, {}};
    mapping.tracks.reserve(streams_.size());
    for (std::size_t index = 0; index < streams_.size(); ++index) {
      const auto& input = streams_[index];
      const auto* file = context_->streams[index];
      mapping.tracks.push_back(
          {input.stream_index, file->index, input.time_base, file->time_base});
    }
    return mapping;
  }

  void Write(ffmpeg::Packet packet) {
    const auto found =
        std::find_if(streams_.begin(), streams_.end(), [&](const auto& info) {
          return info.stream_index == packet->stream_index;
        });
    if (found == streams_.end())
      throw std::invalid_argument("录像编码包的轨道索引无效");
    const auto index = static_cast<std::size_t>(found - streams_.begin());
    const auto& info = streams_[index];
    // Match the MP4 muxer's detection: only ADTS needs aac_adtstoasc. Raw AAC
    // can be copied even when its input track has no AudioSpecificConfig.
    if (info.codec_parameters.get()->codec_id == AV_CODEC_ID_AAC &&
        packet->size > 2 && (AV_RB16(packet->data) & 0xfff0) == 0xfff0) {
      if (!audio_filter_) {
        const auto* filter = av_bsf_get_by_name("aac_adtstoasc");
        if (!filter)
          throw FfmpegException(AVERROR_BSF_NOT_FOUND, "查找录像 AAC 过滤器");
        AVBSFContext* raw_filter = nullptr;
        FfmpegException::throwIfError(av_bsf_alloc(filter, &raw_filter),
                                      "创建录像 AAC 过滤器");
        audio_filter_.reset(raw_filter);
        audio_index_ = index;
        FfmpegException::throwIfError(
            avcodec_parameters_copy(audio_filter_->par_in,
                                    info.codec_parameters.get()),
            "复制录像 AAC 过滤器参数");
        audio_filter_->time_base_in = info.time_base;
        FfmpegException::throwIfError(av_bsf_init(audio_filter_.get()),
                                      "初始化录像 AAC 过滤器");
      }
      WriteAudio(packet.get());
    } else {
      WritePacket(std::move(packet), index);
    }
  }

  void Finish() {
    if (audio_filter_) WriteAudio(nullptr);
    FfmpegException::throwIfError(av_write_trailer(context_.get()),
                                  "写入录像文件尾");
    if (context_->pb) {
      avio_flush(context_->pb);
      CheckIo();
      FfmpegException::throwIfError(avio_closep(&context_->pb), "关闭录像文件");
    }
  }

 private:
  void WriteAudio(AVPacket* packet) {
    // Also handle HLS/TS packets that retain ADTS despite having global ASC.
    FfmpegException::throwIfError(
        av_bsf_send_packet(audio_filter_.get(), packet), "提交录像 AAC 编码包");
    for (;;) {
      ffmpeg::Packet filtered;
      const int result =
          av_bsf_receive_packet(audio_filter_.get(), filtered.get());
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      FfmpegException::throwIfError(result, "读取录像 AAC 编码包");
      WritePacket(std::move(filtered), audio_index_);
    }
  }

  void WritePacket(ffmpeg::Packet packet, std::size_t index) {
    const auto& info = streams_[index];
    const auto input_base = info.time_base;
    if (normalize_timestamps_) {
      SetOriginFrom(*packet.get(), info);
      const auto offset = av_rescale_q(*origin_, origin_base_, input_base);
      if (packet->pts != AV_NOPTS_VALUE) packet->pts -= offset;
      if (packet->dts != AV_NOPTS_VALUE) packet->dts -= offset;
    }
    av_packet_rescale_ts(packet.get(), input_base,
                         context_->streams[index]->time_base);
    packet->stream_index = static_cast<int>(index);
    packet->pos = -1;
    FfmpegException::throwIfError(
        av_interleaved_write_frame(context_.get(), packet.get()),
        "写入录像编码包");
    CheckIo();
    wrote_packet_ = true;
  }

  void CheckIo() const {
    if (context_->pb)
      FfmpegException::throwIfError(context_->pb->error, "录像文件 IO");
  }

  const std::vector<ffmpeg::StreamInfo>& streams_;
  const bool normalize_timestamps_;
  std::unique_ptr<AVFormatContext, FormatDeleter> context_;
  std::unique_ptr<AVBSFContext, BitstreamFilterDeleter> audio_filter_;
  std::size_t audio_index_ = 0;
  std::optional<std::int64_t> origin_;
  AVRational origin_base_{0, 1};
  bool wrote_packet_ = false;
};

}  // namespace mw::streamer::internal

#endif  // MW_SRC_STREAMER_RECORDER_PACKET_FILE_WRITER_H_
