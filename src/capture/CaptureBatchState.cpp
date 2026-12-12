#include "CaptureBatchState.h"
#include "../utility/BoundedJson.h"

#include "CaptureRecipe.h"
#include "CaptureWorker.h"
#include "Container/capture/LocalCapture.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <random>
#include <system_error>
#include <thread>

#ifndef _WIN32
#include <sys/file.h>
#include <sys/stat.h>
#endif

namespace container::capture::detail {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using SourceRanges = std::map<std::string, std::pair<std::size_t, std::size_t>, std::less<>>;
constexpr std::string_view kBatchSchema = "container.sensor-capture-batch";
constexpr std::string_view kProgressSchema = "container.sensor-capture-batch-progress";
constexpr std::size_t kMaxSamples = 1'000'000;
constexpr auto kLockFile = ".capture.lock";
constexpr auto kControlLockFile = ".capture-control.lock";
constexpr std::string_view kSampleReceipt = "sample.json";

[[noreturn]] void invalidResult(const std::string& message) {
  throw CaptureError(ErrorCode::InvalidResult, message);
}

[[noreturn]] void ioFailure(std::string_view action, const fs::path& path, const std::error_code& error) {
  throw CaptureError(ErrorCode::Io,
      std::string(action) + " " + util::pathToUtf8(path) + ": " + error.message());
}

bool asciiAlphaNumeric(char ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}

bool validSource(std::string_view source) {
  return !source.empty() && source.size() <= 64 && asciiAlphaNumeric(source.front()) &&
      std::ranges::all_of(source, [](char ch) { return asciiAlphaNumeric(ch) || ch == '-' || ch == '_'; });
}

std::pair<std::string_view, std::size_t> sampleParts(std::string_view id) {
  const auto separator = id.find(':');
  if (separator == std::string_view::npos || !validSource(id.substr(0, separator)))
    invalidResult("invalid sample ID: " + std::string(id));
  const auto suffix = id.substr(separator + 1);
  if (suffix.empty() || suffix.size() > 6 || (suffix.size() > 1 && suffix.front() == '0'))
    invalidResult("invalid sample ID: " + std::string(id));
  std::size_t index{};
  const auto end = suffix.data() + suffix.size();
  const auto result = std::from_chars(suffix.data(), end, index);
  if (result.ec != std::errc{} || result.ptr != end)
    invalidResult("invalid sample ID: " + std::string(id));
  return {id.substr(0, separator), index};
}

std::string slotName(std::size_t index) {
  auto digits = std::to_string(index);
  return std::string(8 - digits.size(), '0') + digits;
}

fs::file_type entryType(const fs::path& path) {
  std::error_code error;
  const auto type = fs::symlink_status(path, error).type();
  if (error == std::errc::no_such_file_or_directory) return fs::file_type::not_found;
  if (error) ioFailure("cannot inspect", path, error);
#ifdef _WIN32
  if (type == fs::file_type::regular || type == fs::file_type::directory) {
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
      const auto failure = GetLastError();
      if (failure == ERROR_FILE_NOT_FOUND || failure == ERROR_PATH_NOT_FOUND) return fs::file_type::not_found;
      ioFailure("cannot inspect attributes of", path, {static_cast<int>(failure), std::system_category()});
    }
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) return fs::file_type::symlink;
  }
#endif
  return type;
}

void requirePlain(const fs::path& path, fs::file_type expected) {
  if (entryType(path) == expected) return;
  invalidResult("expected an ordinary " + std::string(expected == fs::file_type::directory ? "directory: " : "file: ") +
      util::pathToUtf8(path));
}

fs::path rootPath(const fs::path& output) {
  if (output.empty()) throw CaptureError(ErrorCode::Io, "a capture batch output directory is required");
  std::error_code error;
  auto absolute = fs::absolute(output, error);
  if (error) ioFailure("cannot resolve", output, error);
  if (absolute.filename().empty() && absolute.has_relative_path()) absolute = absolute.parent_path();
  const auto parent = fs::canonical(absolute.parent_path(), error);
  if (error) ioFailure("cannot resolve parent directory of", output, error);
  return parent / absolute.filename();
}

