#pragma once

#include "Container/utility/StagedPublication.h"

#include <cerrno>
#include <filesystem>
#include <system_error>

#include <sys/stat.h>

namespace container::video::detail {

namespace fs = std::filesystem;

// POSIX keeps the staged hard link alive until the receipt is committed.
// Check the directory entry itself, never a symlink to the exported movie.
class VideoExportRollback {
 public:
  explicit VideoExportRollback(const fs::path& staged) : quarantine_(staged.parent_path() / "rollback") {
    if (::lstat(staged.c_str(), &original_) != 0)
      throw fs::filesystem_error("identifying the staged movie", staged, {errno, std::generic_category()});
  }

  template<class Move = decltype(&util::publication::moveExclusive)>
  void rollback(const fs::path& movie, Move move = util::publication::moveExclusive) const {
    struct stat current{};
    if (::lstat(movie.c_str(), &current) != 0) {
      if (errno == ENOENT) return;
      throw fs::filesystem_error("checking the published movie", movie, {errno, std::generic_category()});
    }
    if (!owns(current)) return;

    // A replacement may win the race after lstat. Only unlink a verified
    // movie inside the private stage, and never overwrite a new public entry.
    if (const auto error = move(movie, quarantine_)) {
      if (error == std::errc::no_such_file_or_directory) return;
      throw fs::filesystem_error("quarantining the published movie", movie, quarantine_, error);
    }
    if (::lstat(quarantine_.c_str(), &current) == 0 && owns(current)) {
      fs::remove(quarantine_);
      return;
    }
    if (const auto error = move(quarantine_, movie))
      throw fs::filesystem_error("video rollback preserved a replacement for recovery", quarantine_, movie, error);
  }

 private:
  bool owns(const struct stat& entry) const {
    return S_ISREG(entry.st_mode) && entry.st_dev == original_.st_dev && entry.st_ino == original_.st_ino;
  }

  fs::path quarantine_;
  struct stat original_{};
};

} // namespace container::video::detail
