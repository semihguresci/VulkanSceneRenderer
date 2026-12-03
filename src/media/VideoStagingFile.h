#pragma once

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>

extern "C" {
#include <libavformat/avio.h>
#include <libavformat/version.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

namespace container::video::detail {

inline constexpr uint64_t maxVideoFileBytes = 32ull * 1024 * 1024 * 1024;

// Custom seekable AVIO keeps local Unicode paths native and makes it impossible
// for an output name to select an FFmpeg network protocol.
class StagedFile {
 public:
  StagedFile(const std::filesystem::path& path, uint64_t maxBytes) {
    if (path.empty() || path.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos)
      throw std::invalid_argument("Choose a new local video staging file.");
    if (maxBytes == 0 || maxBytes > maxVideoFileBytes)
      throw std::invalid_argument("Video staging file limit must be between 1 byte and 32 GiB.");
    maxBytes_ = static_cast<int64_t>(maxBytes);
    path_ = std::filesystem::absolute(path);
    output_.open(path_, std::ios::binary | std::ios::noreplace);
    if (!output_) throw std::runtime_error("Could not create the new video staging file.");
  }

  ~StagedFile() {
    if (committed_) return;
    output_.close();
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }

  [[nodiscard]] uint64_t bytesWritten() const noexcept { return static_cast<uint64_t>(size_); }

  void commit() {
    output_.flush();
    if (!output_) throw std::runtime_error("Could not flush the video staging file.");
    output_.close();
    if (!output_) throw std::runtime_error("Could not close the video staging file.");
    committed_ = true;
  }

  // FFmpeg changed the callback's pointer to const in libavformat 61.
#if LIBAVFORMAT_VERSION_MAJOR >= 61
  static int write(void* opaque, const uint8_t* bytes, int count) noexcept {
#else
  static int write(void* opaque, uint8_t* bytes, int count) noexcept {
#endif
    auto& file = *static_cast<StagedFile*>(opaque);
    if (count < 0 || count > file.maxBytes_ - file.position_) return AVERROR(EFBIG);
    try {
      file.output_.write(reinterpret_cast<const char*>(bytes), count);
      if (!file.output_) return AVERROR(EIO);
      file.position_ += count;
      if (file.position_ > file.size_) file.size_ = file.position_;
      return count;
    } catch (...) {
      return AVERROR(EIO);
    }
  }

  static int64_t seek(void* opaque, int64_t offset, int mode) noexcept {
    auto& file = *static_cast<StagedFile*>(opaque);
    mode &= ~AVSEEK_FORCE;
    if (mode == AVSEEK_SIZE) return file.size_;
    if (mode != SEEK_SET && mode != SEEK_CUR && mode != SEEK_END) return AVERROR(EINVAL);
    const int64_t base = mode == SEEK_CUR ? file.position_ : mode == SEEK_END ? file.size_ : 0;
    if (offset < -base || offset > file.maxBytes_ - base) return AVERROR(EINVAL);
    const auto position = base + offset;
    try {
      file.output_.seekp(static_cast<std::streamoff>(position));
      if (!file.output_) return AVERROR(EIO);
      file.position_ = position;
      return position;
    } catch (...) {
      return AVERROR(EIO);
    }
  }

 private:
  std::filesystem::path path_;
  std::ofstream output_;
  int64_t maxBytes_{}, position_{}, size_{};
  bool committed_{};
};

struct FreeIo {
  void operator()(AVIOContext* io) const noexcept {
    av_freep(&io->buffer);
    avio_context_free(&io);
  }
};

inline std::unique_ptr<AVIOContext, FreeIo> makeVideoOutputIo(StagedFile& output) {
  constexpr int bufferSize = 64 * 1024;
  auto* buffer = static_cast<uint8_t*>(av_malloc(bufferSize));
  if (!buffer) throw std::runtime_error("Could not allocate the video output buffer.");
  auto* io = avio_alloc_context(buffer, bufferSize, 1, &output, nullptr, StagedFile::write, StagedFile::seek);
  if (!io) {
    av_free(buffer);
    throw std::runtime_error("Could not initialize the video output writer.");
  }
  return std::unique_ptr<AVIOContext, FreeIo>(io);
}

} // namespace container::video::detail
