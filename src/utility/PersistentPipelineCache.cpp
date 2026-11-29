#include "Container/utility/PersistentPipelineCache.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/DerivedAssetCache.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <system_error>

#ifndef _WIN32
#include <sys/file.h>
#endif

namespace container::util {
namespace {

constexpr std::uint32_t kCacheFileVersion = 1;
constexpr std::uint32_t kVulkanHeaderSize = 32;
constexpr std::uint32_t kVulkanHeaderVersion = 1;
constexpr std::string_view kHex = "0123456789abcdef";

void appendHex(std::string& name, std::uint32_t value, unsigned digits) {
  while (digits > 0) {
    --digits;
    name.push_back(kHex[(value >> (digits * 4)) & 0xf]);
  }
}

std::string cacheIdentity(const PipelineCacheCompatibility& compatibility) {
  std::string identity = "native-rt-";
  appendHex(identity, compatibility.vendorId, 8);
  identity += '-';
  appendHex(identity, compatibility.deviceId, 8);
  identity += '-';
  appendHex(identity, compatibility.driverVersion, 8);
  identity += '-';
  for (const auto byte : compatibility.uuid)
    appendHex(identity, byte, 2);
  return identity;
}

std::string cacheKey(const PipelineCacheCompatibility& compatibility) {
  const auto identity = cacheIdentity(compatibility);
  return FingerprintContent(std::span(
      reinterpret_cast<const unsigned char*>(identity.data()), identity.size())).digest;
}

std::uint32_t littleEndian32(std::span<const std::uint8_t> bytes, size_t offset) {
  return std::uint32_t(bytes[offset]) | (std::uint32_t(bytes[offset + 1]) << 8) |
         (std::uint32_t(bytes[offset + 2]) << 16) | (std::uint32_t(bytes[offset + 3]) << 24);
}

PipelineCacheLoadStatus validatePayload(
    std::span<const std::uint8_t> bytes, const PipelineCacheCompatibility& compatibility) {
  using enum PipelineCacheLoadStatus;
  if (bytes.size() > kMaximumPipelineCacheBytes)
    return Oversized;
  // VkPipelineCacheHeaderVersionOne fields are packed little-endian, even on
  // big-endian hosts. Parse from bytes instead of casting to a Vulkan struct.
  if (bytes.size() < kVulkanHeaderSize || littleEndian32(bytes, 0) != kVulkanHeaderSize)
    return Invalid;
  if (littleEndian32(bytes, 4) != kVulkanHeaderVersion ||
      littleEndian32(bytes, 8) != compatibility.vendorId ||
      littleEndian32(bytes, 12) != compatibility.deviceId ||
      !std::ranges::equal(bytes.subspan(16, compatibility.uuid.size()), compatibility.uuid)) {
    return Incompatible;
  }
  return Loaded;
}

#ifdef _WIN32
std::filesystem::path environmentPath(const wchar_t* name) {
  const DWORD length = GetEnvironmentVariableW(name, nullptr, 0);
  if (!length || length > 32768)
    return {};
  std::wstring value(length, L'\0');
  const DWORD actual = GetEnvironmentVariableW(name, value.data(), length);
  if (!actual || actual >= length)
    return {};
  value.resize(actual);
  return std::filesystem::path(value);
}
#else
std::filesystem::path environmentPath(const char* name) {
  if (const char* value = std::getenv(name))
    return std::filesystem::path(value);
  return {};
}
#endif

class PipelineCacheWriterLock {
public:
  explicit PipelineCacheWriterLock(const std::filesystem::path& cache) {
    auto path = cache;
    path += ".lock";
    // Keep the empty lock file so all processes synchronize on the same
    // filesystem object. The OS releases the lock even if a writer exits.
#ifdef _WIN32
    handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ != INVALID_HANDLE_VALUE) {
      locked_ = LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                           0, 1, 0, &range_) != 0;
    }
#else
    descriptor_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (descriptor_ >= 0)
      locked_ = ::flock(descriptor_, LOCK_EX | LOCK_NB) == 0;
#endif
  }

  PipelineCacheWriterLock(const PipelineCacheWriterLock&) = delete;
  PipelineCacheWriterLock& operator=(const PipelineCacheWriterLock&) = delete;

  ~PipelineCacheWriterLock() {
#ifdef _WIN32
    if (locked_)
      UnlockFileEx(handle_, 0, 1, 0, &range_);
    if (handle_ != INVALID_HANDLE_VALUE)
      CloseHandle(handle_);
#else
    if (descriptor_ >= 0)
      ::close(descriptor_);
#endif
  }

  [[nodiscard]] bool acquired() const { return locked_; }

private:
  bool locked_{};
#ifdef _WIN32
  HANDLE handle_{INVALID_HANDLE_VALUE};
  OVERLAPPED range_{};
#else
  int descriptor_{-1};
#endif
};

} // namespace

std::string_view pipelineCacheLoadStatusName(PipelineCacheLoadStatus status) noexcept {
  using enum PipelineCacheLoadStatus;
  switch (status) {
    case Missing: return "missing";
    case Loaded: return "loaded";
    case Invalid: return "invalid";
    case Incompatible: return "incompatible";
    case Oversized: return "oversized";
    case Unavailable: return "unavailable";
  }
  return "unavailable";
}

