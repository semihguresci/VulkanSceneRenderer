#pragma once

#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/file.h>
#endif

namespace container::util {

class CaptureOutputBundle {
  using Path = std::filesystem::path;

public:
  CaptureOutputBundle(Path image, std::string_view label)
      : image_(std::move(image)), label_(label) {
    std::error_code error;
    const auto parent = image_.parent_path();
    if (!parent.empty()) {
      std::filesystem::create_directories(parent, error);
      if (error)
        fail(parent, error.message());
    }
    auto stagedFilename = Path("checkpoint");
    auto extension = image_.extension().native();
    for (auto& character : extension) {
      if (character >= 'A' && character <= 'Z')
        character = static_cast<Path::value_type>(character + ('a' - 'A'));
    }
    stagedFilename += extension;
    static std::atomic<std::uint64_t> serial{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
      staging_ = parent / (".container-checkpoint-" + std::to_string(stamp) + "-" +
                           std::to_string(serial.fetch_add(1)));
      stagedImage_ = staging_ / stagedFilename;
      if (std::filesystem::create_directory(staging_, error))
        return;
      if (error && error != std::errc::file_exists)
        fail(staging_, error.message());
    }
    fail(image_, "cannot reserve a staging directory");
  }

  CaptureOutputBundle(const CaptureOutputBundle&) = delete;
  CaptureOutputBundle& operator=(const CaptureOutputBundle&) = delete;

  ~CaptureOutputBundle() {
    if (!keepRecoveryFiles_) {
      std::error_code ignored;
      std::filesystem::remove_all(staging_, ignored);
    }
  }

  [[nodiscard]] const Path& stagedImage() const { return stagedImage_; }

  // Companions are staged-source/final-destination pairs. Install the image
  // last, after all companion files have been published.
  void publish(std::span<const std::pair<Path, Path>> companions,
               AtomicFilePublication publication = AtomicFilePublication::ReplaceExisting) {
    const PublicationLock lock(*this);
    const bool createNew = publication == AtomicFilePublication::CreateNew;
    std::vector<File> files;
    files.reserve(companions.size() + 1);
    for (const auto& [source, destination] : companions)
      files.push_back({.source = source, .destination = destination});
    files.push_back({.source = stagedImage_, .destination = image_});

    for (auto& file : files) {
      std::error_code error;
      const auto status = std::filesystem::symlink_status(file.destination, error);
      if (error && error != std::errc::no_such_file_or_directory)
        fail(file.destination, error.message());
      file.existed = std::filesystem::exists(status);
      if (createNew && file.existed)
        fail(file.destination, "destination already exists");
      if (file.existed && !std::filesystem::is_regular_file(status) && !std::filesystem::is_symlink(status))
        fail(file.destination, "destination is not a regular file");
    }

    for (size_t index = 0; index < companions.size(); ++index) {
      auto& file = files[index];
      if (!file.existed) continue;
      file.backup = backupPath(file.source, index);
      std::error_code error;
      std::filesystem::copy(file.destination, file.backup, std::filesystem::copy_options::copy_symlinks, error);
      if (error)
        fail(file.destination, error.message());
    }

    size_t published = 0;
    try {
      for (; published < files.size(); ++published) {
        auto& file = files[published];
        if (createNew)
          publishNewFile(file, published < companions.size());
        else
          replaceFileAtomically(file.source, file.destination);
      }
    } catch (const std::exception& error) {
      const auto& failed = files[published].destination;
      while (published > 0) {
        auto& file = files[--published];
        keepRecoveryFiles_ |= !rollback(file, createNew);
      }
      if (keepRecoveryFiles_)
        fail(failed, std::string(error.what()) + ". Rollback failed. Recovery files remain in " + pathToUtf8(staging_));
      fail(failed, error.what());
    }
  }

private:
  struct File {
    Path source;
    Path destination;
    Path backup{};
    bool existed = false;
#ifdef _WIN32
    std::unique_ptr<void, decltype(&CloseHandle)> ownership{nullptr, &CloseHandle};
#endif
  };

