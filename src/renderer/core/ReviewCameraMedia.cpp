#include "ReviewCameraMedia.h"

#include "Container/media/VideoPlayback.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <numeric>
#include <stdexcept>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
using Kind = util::ReviewSceneAssetKind;
using Reader = video::CameraSessionReader;

constexpr auto minTicks = (std::numeric_limits<int64_t>::min)();
constexpr auto maxTicks = (std::numeric_limits<int64_t>::max)();
constexpr auto minTimeMagnitude = uint64_t(maxTicks) + 1;

uint64_t magnitude(int64_t value) {
  return value < 0 ? uint64_t(0) - uint64_t(value) : uint64_t(value);
}

uint64_t roundedNanosecondMagnitude(int64_t pts, video::TimeBase clock) {
  constexpr auto overflow = (std::numeric_limits<uint64_t>::max)();
  const auto numerator = uint64_t(clock.numerator) * 1'000'000'000;
  const auto denominator = uint64_t(clock.denominator);
  const auto ticks = magnitude(pts);
  const auto whole = ticks / denominator;
  const auto remainder = ticks % denominator;
  // Split both products before multiplying and round half away from zero.
  const auto sub = remainder * (numerator / denominator) +
      (remainder * (numerator % denominator) + denominator / 2) / denominator;
  if (whole > (overflow - sub) / numerator) return overflow;
  return whole * numerator + sub;
}

bool videoFilePath(const fs::path& path) {
  auto extension = util::pathToUtf8(path.extension());
  std::ranges::transform(extension, extension.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return extension == ".mp4" || extension == ".mkv";
}

std::shared_ptr<const Reader> archive(const fs::path& manifest) {
  if (manifest.filename() != "session.json")
    throw std::invalid_argument("Choose a camera session directory or its session.json manifest.");
  auto catalog = std::make_shared<const Reader>(manifest.parent_path());
  if (!catalog->finalized())
    throw std::runtime_error("Finish recording before saving the session in a project.");
  return catalog;
}

std::vector<fs::path> sortedFiles(const Reader& catalog) {
  auto files = catalog.committedFiles();
  std::ranges::sort(files);
  return files;
}

void rejectChangedFiles(const util::ReviewSceneAsset& asset, std::stop_token stop) {
  const auto status = util::InspectReviewProjectSource(
      {.key = asset.id, .path = asset.path, .fingerprint = asset.fingerprint, .dependencies = asset.dependencies}, {}, stop);
  if (status.status != util::ReviewProjectSourceStatus::Identical)
    throw ReviewCameraAssetUnavailable(status.status,
        status.message.empty() ? "Recorded media could not be verified." : status.message);
}

} // namespace

PreparedReviewCameraAsset prepareReviewCameraAsset(const fs::path& path, std::stop_token stop) {
  if (path.empty()) throw std::invalid_argument("Choose a recording or camera session.");
  util::checkModelImportCancellation(stop);
  auto fullPath = fs::absolute(path).lexically_normal();
  if (fs::is_directory(fullPath)) fullPath /= "session.json";
  PreparedReviewCameraAsset prepared;
  auto& asset = prepared.asset;
  asset.path = fullPath;
  if (fullPath.filename() == "session.json") {
    asset.kind = Kind::CameraSession;
    asset.fingerprint = util::FingerprintFileContent(fullPath, stop);
    prepared.catalog = archive(fullPath);
    for (const auto& file : sortedFiles(*prepared.catalog)) {
      util::checkModelImportCancellation(stop);
      asset.dependencies.push_back({file, util::FingerprintFileContent(fullPath.parent_path() / file, stop)});
    }
    if (asset.fingerprint != util::FingerprintFileContent(fullPath, stop))
      throw std::runtime_error("The camera session changed during verification. Open it again.");
  } else {
    if (!videoFilePath(fullPath)) throw std::invalid_argument("Choose a local MP4, Matroska, or camera session.");
    if (!fs::is_regular_file(fullPath)) throw std::invalid_argument("Choose a regular recording file.");
    asset.kind = Kind::VideoFile;
    asset.fingerprint = util::FingerprintFileContent(fullPath, stop);
  }
  asset.id = "recording-" + util::ReviewSceneAssetRevision(asset).digest;
  return prepared;
}