std::string_view pipelineCachePublishStatusName(PipelineCachePublishStatus status) noexcept {
  using enum PipelineCachePublishStatus;
  switch (status) {
    case Stored: return "stored";
    case Unchanged: return "unchanged";
    case Preserved: return "preserved";
    case Invalid: return "invalid";
    case Unavailable: return "unavailable";
  }
  return "unavailable";
}

std::filesystem::path defaultPipelineCacheDirectory() noexcept {
  try {
#ifdef _WIN32
    auto directory = environmentPath(L"LOCALAPPDATA");
    if (!directory.is_absolute())
      directory = environmentPath(L"USERPROFILE") / "AppData/Local";
#else
    auto directory = environmentPath("XDG_CACHE_HOME");
    if (!directory.is_absolute())
      directory = environmentPath("HOME") / ".cache";
#endif
    if (!directory.is_absolute())
      return {};
    return directory.lexically_normal() / "VulkanSceneRenderer" / "native-ray-tracing";
  } catch (const std::exception&) {
    return {};
  }
}

std::filesystem::path pipelineCacheFile(
    const std::filesystem::path& directory, const PipelineCacheCompatibility& compatibility) {
  if (directory.empty())
    return {};
  return directory / (cacheIdentity(compatibility) + ".bin");
}

PipelineCacheLoad loadPipelineCache(
    const std::filesystem::path& path, const PipelineCacheCompatibility& compatibility) noexcept {
  using enum PipelineCacheLoadStatus;
  try {
    if (path.empty())
      return {.status = Unavailable};
    const auto cache = readDerivedAssetCache(
        path, kCacheFileVersion, cacheKey(compatibility), kMaximumPipelineCacheBytes,
        {}, DerivedAssetCacheKeyMismatch::Miss);
    switch (cache.status) {
      case DerivedAssetCacheStatus::Hit: {
        const std::span bytes(reinterpret_cast<const std::uint8_t*>(cache.payload.data()),
                              cache.payload.size());
        const auto status = validatePayload(bytes, compatibility);
        if (status != Loaded)
          return {.status = status};
        return {.status = Loaded, .bytes = {bytes.begin(), bytes.end()}};
      }
      case DerivedAssetCacheStatus::Miss:
        // A key mismatch is discovered while reading the envelope. An absent
        // file ends the read before any bytes have been inspected.
        return {.status = cache.bytesRead == 0 ? Missing : Incompatible};
      case DerivedAssetCacheStatus::Corrupt:
        return {.status = cache.oversized ? Oversized : Invalid};
      default:
        return {.status = Unavailable};
    }
  } catch (const std::exception&) {
    return {.status = Unavailable};
  }
}

PipelineCachePublishStatus publishPipelineCache(
    const std::filesystem::path& path, const PipelineCacheCompatibility& compatibility,
    std::span<const std::uint8_t> bytes, const PipelineCacheLoad& previous) noexcept {
  using enum PipelineCachePublishStatus;
  try {
    if (validatePayload(bytes, compatibility) != PipelineCacheLoadStatus::Loaded)
      return Invalid;
    const auto file = cacheStorageIoPath(path);
    if (path.empty() || file.empty())
      return Unavailable;
    if (!file.parent_path().empty())
      std::filesystem::create_directories(file.parent_path());
    const PipelineCacheWriterLock lock(file);
    if (!lock.acquired())
      return Unavailable;

    const auto current = loadPipelineCache(path, compatibility);
    if (current.status == PipelineCacheLoadStatus::Unavailable)
      return Unavailable;
    if (current.status == PipelineCacheLoadStatus::Loaded) {
      if (std::ranges::equal(current.bytes, bytes))
        return Unchanged;
      if (previous.status != PipelineCacheLoadStatus::Loaded || current.bytes != previous.bytes)
        return Preserved;
    }
    if (current.status == PipelineCacheLoadStatus::Missing &&
        previous.status == PipelineCacheLoadStatus::Loaded) {
      // A reset occurred after this compiler loaded its snapshot.
      return Preserved;
    }

    const std::string_view payload(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return writeDerivedAssetCache(path, kCacheFileVersion, cacheKey(compatibility), payload)
               ? Stored : Unavailable;
  } catch (const std::exception&) {
    return Unavailable;
  }
}

bool resetPipelineCache(const std::filesystem::path& path) noexcept {
  try {
    const auto file = cacheStorageIoPath(path);
    if (path.empty() || file.empty())
      return false;
    if (!file.parent_path().empty() && !std::filesystem::exists(file.parent_path()))
      return true;
    const PipelineCacheWriterLock lock(file);
    if (!lock.acquired())
      return false;
    const auto status = std::filesystem::symlink_status(file);
    if (!std::filesystem::exists(status))
      return true;
    return std::filesystem::is_regular_file(status) && std::filesystem::remove(file);
  } catch (const std::exception&) {
    return false;
  }
}

} // namespace container::util
