#include "ReviewCameraMedia.h"

#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
using Kind = util::ReviewSceneAssetKind;
using Reader = video::CameraSessionReader;

std::optional<int64_t> integralCameraTime(long double value) {
  if (!std::isfinite(value) || value <= static_cast<long double>((std::numeric_limits<int64_t>::min)()) ||
      value >= static_cast<long double>((std::numeric_limits<int64_t>::max)())) return {};
  return std::llround(value);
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
  if (!pts || clock.numerator <= 0 || clock.denominator <= 0) return {};
  return integralCameraTime(static_cast<long double>(*pts) * 1'000'000'000 * clock.numerator / clock.denominator);
}

std::optional<int64_t> reviewCameraPtsAt(int64_t ns, video::TimeBase clock) {
  if (clock.numerator <= 0 || clock.denominator <= 0) return {};
  return integralCameraTime(static_cast<long double>(ns) * clock.denominator / (1'000'000'000.0L * clock.numerator));
}

} // namespace container::renderer
