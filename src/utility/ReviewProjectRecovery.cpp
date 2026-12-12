#include "Container/utility/ReviewProjectRecovery.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"
#include "MetadataPolicy.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>

#ifndef _WIN32
#include <sys/file.h>
#include <sys/stat.h>
#endif

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
constexpr auto kLockFile = "writer.lock";
constexpr auto kRetiredFile = "retired";
constexpr auto kRetiredText = "discarded\n";
constexpr size_t kCheckpointLimit = 3;
constexpr size_t kDescriptorLimit = 128 * 1024;
constexpr std::string_view kStreamPrefix = "recovery-";
constexpr std::string_view kCheckpointPrefix = "checkpoint-";

[[noreturn]] void RecoveryError(std::string_view detail) {
  throw std::runtime_error("Review recovery: " + std::string(detail));
}

bool Digits(std::string_view value) {
  return !value.empty() && value.size() <= 20 &&
         std::ranges::all_of(value, [](char character) { return character >= '0' && character <= '9'; });
}

bool ValidStreamId(std::string_view id) {
  if (!id.starts_with(kStreamPrefix)) return false;
  id.remove_prefix(kStreamPrefix.size());
  for (int segment = 0; segment < 2; ++segment) {
    const auto separator = id.find('-');
    if (separator == std::string_view::npos || !Digits(id.substr(0, separator))) return false;
    id.remove_prefix(separator + 1);
  }
  return Digits(id);
}

bool AtomicRemainder(std::string_view suffix) {
  if (suffix.empty()) return true;
  constexpr std::string_view prefix = ".tmp-";
  if (!suffix.starts_with(prefix)) return false;
  suffix.remove_prefix(prefix.size());
  if (suffix.starts_with('-')) suffix.remove_prefix(1);
  const auto separator = suffix.find('-');
  return separator != std::string_view::npos && Digits(suffix.substr(0, separator)) && Digits(suffix.substr(separator + 1));
}

std::optional<uint64_t> CheckpointNumber(std::string_view filename) {
  if (!filename.starts_with(kCheckpointPrefix)) return std::nullopt;
  filename.remove_prefix(kCheckpointPrefix.size());
  const auto dot = filename.find('.');
  if (dot == std::string_view::npos || !Digits(filename.substr(0, dot))) return std::nullopt;
  uint64_t number{};
  const auto parsed = std::from_chars(filename.data(), filename.data() + dot, number);
  if (parsed.ec != std::errc{} || number == 0 || (dot > 1 && filename.front() == '0')) return std::nullopt;
  const auto suffix = filename.substr(dot);
  for (const auto extension : {std::string_view(".vsrproject"), std::string_view(".json")}) {
    if (suffix.starts_with(extension) && AtomicRemainder(suffix.substr(extension.size()))) return number;
  }
  return std::nullopt;
}

fs::path CheckpointPath(const fs::path &stream, uint64_t sequence, std::string_view extension) {
  return stream / (std::string(kCheckpointPrefix) + std::to_string(sequence) + std::string(extension));
}

bool IsDirectEntry(const fs::path &path, fs::file_type type) {
  std::error_code error;
  if (fs::symlink_status(path, error).type() != type || error) return false;
#ifdef _WIN32
  const auto attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
#endif
  return true;
}

fs::path RecoveryRoot(const fs::path &root) {
  if (root.empty()) RecoveryError("a recovery directory is required");
  return fs::absolute(root).lexically_normal();
}

