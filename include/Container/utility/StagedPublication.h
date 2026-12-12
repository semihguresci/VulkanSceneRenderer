#pragma once

#include "Container/utility/NativeFilePath.h"

#include <chrono>
#include <filesystem>
#include <system_error>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/fs.h>
#include <sys/syscall.h>
#endif
#endif

namespace container::util::publication {

namespace fs = std::filesystem;
enum class Kind { File, Directory };
enum class Mode { Replace, CreateNew };
enum class Staging { Consume, Retain };
enum class Durability { Visible, SyncParent };
enum class Status { Published, Conflict, Unsupported, Failed, DurabilityFailed, CleanupFailed };

struct Result {
  Status status;
  std::error_code error;
  bool staged;  // True if the caller still owns the original staging name.

  [[nodiscard]] bool published() const {
    return status == Status::Published || status == Status::DurabilityFailed || status == Status::CleanupFailed;
  }
};

// Flush one already-complete regular file or directory. The caller owns the
// contents and controls ordering, including each member of a staged directory.
[[nodiscard]] inline std::error_code flush(const fs::path& path, Kind kind) {
#ifdef _WIN32
  if (kind == Kind::Directory) return std::make_error_code(std::errc::operation_not_supported);
  const auto file = CreateFileW(nativeFilePath(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) return {static_cast<int>(GetLastError()), std::system_category()};
  const DWORD failure = FlushFileBuffers(file) ? ERROR_SUCCESS : GetLastError();
  CloseHandle(file);
  if (failure) return {static_cast<int>(failure), std::system_category()};
#else
  const int file = ::open(path.c_str(), O_CLOEXEC | O_NOFOLLOW | (kind == Kind::Directory ? O_RDONLY | O_DIRECTORY : O_RDWR));
  if (file < 0) return {errno, std::generic_category()};
  int result;
  do {
    result = ::fsync(file);
  } while (result != 0 && errno == EINTR);
  const int failure = errno;
  ::close(file);
  if (result != 0) return {failure, std::generic_category()};
#endif
  return {};
}

#ifdef _WIN32
// Also used by legacy replacement of a backed-up symlink itself.
[[nodiscard]] inline std::error_code moveWindows(const fs::path& source, const fs::path& destination, Mode mode) {
  const auto from = nativeFilePath(source);
  const auto to = nativeFilePath(destination);
  const DWORD flags = MOVEFILE_WRITE_THROUGH | (mode == Mode::Replace ? MOVEFILE_REPLACE_EXISTING : 0);
  for (unsigned attempt = 0;; ++attempt) {
    if (MoveFileExW(from.c_str(), to.c_str(), flags)) return {};
    const DWORD failure = GetLastError();
    const DWORD attributes = GetFileAttributesW(to.c_str());
    if (mode == Mode::CreateNew && (attributes != INVALID_FILE_ATTRIBUTES || failure == ERROR_FILE_EXISTS ||
                                    failure == ERROR_ALREADY_EXISTS))
      return std::make_error_code(std::errc::file_exists);
    if (failure == ERROR_NOT_SAME_DEVICE) return std::make_error_code(std::errc::cross_device_link);
    if (failure == ERROR_NOT_SUPPORTED || failure == ERROR_INVALID_FUNCTION)
      return std::make_error_code(std::errc::operation_not_supported);
    const bool permanent = attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY));
    if (permanent || attempt == 25 ||
        (failure != ERROR_SHARING_VIOLATION && failure != ERROR_ACCESS_DENIED && failure != ERROR_LOCK_VIOLATION))
      return {static_cast<int>(failure), std::system_category()};
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}
#else
// Never emulate this with an absence check followed by ordinary rename.
[[nodiscard]] inline std::error_code moveExclusive(const fs::path& from, const fs::path& to) {
#if defined(__linux__) && defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
  if (::syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) return {};
#elif defined(__APPLE__) && defined(RENAME_EXCL)
  if (::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) return {};
#else
  return std::make_error_code(std::errc::operation_not_supported);
#endif
  const int failure = errno;
  if (failure == EINVAL || failure == ENOSYS || failure == EOPNOTSUPP)
    return std::make_error_code(std::errc::operation_not_supported);
  return {failure, std::generic_category()};
}
#endif

namespace detail {

inline Result failure(std::error_code error, bool staged = true) {
  if (error == std::errc::file_exists || error == std::errc::directory_not_empty)
    return {Status::Conflict, error, staged};
  if (error == std::errc::cross_device_link || error == std::errc::operation_not_supported ||
      error == std::errc::function_not_supported)
    return {Status::Unsupported, error, staged};
  return {Status::Failed, error, staged};
}

// Keep cleanup and synchronization after the visibility boundary explicit.
// Neither error permits retrying a create or removing a public name.
template <class Cleanup, class Sync>
Result finish(bool staged, Staging ownership, Durability durability, Cleanup cleanup, Sync sync) {
  std::error_code cleanupError;
  if (staged && ownership == Staging::Consume) {
    cleanupError = cleanup();
    staged = static_cast<bool>(cleanupError);
  }
  if (durability == Durability::SyncParent) {
    if (const auto error = sync()) return {Status::DurabilityFailed, error, staged};
  }
  if (cleanupError) return {Status::CleanupFailed, cleanupError, staged};
  return {Status::Published, {}, staged};
}

template <class BeforeCommit, class Sync>
Result publishImpl(const fs::path& source, const fs::path& destination, Kind kind, Mode mode,
                   Staging ownership, Durability durability, BeforeCommit beforeCommit, Sync sync) {
  const auto from = nativeFilePath(source);
  const auto to = nativeFilePath(destination);
  std::error_code error;
  const auto type = fs::symlink_status(from, error).type();
  if (error) return failure(error, false);
  if (type != (kind == Kind::File ? fs::file_type::regular : fs::file_type::directory))
    return failure(std::make_error_code(std::errc::invalid_argument), false);
  if ((kind == Kind::Directory && (mode == Mode::Replace || ownership == Staging::Retain)) ||
      (mode == Mode::Replace && ownership == Staging::Retain))
    return failure(std::make_error_code(std::errc::operation_not_supported));
#ifdef _WIN32
  if (ownership == Staging::Retain || durability == Durability::SyncParent)
    return failure(std::make_error_code(std::errc::operation_not_supported));
  const auto attributes = GetFileAttributesW(from.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) return failure({static_cast<int>(GetLastError()), std::system_category()});
  if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
    return failure(std::make_error_code(std::errc::invalid_argument), false);
#endif
  // Renaming two hard links to the same inode can succeed without consuming
  // the source. Never promise ownership transfer for such a replacement.
  if (mode == Mode::Replace && fs::is_regular_file(fs::symlink_status(to, error)) &&
      fs::equivalent(from, to, error) && !error)
    return failure(std::make_error_code(std::errc::invalid_argument));

  beforeCommit();
#ifdef _WIN32
  if (const auto failureCode = moveWindows(from, to, mode)) return failure(failureCode);
  return {Status::Published, {}, false};
#else
  bool linked = false;
  if (mode == Mode::Replace) {
    if (::rename(from.c_str(), to.c_str()) != 0) return failure({errno, std::generic_category()});
  } else {
    const bool retain = ownership == Staging::Retain;
    if (!retain) {
      error = moveExclusive(from, to);
      if (error && (kind == Kind::Directory || error != std::errc::operation_not_supported)) return failure(error);
    }
    if (retain || error) {
      if (::link(from.c_str(), to.c_str()) != 0) return failure({errno, std::generic_category()});
      linked = true;
    }
  }
  return finish(linked, ownership, durability, [&] {
    if (::unlink(from.c_str()) == 0) return std::error_code{};
    return std::error_code(errno, std::generic_category());
  }, sync);
#endif
}

} // namespace detail

// The caller owns a closed staging entry and its directory for the duration
// of the call. Competing writers may create the destination at any time.
[[nodiscard]] inline Result publish(const fs::path& source, const fs::path& destination, Kind kind,
                                    Mode mode, Staging ownership, Durability durability) {
  const auto parent = destination.has_parent_path() ? destination.parent_path() : fs::path(".");
  return detail::publishImpl(source, destination, kind, mode, ownership, durability, [] {}, [&] {
    return flush(parent, Kind::Directory);
  });
}

} // namespace container::util::publication