bool ensureDirectory(const fs::path& path, bool exclusive = false) {
  std::error_code error;
  const bool created = fs::create_directory(path, error);
  if (!created && exclusive && (!error || error == std::errc::file_exists))
    throw CaptureError(ErrorCode::Conflict, "batch output directory already exists: " + util::pathToUtf8(path));
  if (error) ioFailure("cannot create directory", path, error);
  requirePlain(path, fs::file_type::directory);
  return created;
}

// Manifest receipts repeat dependencies per source. Progress only stores one
// current sample, build identity and diagnostic. See docs/bounded-json.md.
using util::bounded_json::Limits;
constexpr Limits kManifestLimits{128 * 1024 * 1024, 64, 8 * 1024 * 1024};
constexpr Limits kProgressLimits{64 * 1024, 64, 4096};

Json readJson(const fs::path& path, Limits limits) {
  limits = util::bounded_json::forLaunch(limits);
  requirePlain(path, fs::file_type::regular);
  try {
    auto document = util::bounded_json::parse(util::bounded_json::readFile(path, limits), limits);
    if (!document.is_object()) invalidResult("expected a JSON object in " + util::pathToUtf8(path));
    return document;
  } catch (const util::bounded_json::Error& error) {
    const auto code = error.reason == util::bounded_json::Failure::Io ? ErrorCode::Io : ErrorCode::InvalidResult;
    throw CaptureError(code, util::pathToUtf8(path) + ": " + error.what());
  }
}

// Check generated trees without allocating a second DOM. Each scalar costs one
// event, each container two and each object member one additional key event.
void checkOutput(const Json& value, int depth, std::size_t& remaining, const fs::path& path) {
  const auto events = value.is_structured() ? 2 + (value.is_object() ? value.size() : 0) : 1;
  if (depth < 0 || events > remaining) invalidResult("JSON nesting or entry limit exceeded in " + util::pathToUtf8(path));
  remaining -= events;
  if (value.is_structured())
    for (const auto& child : value) checkOutput(child, depth - 1, remaining, path);
}

std::string encodeJson(const fs::path& path, const Json& document, Limits limits) {
  limits = util::bounded_json::forLaunch(limits);
  checkOutput(document, limits.depth, limits.events, path);
  auto bytes = document.dump(2) + '\n';
  if (bytes.size() > limits.bytes) invalidResult("JSON byte limit exceeded in " + util::pathToUtf8(path) + util::metadataHint);
  return bytes;
}

void flushEntry(const fs::path& path, bool directory) {
#ifdef _WIN32
  if (directory) return;
  const auto handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE)
    ioFailure("cannot open for flush", path, {static_cast<int>(GetLastError()), std::system_category()});
  const DWORD failure = FlushFileBuffers(handle) ? ERROR_SUCCESS : GetLastError();
  CloseHandle(handle);
  if (failure) ioFailure("cannot flush", path, {static_cast<int>(failure), std::system_category()});
#else
  const auto fd = ::open(path.c_str(), O_CLOEXEC | O_NOFOLLOW | (directory ? O_RDONLY | O_DIRECTORY : O_RDWR));
  if (fd < 0) ioFailure("cannot open for flush", path, {errno, std::generic_category()});
  int result;
  do {
    result = ::fsync(fd);
  } while (result != 0 && errno == EINTR);
  const auto failure = errno;
  ::close(fd);
  if (result != 0) ioFailure("cannot flush", path, {failure, std::generic_category()});
#endif
}

void writeJson(const fs::path& path, std::string_view bytes,
    util::AtomicFilePublication publication = util::AtomicFilePublication::ReplaceExisting) {
  try {
    util::writeFileAtomically(path, bytes, publication);
  } catch (const std::runtime_error& error) {
    throw CaptureError(ErrorCode::Io, "cannot checkpoint " + util::pathToUtf8(path) + ": " + error.what());
  }
  flushEntry(path.parent_path(), true);
}