class StreamLease {
public:
  StreamLease(const fs::path &path, bool create) {
    if (!create && !IsDirectEntry(path, fs::file_type::regular)) return;
#ifdef _WIN32
    handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, create ? CREATE_NEW : OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle_ != INVALID_HANDLE_VALUE) {
      BY_HANDLE_FILE_INFORMATION information{};
      OVERLAPPED offset{};
      if (!GetFileInformationByHandle(handle_, &information) ||
          (information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
          !LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &offset)) {
        CloseHandle(std::exchange(handle_, INVALID_HANDLE_VALUE));
      }
    }
#else
    int flags = O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    if (create) flags |= O_CREAT | O_EXCL;
    fd_ = ::open(path.c_str(), flags, 0600);
    if (fd_ >= 0) {
      struct stat information{};
      if (::fstat(fd_, &information) != 0 || !S_ISREG(information.st_mode) || ::flock(fd_, LOCK_EX | LOCK_NB) != 0)
        ::close(std::exchange(fd_, -1));
    }
#endif
  }

  ~StreamLease() {
#ifdef _WIN32
    if (held()) CloseHandle(handle_);
#else
    if (held()) ::close(fd_);
#endif
  }

  StreamLease(const StreamLease &) = delete;
  StreamLease &operator=(const StreamLease &) = delete;

  [[nodiscard]] bool held() const {
#ifdef _WIN32
    return handle_ != INVALID_HANDLE_VALUE;
#else
    return fd_ >= 0;
#endif
  }

private:
#ifdef _WIN32
  HANDLE handle_{INVALID_HANDLE_VALUE};
#else
  int fd_{-1};
#endif
};

bool RemoveEntry(const fs::path &file) {
  std::error_code error;
  fs::remove(file, error);
  return !error;
}

std::optional<std::string> ReadSmallFile(const fs::path &file, size_t limit) {
  if (!IsDirectEntry(file, fs::file_type::regular)) return std::nullopt;
  std::ifstream input(file, std::ios::binary | std::ios::ate);
  if (!input) return std::nullopt;
  const auto count = input.tellg();
  if (count < 0 || count > static_cast<std::streamoff>(limit)) return std::nullopt;
  std::string bytes(static_cast<size_t>(count), '\0');
  input.seekg(0);
  if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) return std::nullopt;
  return bytes;
}

bool Retired(const fs::path &stream) {
  return ReadSmallFile(stream / kRetiredFile, 32) == kRetiredText;
}

// Called under the stream lease. The marker makes the user-approved discard
// durable even if cleanup is interrupted or an individual file stays locked.
bool RetireStream(const fs::path &stream) {
  if (!Retired(stream)) writeFileAtomically(stream / kRetiredFile, kRetiredText, AtomicFilePublication::CreateNew);
  std::error_code error;
  bool canRemoveDirectory = true;
  for (fs::directory_iterator entry(stream, error), end; !error && entry != end; entry.increment(error)) {
    const auto file = entry->path();
    const auto name = pathToUtf8(file.filename());
    if (name == kLockFile || name == kRetiredFile) continue;
    if (!CheckpointNumber(name) || !IsDirectEntry(file, fs::file_type::regular) || !RemoveEntry(file))
      canRemoveDirectory = false;
  }
  if (error || !canRemoveDirectory || !RemoveEntry(stream / kLockFile)) return false;
  return RemoveEntry(stream / kRetiredFile);
}

bool ValidFingerprint(const ContentFingerprint &fingerprint) {
  return fingerprint.digest.size() == 64 && std::ranges::all_of(fingerprint.digest, [](char character) {
    return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
  });
}

ContentFingerprint ReadFingerprint(const Json &value) {
  if (!value.is_object() || value.size() != 2 || !value.at("byteSize").is_number_unsigned())
    RecoveryError("invalid checkpoint fingerprint");
  ContentFingerprint fingerprint{value.at("sha256").get<std::string>(), value.at("byteSize").get<uint64_t>()};
  if (!ValidFingerprint(fingerprint)) RecoveryError("invalid checkpoint fingerprint");
  return fingerprint;
}

Json WriteFingerprint(const ContentFingerprint &fingerprint) {
  return {{"sha256", fingerprint.digest}, {"byteSize", fingerprint.byteSize}};
}

struct Checkpoint {
  ReviewProjectRecoveryCandidate candidate;
  ReviewProject project;
};