  class PublicationLock {
  public:
    explicit PublicationLock(const CaptureOutputBundle& bundle) {
      const auto& image = bundle.image_;
#ifdef _WIN32
      auto name = Path(".");
      name += image.filename();
      name += ".container-lock";
      const auto lockPath = image.parent_path() / name;
      handle_ = CreateFileW(atomicFileNativePath(lockPath).c_str(), GENERIC_READ | DELETE, 0, nullptr,
                            CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
      if (handle_ == INVALID_HANDLE_VALUE)
        bundle.fail(lockPath, std::system_category().message(static_cast<int>(GetLastError())));
#else
      const auto parent = image.parent_path().empty() ? Path(".") : image.parent_path();
      // POSIX locks the directory inode so there is no lock file to retire.
      fd_ = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      if (fd_ < 0)
        bundle.fail(parent, std::system_category().message(errno));
      int result;
      do {
        result = ::flock(fd_, LOCK_EX);
      } while (result < 0 && errno == EINTR);
      if (result < 0) {
        const int error = errno;
        ::close(fd_);
        bundle.fail(parent, std::system_category().message(error));
      }
#endif
    }

    PublicationLock(const PublicationLock&) = delete;
    PublicationLock& operator=(const PublicationLock&) = delete;

    ~PublicationLock() {
#ifdef _WIN32
      CloseHandle(handle_);
#else
      ::close(fd_);
#endif
    }

  private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
  };

  [[noreturn]] void fail(const Path& path, std::string_view reason) const {
    throw std::runtime_error("Cannot publish " + label_ + " at " + pathToUtf8(path) + ": " + std::string(reason));
  }

  Path backupPath(const Path& source, size_t index) const {
    const auto filename = source.filename().native();
    const auto stem = stagedImage_.stem().native();
    if (!filename.starts_with(stem))
      return staging_ / ("previous-" + std::to_string(index));
    auto name = Path("previous");
    name += filename.substr(stem.size());
    return staging_ / name;
  }

  static void publishNewFile(File& file, [[maybe_unused]] bool companion) {
#ifdef _WIN32
    const auto source = atomicFileNativePath(file.source);
    if (companion) {
      // Retain the completed file itself for rollback, including after rename.
      const auto handle = CreateFileW(source.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (handle == INVALID_HANDLE_VALUE)
        atomicFileError("opening the staged capture companion", GetLastError());
      file.ownership.reset(handle);
    }
    if (!MoveFileExW(source.c_str(), atomicFileNativePath(file.destination).c_str(), MOVEFILE_WRITE_THROUGH))
      atomicFileError("publishing a new destination", GetLastError());
#else
    // Keep the staged identity for rollback. The bundle retires the stage.
    std::filesystem::create_hard_link(file.source, file.destination);
#endif
  }

  static bool rollback(File& file, bool createNew) {
    std::error_code error;
    if (createNew) {
#ifdef _WIN32
      FILE_DISPOSITION_INFO disposition{TRUE};
      return SetFileInformationByHandle(file.ownership.get(), FileDispositionInfo, &disposition, sizeof(disposition)) != 0;
#else
      const auto status = std::filesystem::symlink_status(file.destination, error);
      if (error == std::errc::no_such_file_or_directory) return true;
      if (error) return false;
      if (!std::filesystem::is_regular_file(status) || !std::filesystem::equivalent(file.source, file.destination, error))
        return !error;
#endif
    } else if (file.existed) {
      try {
        replaceFileAtomically(file.backup, file.destination);
        return true;
      } catch (const std::exception&) {
        return false;
      }
    }
    std::filesystem::remove(file.destination, error);
    return !error;
  }

  Path image_;
  std::string label_;
  Path staging_;
  Path stagedImage_;
  bool keepRecoveryFiles_ = false;
};

} // namespace container::util