std::string_view stringField(const Json& object, std::string_view key) {
  const auto entry = object.find(key);
  return entry != object.end() && entry->is_string() ? entry->get_ref<const std::string&>() : std::string_view{};
}

std::optional<std::size_t> sampleNumber(const Json& value) {
  if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<int64_t>() < 0))
    return std::nullopt;
  const auto number = value.get<uint64_t>();
  if (number > kMaxSamples) return std::nullopt;
  return static_cast<std::size_t>(number);
}

const Json& fieldOrNull(const Json& object, std::string_view key) {
  static const Json null;
  const auto entry = object.find(key);
  return entry != object.end() ? *entry : null;
}

void checkSchema(const Json& document, std::string_view schema, std::string_view description) {
  if (stringField(document, "schema") != schema || sampleNumber(fieldOrNull(document, "version")) != 1)
    throw CaptureError(ErrorCode::IncompatibleVersion, "unsupported " + std::string(description) + " schema or version");
}

std::string_view captureTarget(const Json& manifest) {
  return manifest.contains("captureTarget") ? stringField(manifest, "captureTarget") : "window";
}

SourceRanges sourceRanges(const Json& manifest) {
  checkSchema(manifest, kBatchSchema, "batch manifest");
  const auto& sources = fieldOrNull(manifest, "sources");
  const auto& renderer = fieldOrNull(manifest, "renderer");
  const auto target = captureTarget(manifest);
  if (!sources.is_array() || !fieldOrNull(manifest, "recipe").is_object() ||
      !fieldOrNull(manifest, "classMap").is_object() || (target != "window" && target != "offscreen") ||
      !fieldOrNull(renderer, "executable").is_object() || !fieldOrNull(renderer, "shaderFiles").is_array())
    invalidResult("invalid batch manifest");
  SourceRanges ranges;
  std::size_t offset = 0;
  std::string_view previous;
  for (const auto& source : sources) {
    const auto id = stringField(source, "id");
    const auto split = stringField(source, "split");
    const auto count = sampleNumber(fieldOrNull(source, "sampleCount"));
    if (!validSource(id) || id <= previous || !count || *count == 0 ||
        (split != "train" && split != "val" && split != "test") || *count > kMaxSamples - offset)
      invalidResult("invalid batch source order, split or sample count");
    ranges.emplace(std::string(id), std::pair{offset, *count});
    offset += *count;
    previous = id;
  }
  if (offset == 0 || sampleNumber(fieldOrNull(manifest, "sampleCount")) != offset)
    invalidResult("invalid total batch sample count");
  return ranges;
}

std::size_t ordinal(const SourceRanges& ranges, std::string_view id) {
  const auto [source, index] = sampleParts(id);
  const auto range = ranges.find(source);
  if (range == ranges.end() || index >= range->second.second)
    invalidResult("sample is outside this batch: " + std::string(id));
  return range->second.first + index;
}

bool validToken(std::string_view token) {
  return token.size() == 32 && std::ranges::all_of(token, [](char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
  });
}

std::string newToken() {
  constexpr std::string_view hex = "0123456789abcdef";
  std::random_device random;
  std::uniform_int_distribution<uint32_t> next;
  std::string token;
  token.reserve(32);
  for (unsigned word = 0; word < 4; ++word) {
    const auto bits = next(random);
    for (unsigned shift = 0; shift < 32; shift += 4) token.push_back(hex[(bits >> shift) & 15]);
  }
  return token;
}

Json initialProgress() {
  return {{"schema", kProgressSchema}, {"version", 1}, {"state", "ready"}, {"completed", 0},
          {"current", nullptr}, {"rendererBuild", nullptr}, {"diagnostic", nullptr}};
}

bool validRendererBuild(const Json& build) {
  return !stringField(build, "revision").empty() && !stringField(build, "configuration").empty() &&
      !stringField(build, "compiler").empty();
}