std::optional<Checkpoint> ReadCheckpoint(const fs::path &stream, std::string_view id, uint64_t sequence) {
  try {
    const auto descriptor = ReadSmallFile(CheckpointPath(stream, sequence, ".json"), kDescriptorLimit);
    if (!descriptor) return std::nullopt;
    std::array<std::unordered_set<std::string>, 5> keys;
    const auto wire = Json::parse(*descriptor, [&](int depth, Json::parse_event_t event, Json &value) {
      if (depth < 0 || static_cast<size_t>(depth + 1) >= keys.size()) RecoveryError("invalid checkpoint nesting");
      if (event == Json::parse_event_t::object_start) keys[depth + 1].clear();
      if (event == Json::parse_event_t::key && !keys[depth].insert(value.get<std::string>()).second)
        RecoveryError("duplicate checkpoint field");
      return true;
    });
    if (!wire.is_object() || wire.size() != 7 || !wire.at("version").is_number_unsigned() || wire.at("version") != 1 ||
        wire.at("id").get_ref<const std::string &>() != id || !wire.at("sequence").is_number_unsigned() ||
        wire.at("sequence").get<uint64_t>() != sequence || !wire.at("epochMilliseconds").is_number_integer())
      return std::nullopt;
    const auto &manual = wire.at("manualPath").get_ref<const std::string &>();
    if (manual.find('\0') != std::string::npos) return std::nullopt;
    ReviewProjectRecoveryBase base{.manualProjectPath = pathFromUtf8(manual)};
    const auto &saved = wire.at("manualFingerprint");
    if (!saved.is_null()) base.manualFingerprint = ReadFingerprint(saved);
    if ((manual.empty() && base.manualFingerprint) || (!manual.empty() && !base.manualProjectPath.is_absolute()))
      return std::nullopt;

    const auto payload = CheckpointPath(stream, sequence, ".vsrproject");
    const auto expected = ReadFingerprint(wire.at("payloadFingerprint"));
    if (!IsDirectEntry(payload, fs::file_type::regular)) return std::nullopt;
    std::error_code error;
    if (fs::file_size(payload, error) != expected.byteSize || error) return std::nullopt;
    ReviewProjectRecoveryCandidate candidate{std::string(id), sequence, wire.at("epochMilliseconds").get<int64_t>(),
                                             std::move(base)};
    // Falling back on a size rejection would let recovery of the older copy
    // retire the whole stream, including the newer, unverified payload.
    if (expected.byteSize > kDefaultReviewProjectBytes && !trustedMetadata()) {
      candidate.unavailableReason =
          "This checkpoint exceeds the default size limit. Restart with --trusted-metadata only if you trust this project.";
      return Checkpoint{std::move(candidate), {}};
    }
    ContentFingerprint observed;
    auto project = LoadReviewProject(payload, &observed);
    if (observed != expected) return std::nullopt;
    return Checkpoint{std::move(candidate), std::move(project)};
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

std::optional<Checkpoint> NewestCheckpoint(const fs::path &stream, std::string_view id) {
  std::vector<uint64_t> sequences;
  std::error_code error;
  for (fs::directory_iterator entry(stream, error), end; !error && entry != end; entry.increment(error)) {
    if (const auto sequence = CheckpointNumber(pathToUtf8(entry->path().filename()))) sequences.push_back(*sequence);
  }
  if (error) return std::nullopt;
  std::ranges::sort(sequences, std::greater{});
  sequences.erase(std::unique(sequences.begin(), sequences.end()), sequences.end());
  for (const auto sequence : sequences) {
    if (auto complete = ReadCheckpoint(stream, id, sequence)) {
      complete->candidate.fellBack = complete->candidate.sequence != sequences.front();
      return complete;
    }
  }
  return std::nullopt;
}

std::string NextStreamId() {
  static std::atomic<uint64_t> ordinal{0};
  const auto stamp = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#ifdef _WIN32
  const auto pid = GetCurrentProcessId();
#else
  const auto pid = ::getpid();
#endif
  return std::string(kStreamPrefix) + std::to_string(stamp) + '-' + std::to_string(pid) + '-' +
         std::to_string(ordinal.fetch_add(1));
}

ReviewProjectRecoveryManualStatus ManualStatus(const ReviewProjectRecoveryBase &base) {
  const auto &path = base.manualProjectPath;
  if (path.empty()) return ReviewProjectRecoveryManualStatus::Untitled;
  std::error_code error;
  const auto status = fs::status(path, error);
  if (status.type() == fs::file_type::not_found || error == std::errc::no_such_file_or_directory ||
      error == std::errc::not_a_directory) return ReviewProjectRecoveryManualStatus::Missing;
  if (error || !fs::is_regular_file(status)) return ReviewProjectRecoveryManualStatus::Unreadable;
  if (!base.manualFingerprint) return ReviewProjectRecoveryManualStatus::Unverified;
  try {
    return FingerprintFileContent(path) == *base.manualFingerprint ? ReviewProjectRecoveryManualStatus::Unchanged
                                                                   : ReviewProjectRecoveryManualStatus::Changed;
  } catch (const std::exception &) {
    return ReviewProjectRecoveryManualStatus::Unreadable;
  }
}

fs::path CandidateStream(const fs::path &root, const ReviewProjectRecoveryCandidate &candidate) {
  if (!candidate.sequence || !ValidStreamId(candidate.id)) RecoveryError("invalid recovery identifier");
  auto stream = RecoveryRoot(root) / candidate.id;
  if (!IsDirectEntry(stream, fs::file_type::directory)) RecoveryError("checkpoint no longer exists");
  return stream;
}

Checkpoint ReadInactiveCandidate(const fs::path &stream, const ReviewProjectRecoveryCandidate &candidate) {
  if (Retired(stream)) RecoveryError("checkpoint was discarded");
  // Recheck the latest generation under the lease, even for an older selection.
  auto checkpoint = NewestCheckpoint(stream, candidate.id);
  if (checkpoint && !checkpoint->candidate.unavailableReason.empty())
    RecoveryError(checkpoint->candidate.unavailableReason);
  if (!checkpoint || checkpoint->candidate.sequence != candidate.sequence ||
      checkpoint->candidate.base != candidate.base || checkpoint->candidate.epochMilliseconds != candidate.epochMilliseconds)
    RecoveryError("checkpoint changed or is damaged. Refresh the recovery list");
  return std::move(*checkpoint);
}

}  // namespace

struct ReviewProjectRecoveryWriter::State {
  fs::path root;
  fs::path stream;
  std::string id;
  std::unique_ptr<StreamLease> lease;
  uint64_t sequence{};
  std::vector<uint64_t> published;

  void open() {
    fs::create_directories(root);
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
      id = NextStreamId();
      stream = root / id;
#ifdef _WIN32
      if (!fs::create_directory(stream)) continue;
#else
      if (::mkdir(stream.c_str(), 0700) != 0) {
        if (errno == EEXIST) continue;
        throw fs::filesystem_error("creating a private recovery stream", stream,
                                   std::error_code(errno, std::generic_category()));
      }
#endif
      lease = std::make_unique<StreamLease>(stream / kLockFile, true);
      if (lease->held()) {
        published.reserve(kCheckpointLimit + 1);
        return;
      }
      lease.reset();
      RemoveEntry(stream);
      RecoveryError("could not acquire the checkpoint writer lock");
    }
    RecoveryError("could not allocate a unique checkpoint stream");
  }
};

