#ifndef MW_LOG_DIRECTORY_FILE_SINK_H_
#define MW_LOG_DIRECTORY_FILE_SINK_H_

#include <fmt/chrono.h>
#include <spdlog/details/os.h>
#include <spdlog/sinks/base_sink.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <regex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "mw/log.h"

namespace mw::log::internal {

class DirectoryFileSink final : public spdlog::sinks::base_sink<std::mutex> {
 public:
  explicit DirectoryFileSink(const RotatingFileConfig& config)
      : directory_(config.directory),
        prefix_(fmt::format("{:%Y-%m-%d_%H-%M-%S}",
                            spdlog::details::os::localtime())),
        max_size_(config.max_size),
        history_limit_(config.max_total_size - config.max_size) {}

 private:
  void ReserveSpace() {
    namespace fs = std::filesystem;
    struct Segment {
      fs::file_time_type modified;
      fs::path path;
      std::uintmax_t size;
      std::string prefix;
      std::size_t sequence;
    };
    static const std::regex pattern(
        R"(([0-9]{4}-[0-9]{2}-[0-9]{2}_[0-9]{2}-[0-9]{2}-[0-9]{2})_([0-9]{3,})\.log)");
    std::vector<Segment> files;
    std::uintmax_t total = 0;
    for (const auto& entry : fs::directory_iterator(directory_)) {
      if (!fs::is_regular_file(entry.symlink_status())) continue;
      const auto name = entry.path().filename().string();
      std::smatch match;
      if (!std::regex_match(name, match, pattern)) continue;
      const auto digits = match[2].str();
      std::size_t sequence;
      if (std::from_chars(digits.data(), digits.data() + digits.size(),
                          sequence)
              .ec != std::errc{})
        continue;
      files.push_back({entry.last_write_time(), entry.path(), entry.file_size(),
                       match[1].str(), sequence});
      if (files.back().prefix == prefix_ && sequence >= next_)
        next_ = sequence + 1;
      total += files.back().size;
    }
    if (total <= history_limit_) return;
    std::sort(files.begin(), files.end(),
              [](const Segment& a, const Segment& b) {
                if (a.modified != b.modified) return a.modified < b.modified;
                if (a.prefix != b.prefix) return a.prefix < b.prefix;
                return a.sequence < b.sequence;
              });
    for (const auto& file : files) {
      fs::remove(file.path);
      total -= file.size;
      if (total <= history_limit_) break;
    }
  }

  void Rotate() {
    file_.reset();
    std::filesystem::create_directories(directory_);
    ReserveSpace();
    // Exclusive creation also handles multiple starts in the same second.
    do {
      const auto path =
          directory_ / fmt::format("{}_{:03}.log", prefix_, next_++);
#ifdef _WIN32
      file_.reset(_wfopen(path.c_str(), L"wbx"));
#else
      file_.reset(std::fopen(path.c_str(), "wbx"));
#endif
      if (!file_ && errno != EEXIST)
        throw std::system_error(errno, std::generic_category(),
                                "create log segment");
    } while (!file_);
    size_ = 0;
  }

  void sink_it_(const spdlog::details::log_msg& message) override {
    if (failed_) return;
    spdlog::memory_buf_t buffer;
    formatter_->format(message, buffer);
    if (buffer.size() > max_size_)
      throw std::length_error("log record exceeds file size limit");
    try {
      if (!file_ || buffer.size() > max_size_ - size_) Rotate();
      if (std::fwrite(buffer.data(), 1, buffer.size(), file_.get()) !=
          buffer.size())
        throw std::system_error(errno, std::generic_category(),
                                "write log segment");
      size_ += buffer.size();
      flush_();
    } catch (...) {
      // spdlog reports the failure once. Do not retry on every pipeline frame.
      failed_ = true;
      file_.reset();
      throw;
    }
  }

  void flush_() override {
    if (file_ && std::fflush(file_.get()) != 0)
      throw std::system_error(errno, std::generic_category(),
                              "flush log segment");
  }

  const std::filesystem::path directory_;
  const std::string prefix_;
  const std::size_t max_size_;
  const std::size_t history_limit_;
  std::unique_ptr<std::FILE, decltype(&std::fclose)> file_{nullptr,
                                                           &std::fclose};
  std::size_t next_ = 0;
  std::size_t size_ = 0;
  bool failed_ = false;
};

}  // namespace mw::log::internal
#endif  // MW_LOG_DIRECTORY_FILE_SINK_H_