void checkProgress(const Json& progress, const Json& manifest, const SourceRanges& ranges) {
  checkSchema(progress, kProgressSchema, "batch progress");
  const auto state = stringField(progress, "state");
  constexpr std::array<std::string_view, 5> states{"ready", "running", "cancelled", "failed", "complete"};
  constexpr std::array<std::string_view, 7> fields{
      "schema", "version", "state", "completed", "current", "rendererBuild", "diagnostic"};
  const bool running = state == "running";
  if (!std::ranges::contains(states, state) || progress.size() != fields.size() + running ||
      !std::ranges::all_of(fields, [&](auto field) { return progress.contains(field); }) ||
      (running && !validToken(stringField(progress, "runToken"))))
    invalidResult("invalid batch progress");
  const auto total = manifest.at("sampleCount").get<std::size_t>();
  const auto complete = sampleNumber(progress.at("completed"));
  const auto& build = progress.at("rendererBuild");
  if (!complete || *complete > total || (state == "ready" && *complete != 0) ||
      (state == "complete" && *complete != total) || (*complete == 0 ? !build.is_null() : !validRendererBuild(build)))
    invalidResult("invalid completed sample count or renderer build in batch progress");
  if (!progress.at("current").is_null() && (!running || ordinal(ranges, stringField(progress, "current")) != *complete))
    invalidResult("batch progress current sample does not match the next sample");
  const auto& diagnostic = progress.at("diagnostic");
  if (diagnostic.is_null()) return;
  const auto message = stringField(diagnostic, "message");
  const auto characters = std::ranges::count_if(message, [](unsigned char byte) { return (byte & 0xc0) != 0x80; });
  if (state != "failed" || !diagnostic.is_object() || diagnostic.size() != 3 ||
      !diagnostic.contains("sampleId") || !diagnostic.contains("log") ||
      !fieldOrNull(diagnostic, "message").is_string() || characters > 4096)
    invalidResult("invalid batch progress diagnostic");
  const auto id = stringField(diagnostic, "sampleId");
  if (!diagnostic.at("sampleId").is_null()) (void) ordinal(ranges, id);
  if (!diagnostic.at("log").is_null() && (id.empty() || stringField(diagnostic, "log") != logPath({}, id).generic_string()))
    invalidResult("batch diagnostic log path does not match its sample");
}

Json readProgress(const fs::path& root, const Json& manifest, const SourceRanges& ranges) {
  auto progress = readJson(root / "progress.json", kProgressLimits);
  checkProgress(progress, manifest, ranges);
  return progress;
}

fs::path cancellationMarker(const fs::path& root, std::string_view token) {
  return root / (".cancel-" + std::string(token));
}

void removeCancellationMarker(const fs::path& root, std::string_view token) {
  if (token.empty()) return;
  const auto marker = cancellationMarker(root, token);
  const auto type = entryType(marker);
  if (type == fs::file_type::not_found) return;
  if (type != fs::file_type::regular) invalidResult("invalid cancellation marker: " + util::pathToUtf8(marker));
  std::error_code error;
  fs::remove(marker, error);
  if (error) ioFailure("cannot remove", marker, error);
}

void publishDirectory(const fs::path& from, const fs::path& to) {
  if (entryType(to) != fs::file_type::not_found)
    throw CaptureError(ErrorCode::Conflict, "batch sample already exists: " + util::pathToUtf8(to));
#ifdef _WIN32
  for (unsigned attempt = 0;; ++attempt) {
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) return;
    const auto error = GetLastError();
    if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS || entryType(to) != fs::file_type::not_found)
      throw CaptureError(ErrorCode::Conflict, "batch sample already exists: " + util::pathToUtf8(to));
    if (attempt == 25 || (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED && error != ERROR_LOCK_VIOLATION))
      ioFailure("cannot publish sample", to, {static_cast<int>(error), std::system_category()});
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
#else
  std::error_code error;
  fs::rename(from, to, error);
  if (error) ioFailure("cannot publish sample", to, error);
#endif
}

} // namespace

class BatchLock {
 public:
  enum class Mode { OpenWriter, CreateWriter, Control };