ReviewProjectRecoveryWriter::ReviewProjectRecoveryWriter(const fs::path &root)
    : state_(std::make_unique<State>()) {
  state_->root = RecoveryRoot(root);
}

ReviewProjectRecoveryWriter::~ReviewProjectRecoveryWriter() = default;

ReviewProjectRecoveryCandidate ReviewProjectRecoveryWriter::checkpoint(const ReviewProject &project,
                                                                        const ReviewProjectRecoveryBase &base) {
  auto savedBase = base;
  if (savedBase.manualFingerprint && (savedBase.manualProjectPath.empty() || !ValidFingerprint(*savedBase.manualFingerprint)))
    RecoveryError("invalid manual project fingerprint");
  if (!savedBase.manualProjectPath.empty()) {
    savedBase.manualProjectPath = fs::absolute(savedBase.manualProjectPath).lexically_normal();
    if (pathToUtf8(savedBase.manualProjectPath).find('\0') != std::string::npos)
      RecoveryError("invalid manual project path");
  }
  auto &state = *state_;
  if (!state.lease) state.open();
  if (state.sequence == std::numeric_limits<uint64_t>::max()) RecoveryError("checkpoint sequence exhausted");
  const auto manualDirectory = savedBase.manualProjectPath.parent_path();
  std::error_code equivalentError;
  if (!manualDirectory.empty() &&
      (manualDirectory == state.stream || fs::equivalent(manualDirectory, state.stream, equivalentError)))
    RecoveryError("the manual project cannot be inside its private recovery stream");

  if (state.published.size() >= kCheckpointLimit) {
    // Retain the older checkpoint if neither newer generation survived.
    // A blocked prune defers publication, keeping the stream bounded.
    const bool newerComplete = std::any_of(std::next(state.published.begin()), state.published.end(),
        [&](uint64_t sequence) {
          const auto later = ReadCheckpoint(state.stream, state.id, sequence);
          if (later && !later->candidate.unavailableReason.empty()) RecoveryError(later->candidate.unavailableReason);
          return later.has_value();
        });
    const auto expired = newerComplete ? state.published.begin() : std::prev(state.published.end());
    if (!RemoveEntry(CheckpointPath(state.stream, *expired, ".vsrproject")) ||
        !RemoveEntry(CheckpointPath(state.stream, *expired, ".json")))
      RecoveryError("an older checkpoint is in use. Try again after it is released");
    state.published.erase(expired);
  }

  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  ReviewProjectRecoveryCandidate candidate{state.id, ++state.sequence, now, std::move(savedBase)};
  const auto payload = CheckpointPath(state.stream, candidate.sequence, ".vsrproject");
  const auto descriptorPath = CheckpointPath(state.stream, candidate.sequence, ".json");
  auto snapshot = project;
  const auto directory = candidate.base.manualProjectPath.empty() ? fs::current_path()
                                                                  : candidate.base.manualProjectPath.parent_path();
  const auto makeAbsolute = [&](fs::path &path) {
    const auto spelling = path.generic_u8string();
    const bool foreignRoot = spelling.starts_with(u8'/') ||
        (spelling.size() >= 3 && spelling[1] == u8':' && spelling[2] == u8'/');
    if (!path.is_absolute() && !foreignRoot) path = (directory / path).lexically_normal();
  };
  for (auto &source : snapshot.sources) makeAbsolute(source.path);
  for (auto &annotation : snapshot.annotationPaths) makeAbsolute(annotation);

  try {
    ContentFingerprint payloadFingerprint;
    SaveReviewProject(payload, snapshot, &payloadFingerprint);
    const Json descriptor{{"version", 1}, {"id", candidate.id}, {"sequence", candidate.sequence},
        {"epochMilliseconds", candidate.epochMilliseconds}, {"manualPath", pathToUtf8(candidate.base.manualProjectPath)},
        {"manualFingerprint", candidate.base.manualFingerprint ? WriteFingerprint(*candidate.base.manualFingerprint) : Json(nullptr)},
        {"payloadFingerprint", WriteFingerprint(payloadFingerprint)}};
    auto bytes = descriptor.dump() + '\n';
    if (bytes.size() > kDescriptorLimit) RecoveryError("checkpoint metadata is too large");
    writeFileAtomically(descriptorPath, bytes, AtomicFilePublication::CreateNew);
  } catch (...) {
    if (!IsDirectEntry(descriptorPath, fs::file_type::regular)) RemoveEntry(payload);
    throw;
  }

  state.published.push_back(candidate.sequence);
  return candidate;
}