PreparedReviewCameraAsset openReviewCameraAsset(const util::ReviewSceneAsset& asset, std::stop_token stop) {
  if (asset.kind != Kind::VideoFile && asset.kind != Kind::CameraSession)
    throw std::invalid_argument("Choose a recorded camera asset.");
  rejectChangedFiles(asset, stop);
  util::checkModelImportCancellation(stop);
  PreparedReviewCameraAsset opened{.asset = asset};
  if (asset.kind == Kind::CameraSession) {
    opened.catalog = archive(asset.path);
    std::vector<fs::path> expected;
    expected.reserve(asset.dependencies.size());
    for (const auto& dependency : asset.dependencies) expected.push_back(dependency.path.lexically_normal());
    std::ranges::sort(expected);
    if (expected != sortedFiles(*opened.catalog))
      throw ReviewCameraAssetUnavailable(util::ReviewProjectSourceStatus::Changed,
          "The camera session's committed media inventory changed.");
    if (asset.fingerprint != util::FingerprintFileContent(asset.path, stop))
      throw std::runtime_error("The camera session changed during verification. Open it again.");
  }
  return opened;
}

std::optional<int64_t> reviewCameraTimeNs(std::optional<int64_t> pts, video::TimeBase clock) {
  if (!pts || *pts == minTicks || clock.numerator <= 0 || clock.denominator <= 0) return {};
  const auto ns = roundedNanosecondMagnitude(*pts, clock);
  if (*pts < 0 && ns == minTimeMagnitude) return minTicks;
  if (ns > uint64_t(maxTicks)) return {};
  return *pts < 0 ? -int64_t(ns) : int64_t(ns);
}

std::optional<int64_t> reviewCameraPlaybackTimeNs(const video::PlaybackSnapshot& snapshot) {
  if (!snapshot.playbackPosition || !snapshot.description) return {};
  const auto& position = *snapshot.playbackPosition;
  const auto frameNs = reviewCameraTimeNs(position.framePts, snapshot.description->timeBase);
  if (!frameNs) return {};
  // The unsigned distance to INT64_MAX also handles negative frame timestamps.
  const auto start = static_cast<uint64_t>(*frameNs);
  if (position.nanosecondsAfterFrame > static_cast<uint64_t>(maxTicks) - start) return {};
  return static_cast<int64_t>(start + position.nanosecondsAfterFrame);
}

std::optional<ReviewCameraSeekTarget> reviewCameraSeekAt(int64_t ns, video::TimeBase clock) {
  if (clock.numerator <= 0 || clock.denominator <= 0) return {};
  const auto requested = magnitude(ns);
  const auto atOrBefore = [&](int64_t pts) {
    if ((pts < 0) != (ns < 0)) return pts < 0;
    const auto rounded = roundedNanosecondMagnitude(pts, clock);
    return ns < 0 ? rounded >= requested : rounded <= requested;
  };
  // Use the rounded nanoseconds already stored in review projects as the
  // boundary so a saved frame with a fractional-nanosecond tick reopens.
  auto lower = minTicks + 1; // INT64_MIN is the missing-PTS sentinel.
  auto upper = maxTicks;
  if (!atOrBefore(lower) || (ns >= 0 && requested > roundedNanosecondMagnitude(upper, clock))) return {};
  while (lower < upper) {
    const auto middle = std::midpoint(upper, lower);
    if (atOrBefore(middle)) lower = middle;
    else upper = middle - 1;
  }
  const auto rounded = roundedNanosecondMagnitude(lower, clock);
  // The preceding tick can lie just below the signed nanosecond range.
  const auto tickNs = lower < 0 ? uint64_t{0} - rounded : rounded;
  return ReviewCameraSeekTarget{lower, static_cast<uint64_t>(ns) - tickNs};
}

} // namespace container::renderer