  explicit BatchLock(const fs::path& root, Mode mode = Mode::OpenWriter) {
    const bool control = mode == Mode::Control;
    const bool create = mode != Mode::OpenWriter;
    const auto path = root / (control ? kControlLockFile : kLockFile);
    if (!create) requirePlain(path, fs::file_type::regular);
#ifdef _WIN32
    const DWORD openMode = control ? OPEN_ALWAYS : create ? CREATE_NEW : OPEN_EXISTING;
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | (create ? GENERIC_WRITE : 0),
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, openMode,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
      ioFailure("cannot open batch lock", path, {static_cast<int>(GetLastError()), std::system_category()});
    BY_HANDLE_FILE_INFORMATION information{};
    if (!GetFileInformationByHandle(handle, &information)) {
      const auto error = GetLastError();
      CloseHandle(handle);
      ioFailure("cannot inspect batch lock", path, {static_cast<int>(error), std::system_category()});
    }
    if (GetFileType(handle) != FILE_TYPE_DISK ||
        (information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
      CloseHandle(handle);
      invalidResult("expected an ordinary batch lock file: " + util::pathToUtf8(path));
    }
    OVERLAPPED offset{};
    const DWORD lockMode = LOCKFILE_EXCLUSIVE_LOCK | (control ? 0 : LOCKFILE_FAIL_IMMEDIATELY);
    if (LockFileEx(handle, lockMode, 0, 1, 0, &offset)) {
      handle_ = handle;
      return;
    }
    const auto error = GetLastError();
    CloseHandle(handle);
    if (control || (error != ERROR_LOCK_VIOLATION && error != ERROR_SHARING_VIOLATION))
      ioFailure("cannot lock batch", path, {static_cast<int>(error), std::system_category()});
#else
    const int openMode = control ? O_RDWR | O_CREAT : create ? O_RDWR | O_CREAT | O_EXCL : O_RDONLY;
    const int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | openMode;
    const int fd = ::open(path.c_str(), flags, 0600);
    if (fd < 0) ioFailure("cannot open batch lock", path, {errno, std::generic_category()});
    struct stat status{};
    if (::fstat(fd, &status) != 0) {
      const auto error = errno;
      ::close(fd);
      ioFailure("cannot inspect batch lock", path, {error, std::generic_category()});
    }
    if (!S_ISREG(status.st_mode)) {
      ::close(fd);
      invalidResult("expected an ordinary batch lock file: " + util::pathToUtf8(path));
    }
    int result;
    do {
      result = ::flock(fd, LOCK_EX | (control ? 0 : LOCK_NB));
    } while (result != 0 && errno == EINTR);
    if (result == 0) {
      fd_ = fd;
      return;
    }
    const auto error = errno;
    ::close(fd);
    if (control || (error != EACCES && error != EWOULDBLOCK && error != EAGAIN && error != EDEADLK))
      ioFailure("cannot lock batch", path, {error, std::generic_category()});
#endif
  }

  ~BatchLock() {
#ifdef _WIN32
    if (acquired()) CloseHandle(handle_);
#else
    if (acquired()) ::close(fd_);
#endif
  }

  BatchLock(const BatchLock&) = delete;
  BatchLock& operator=(const BatchLock&) = delete;

  [[nodiscard]] bool acquired() const noexcept {
#ifdef _WIN32
    return handle_ != INVALID_HANDLE_VALUE;
#else
    return fd_ != -1;
#endif
  }

 private:
#ifdef _WIN32
  HANDLE handle_{INVALID_HANDLE_VALUE};
#else
  int fd_{-1};
#endif
};

fs::path samplePath(const fs::path& root, std::string_view id) {
  const auto [source, index] = sampleParts(id);
  return root / "samples" / ("source-" + std::string(source)) / slotName(index);
}

fs::path logPath(const fs::path& root, std::string_view id) {
  const auto [source, index] = sampleParts(id);
  return root / "logs" / ("source-" + std::string(source)) / (slotName(index) + ".log");
}

std::pair<Json, Json> readBatch(const fs::path& output) {
  const auto root = rootPath(output);
  requirePlain(root, fs::file_type::directory);
  auto manifest = readJson(root / "batch.json", kManifestLimits);
  const auto ranges = sourceRanges(manifest);
  auto progress = readProgress(root, manifest, ranges);
  if (progress.at("state") == "running") {
    const BatchLock probe(root);
    if (probe.acquired()) {
      progress = readProgress(root, manifest, ranges);
      if (progress.at("state") == "running") {
        progress["state"] = "interrupted";
        progress.erase("runToken");
      }
    }
  }
  return {std::move(manifest), std::move(progress)};
}

bool requestCancel(const fs::path& output) {
  const auto root = rootPath(output);
  const auto observed = readBatch(root).second;
  if (observed.at("state") != "running") return false;
  const auto token = stringField(observed, "runToken");
  const BatchLock control(root, BatchLock::Mode::Control);
  const auto progress = readBatch(root).second;
  if (progress.at("state") != "running" || stringField(progress, "runToken") != token) return false;
  const auto marker = cancellationMarker(root, token);
  if (entryType(marker) == fs::file_type::not_found) {
    try {
      util::writeFileAtomically(marker, "", util::AtomicFilePublication::CreateNew);
    } catch (const std::runtime_error& error) {
      if (entryType(marker) == fs::file_type::not_found)
        throw CaptureError(ErrorCode::Io, "cannot request capture cancellation: " + std::string(error.what()));
    }
  }
  requirePlain(marker, fs::file_type::regular);
  return true;
}

bool cancellationPending(const fs::path& output, const Json& progress) {
  const auto token = stringField(progress, "runToken");
  if (stringField(progress, "state") != "running" || !validToken(token)) return false;
  const auto marker = cancellationMarker(output, token);
  const auto type = entryType(marker);
  if (type == fs::file_type::not_found) return false;
  if (type != fs::file_type::regular) invalidResult("invalid cancellation marker: " + util::pathToUtf8(marker));
  return true;
}

BatchState::BatchState(const fs::path& output, Json manifest, bool create)
    : root_(rootPath(output)), manifest_(std::move(manifest)), ranges_(sourceRanges(manifest_)) {
  // Reject an unresumable manifest before creating a directory or a checkpoint.
  const auto manifestPath = root_ / "batch.json";
  const auto encoded = create ? encodeJson(manifestPath, manifest_, kManifestLimits) : std::string{};
  if (create) (void) ensureDirectory(root_, true);
  else requirePlain(root_, fs::file_type::directory);
  const auto checkpoint = root_ / "progress.json";
  // A completed batch can still be verified without writing to its directory.
  const bool complete = !create && entryType(checkpoint) == fs::file_type::regular &&
      stringField(readJson(checkpoint, kProgressLimits), "state") == "complete";
  std::optional<BatchLock> control;
  if (!create && !complete) control.emplace(root_, BatchLock::Mode::Control);
  // Initialization failures release the writer before releasing control.
  auto writer = std::make_unique<BatchLock>(root_, create ? BatchLock::Mode::CreateWriter : BatchLock::Mode::OpenWriter);
  if (!writer->acquired())
    throw CaptureError(ErrorCode::Conflict, "another process is writing this batch: " + util::pathToUtf8(root_));
  if (create) {
    progress_ = initialProgress();
    writeJson(checkpoint, encodeJson(checkpoint, progress_, kProgressLimits), util::AtomicFilePublication::CreateNew);
    writeJson(manifestPath, encoded, util::AtomicFilePublication::CreateNew);
    flushEntry(root_.parent_path(), true);
  } else {
    const auto recorded = readJson(root_ / "batch.json", kManifestLimits);
    checkSchema(recorded, kBatchSchema, "batch manifest");
    if (captureTarget(recorded) != captureTarget(manifest_))
      throw CaptureError(ErrorCode::Conflict, "batch capture target differs from the recorded batch; use the same headless setting");
    if (recorded != manifest_)
      throw CaptureError(ErrorCode::Conflict, "batch recipe, input fingerprints, or renderer build differ from the recorded batch");
    progress_ = readProgress(root_, manifest_, ranges_);
    if (complete && progress_.at("state") != "complete")
      throw CaptureError(ErrorCode::Conflict, "completed batch checkpoint changed while opening it");
    // Claim a fresh run identity before verifying an interrupted checkpoint.
    // Keeping it through reconciliation makes cancellation target this writer.
    if (progress_.at("state") == "running") startWithControlLock();
  }
  writer_ = std::move(writer);
}

BatchState::~BatchState() = default;

void BatchState::advance(const Json& changes) {
  auto progress = progress_;
  progress.update(changes);
  if (progress.at("state") != "running") progress.erase("runToken");
  checkProgress(progress, manifest_, ranges_);
  const auto path = root_ / "progress.json";
  writeJson(path, encodeJson(path, progress, kProgressLimits));
  progress_ = std::move(progress);
}

void BatchState::start() {
  const BatchLock control(root_, BatchLock::Mode::Control);
  startWithControlLock();
}

void BatchState::startWithControlLock() {
  const std::string previous(stringField(progress_, "runToken"));
  advance({{"state", "running"}, {"current", nullptr}, {"diagnostic", nullptr}, {"runToken", newToken()}});
  removeCancellationMarker(root_, previous);
}

void BatchState::startSample(std::string_view id) {
  if (progress_.at("state") != "running" || !progress_.at("current").is_null())
    invalidResult("the batch is not ready to start a sample");
  if (ordinal(ranges_, id) != progress_.at("completed").get<std::size_t>())
    invalidResult("sample does not match the next in the batch");
  advance({{"current", id}});
}

fs::path BatchState::prepareLog(std::string_view id) {
  if (progress_.at("state") != "running" || stringField(progress_, "current") != id)
    invalidResult("log does not match the running batch sample");
  auto log = logPath(root_, id);
  (void) ensureDirectory(log.parent_path().parent_path());
  (void) ensureDirectory(log.parent_path());
  if (entryType(log) != fs::file_type::not_found) requirePlain(log, fs::file_type::regular);
  return log;
}

std::size_t BatchState::publishedCount() const {
  const auto samples = root_ / "samples";
  if (entryType(samples) == fs::file_type::not_found) return 0;
  requirePlain(samples, fs::file_type::directory);
  std::size_t count = 0;
  for (const auto& entry : fs::directory_iterator(samples)) {
    requirePlain(entry.path(), fs::file_type::directory);
    const auto directory = util::pathToUtf8(entry.path().filename());
    const auto source = directory.starts_with("source-") ? ranges_.find(std::string_view(directory).substr(7)) : ranges_.end();
    if (source == ranges_.end()) invalidResult("unexpected source output in batch: " + directory);
    for (const auto& item : fs::directory_iterator(entry.path())) {
      requirePlain(item.path(), fs::file_type::directory);
      const auto name = util::pathToUtf8(item.path().filename());
      std::size_t index{};
      const auto end = name.data() + name.size();
      const auto parsed = std::from_chars(name.data(), end, index);
      if (name.size() != 8 || parsed.ec != std::errc{} || parsed.ptr != end || index >= source->second.second)
        invalidResult("unexpected sample output in batch: " + util::pathToUtf8(item.path()));
      ++count;
    }
  }
  return count;
}

void BatchState::reconcile(const Recipe& recipe) {
  const auto completed = progress_.at("completed").get<std::size_t>();
  const auto total = manifest_.at("sampleCount").get<std::size_t>();
  const auto observed = publishedCount();
  const auto state = stringField(progress_, "state");
  const bool recoverable = (state == "running" || state == "failed") && completed < total;
  if (observed < completed || observed > completed + recoverable)
    invalidResult("published samples do not match the checkpointed batch prefix");
  auto build = progress_.at("rendererBuild");
  const auto& executable = manifest_.at("renderer").at("executable");
  const bool headless = captureTarget(manifest_) == "offscreen";
  for (std::size_t index = 0; index < observed; ++index) {
    const auto id = recipe.sampleId(static_cast<uint32_t>(index));
    const auto output = samplePath(root_, id);
    if (entryType(output) != fs::file_type::directory)
      invalidResult("missing sample in the published batch prefix: " + id);
    const auto receipt = verifyPublishedSample(output, recipe.sample(id), executable, headless);
    const auto& actual = receipt.at("renderer").at("build");
    if (index == 0 && completed == 0) build = actual;
    else if (actual != build) invalidResult("renderer build changed in published sample " + id);
  }
  // A process can die after the directory rename, before recording its checkpoint.
  if (observed > completed) advance({{"completed", observed}, {"current", nullptr}, {"rendererBuild", build}});
}

const Json& BatchState::receiptBuild(const Json& receipt) const {
  const auto id = stringField(receipt, "sampleId");
  if (progress_.at("state") != "running" || id.empty() || id != stringField(progress_, "current"))
    invalidResult("sample receipt does not match the running batch sample");
  const auto& build = fieldOrNull(fieldOrNull(receipt, "renderer"), "build");
  const auto& prior = progress_.at("rendererBuild");
  if (!validRendererBuild(build) || (!prior.is_null() && build != prior))
    invalidResult("renderer build changed during batch capture");
  return build;
}

void BatchState::publishSample(const fs::path& staging, std::string_view id, const Json& receipt) {
  const auto& build = receiptBuild(receipt);
  if (progress_.at("rendererBuild").is_null()) {
    // The first sample supplies the build metadata. Check that the next
    // checkpoint can contain it before publishing the sample directory.
    auto next = progress_;
    next["rendererBuild"] = build;
    next["current"] = nullptr;
    next["completed"] = 1;
    (void) encodeJson(root_ / "progress.json", next, kProgressLimits);
  }
  if (id != stringField(receipt, "sampleId")) invalidResult("sample output does not match the running batch sample");
  const auto output = samplePath(root_, id);
  requirePlain(staging, fs::file_type::directory);
  std::size_t count = 0;
  for (const auto& entry : fs::directory_iterator(staging)) {
    const auto name = util::pathToUtf8(entry.path().filename());
    if (name != kSampleReceipt && !std::ranges::contains(datasetFiles, name))
      invalidResult("staged sample contains an unexpected file: " + util::pathToUtf8(entry.path()));
    requirePlain(entry.path(), fs::file_type::regular);
    ++count;
  }
  if (count != datasetFiles.size() + 1) invalidResult("staged sample has missing files");
  for (const auto name : datasetFiles) flushEntry(staging / name, false);
  flushEntry(staging / kSampleReceipt, false);
  flushEntry(staging, true);
  for (const auto& parent : {output.parent_path().parent_path(), output.parent_path()}) {
    if (ensureDirectory(parent)) flushEntry(parent.parent_path(), true);
  }
  publishDirectory(staging, output);
  flushEntry(output.parent_path(), true);
}

void BatchState::commitSample(const Json& receipt) {
  const auto& build = receiptBuild(receipt);
  requirePlain(samplePath(root_, stringField(receipt, "sampleId")) / kSampleReceipt, fs::file_type::regular);
  advance({{"completed", progress_.at("completed").get<std::size_t>() + 1}, {"current", nullptr}, {"rendererBuild", build}});
}

void BatchState::finish(std::string_view state, Json diagnostic, std::stop_token stop) {
  if (state != "complete" && state != "cancelled" && state != "failed")
    invalidResult("invalid terminal batch state: " + std::string(state));
  // Keep the final cancellation check and terminal publication indivisible
  // to external requesters. The writer lease stays held during rendering.
  const BatchLock control(root_, BatchLock::Mode::Control);
  if (state == "complete" && (stop.stop_requested() || cancelRequested())) state = "cancelled";
  const std::string token(stringField(progress_, "runToken"));
  advance({{"state", state}, {"current", nullptr}, {"diagnostic", std::move(diagnostic)}});
  removeCancellationMarker(root_, token);
}

bool BatchState::cancelRequested() const {
  return cancellationPending(root_, progress_);
}

} // namespace container::capture::detail