void ReviewProjectRecoveryWriter::discard() {
  auto &state = *state_;
  if (!state.lease) return;
  const bool removeDirectory = RetireStream(state.stream);
  state.lease.reset();
  if (removeDirectory) RemoveEntry(state.stream);
  state.stream.clear();
  state.id.clear();
  state.sequence = 0;
  state.published.clear();
}

fs::path DefaultReviewProjectRecoveryRoot() {
#ifdef _WIN32
  const auto needed = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
  if (needed > 1) {
    std::wstring directory(needed, L'\0');
    const auto read = GetEnvironmentVariableW(L"LOCALAPPDATA", directory.data(), needed);
    if (read > 0 && read < needed) {
      directory.resize(read);
      const fs::path localState(directory);
      if (localState.is_absolute()) return localState / "VulkanSceneRenderer" / "ReviewRecovery";
    }
  }
#else
  if (const char *state = std::getenv("XDG_STATE_HOME"); state && fs::path(state).is_absolute())
    return fs::path(state) / "VulkanSceneRenderer" / "ReviewRecovery";
  if (const char *home = std::getenv("HOME"); home && fs::path(home).is_absolute())
    return fs::path(home) / ".local" / "state" / "VulkanSceneRenderer" / "ReviewRecovery";
#endif
#ifdef _WIN32
  return fs::temp_directory_path() / "VulkanSceneRenderer" / "ReviewRecovery";
#else
  return fs::temp_directory_path() / ("VulkanSceneRenderer-" + std::to_string(::getuid())) / "ReviewRecovery";
#endif
}

std::vector<ReviewProjectRecoveryCandidate> FindReviewProjectRecovery(const fs::path &root) {
  const auto directory = RecoveryRoot(root);
  std::vector<ReviewProjectRecoveryCandidate> candidates;
  std::error_code error;
  for (fs::directory_iterator entry(directory, error), end; !error && entry != end; entry.increment(error)) {
    const auto stream = entry->path();
    const auto id = pathToUtf8(stream.filename());
    if (!ValidStreamId(id) || !IsDirectEntry(stream, fs::file_type::directory)) continue;
    StreamLease lease(stream / kLockFile, false);
    if (!lease.held() || Retired(stream)) continue;
    if (auto latest = NewestCheckpoint(stream, id)) candidates.push_back(std::move(latest->candidate));
  }
  std::ranges::sort(candidates, [](const auto &first, const auto &second) {
    return std::tie(first.epochMilliseconds, first.id, first.sequence) >
           std::tie(second.epochMilliseconds, second.id, second.sequence);
  });
  return candidates;
}

ReviewProjectRecoveryInspection InspectReviewProjectRecovery(const fs::path &root,
                                                              const ReviewProjectRecoveryCandidate &candidate) {
  const auto stream = CandidateStream(root, candidate);
  StreamLease lease(stream / kLockFile, false);
  if (!lease.held()) RecoveryError("checkpoint is in use or has been removed");
  auto checkpoint = ReadInactiveCandidate(stream, candidate);
  ReviewProjectRecoveryInspection inspection{std::move(checkpoint.project), ManualStatus(checkpoint.candidate.base)};
  inspection.sources.reserve(inspection.project.sources.size());
  for (const auto &source : inspection.project.sources) inspection.sources.push_back(InspectReviewProjectSource(source));
  return inspection;
}

void DiscardReviewProjectRecovery(const fs::path &root, const ReviewProjectRecoveryCandidate &candidate) {
  const auto stream = CandidateStream(root, candidate);
  bool removeDirectory;
  {
    StreamLease lease(stream / kLockFile, false);
    if (!lease.held()) RecoveryError("checkpoint is in use or has been removed");
    (void)ReadInactiveCandidate(stream, candidate);
    removeDirectory = RetireStream(stream);
  }
  if (removeDirectory) RemoveEntry(stream);
}

}  // namespace container::util
