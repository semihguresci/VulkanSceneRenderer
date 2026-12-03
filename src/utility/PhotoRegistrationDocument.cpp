#include "Container/utility/PhotoRegistrationDocument.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"

#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace container::robotics;

constexpr std::string_view kFormat = "VulkanSceneRendererPhotoRegistration";
constexpr std::string_view kCameraAxes = "rightUpBack";
constexpr size_t kMaxDocumentBytes = 512 * 1024;
constexpr size_t kMaxPathBytes = 32768;
constexpr size_t kMaxLandmarkIdBytes = 1024;

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("Photo registration: " + std::string(reason));
}

std::string GenericPath(const fs::path& path) {
  const auto utf8 = path.generic_u8string();
  return {utf8.begin(), utf8.end()};
}

bool HasDrivePrefix(std::string_view text) {
  return text.size() >= 2 && text[1] == ':' &&
      ((text[0] >= 'a' && text[0] <= 'z') || (text[0] >= 'A' && text[0] <= 'Z'));
}

void ValidatePath(const fs::path& path) {
  const auto text = GenericPath(path);
  if (text.empty() || text.size() > kMaxPathBytes || path.filename().empty() ||
      path.filename() == "." || path.filename() == ".." ||
      std::ranges::any_of(text, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; }) ||
      ((path.has_root_path() || HasDrivePrefix(text)) && !path.is_absolute()))
    Invalid("expected a complete local path or a relative filename");
}

fs::path RegistrationFile(const fs::path& path) {
  ValidatePath(path);
  auto extension = GenericPath(path.extension());
  std::ranges::transform(extension, extension.begin(), [](char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
  });
  if (extension != ".vsrphotoregistration") Invalid("choose a .vsrphotoregistration file");
  return fs::absolute(path).lexically_normal();
}

void ValidateAsset(const PhotoRegistrationAsset& asset) {
  ValidatePath(asset.path);
  const auto& hash = asset.fingerprint.digest;
  if (!asset.fingerprint.byteSize || hash.size() != 64 || !std::ranges::all_of(hash, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
      })) Invalid("expected a nonempty file and a lowercase SHA-256 fingerprint");
}

void VerifyAsset(const PhotoRegistrationAsset& asset, std::string_view name) {
  ValidateAsset(asset);
  std::error_code error;
  if (!fs::is_regular_file(asset.path, error) || fs::file_size(asset.path, error) != asset.fingerprint.byteSize ||
      FingerprintFileContent(asset.path) != asset.fingerprint)
    Invalid(std::string(name) + " is missing or differs from the saved revision");
}

void Fields(const Json& value, size_t count) {
  if (!value.is_object() || value.size() != count) Invalid("unexpected JSON fields");
}

template <typename Integer>
Integer ReadUnsigned(const Json& value) {
  if (!value.is_number_unsigned() || value.get<uint64_t>() > std::numeric_limits<Integer>::max())
    Invalid("expected an unsigned integer in range");
  return value.get<Integer>();
}

double ReadNumber(const Json& value) {
  if (!value.is_number()) Invalid("expected a numeric field");
  const auto number = value.get<double>();
  if (!std::isfinite(number)) Invalid("expected a finite number");
  return number;
}

template <size_t Size>
std::array<double, Size> ReadNumbers(const Json& value) {
  if (!value.is_array() || value.size() != Size) Invalid("unexpected numeric array size");
  std::array<double, Size> result{};
  std::ranges::transform(value, result.begin(), ReadNumber);
  return result;
}

template <glm::length_t Size>
auto WriteVector(const glm::vec<Size, double>& vector) {
  std::array<double, Size> result{};
  std::copy_n(glm::value_ptr(vector), Size, result.begin());
  return result;
}

glm::dvec2 ReadPixel(const Json& value) {
  const auto coordinates = ReadNumbers<2>(value);
  return {coordinates[0], coordinates[1]};
}

Json WriteAsset(const PhotoRegistrationAsset& asset, const fs::path& directory) {
  const auto relative = asset.path.lexically_relative(directory);
  return {{"path", GenericPath(relative.empty() ? asset.path : relative)},
          {"byteSize", asset.fingerprint.byteSize}, {"sha256", asset.fingerprint.digest}};
}

PhotoRegistrationAsset ReadAsset(const Json& value, const fs::path& directory) {
  Fields(value, 3);
  const auto& encoded = value.at("path").get_ref<const std::string&>();
  if (encoded.size() > kMaxPathBytes || std::ranges::any_of(encoded, [](unsigned char ch) {
        return ch < 0x20 || ch == 0x7f;
      })) Invalid("invalid file path");
  const auto path = pathFromUtf8(encoded);
  ValidatePath(path);
  return {(directory / path).lexically_normal(),
          {value.at("sha256").get<std::string>(), ReadUnsigned<uint64_t>(value.at("byteSize"))}};
}

Json WriteCalibration(const SensorCameraSettings& settings) {
  Json distortion = nullptr;
  if (const auto& lens = settings.distortion)
    distortion = {lens->k1, lens->k2, lens->p1, lens->p2, lens->k3};
  return {{"width", settings.width}, {"height", settings.height}, {"fx", settings.fx}, {"fy", settings.fy},
          {"cx", settings.cx}, {"cy", settings.cy}, {"nearMetres", settings.nearMeters},
          {"farMetres", settings.farMeters}, {"distortion", std::move(distortion)}};
}

SensorCameraSettings ReadCalibration(const Json& value) {
  Fields(value, 9);
  SensorCameraSettings settings{.width = ReadUnsigned<uint32_t>(value.at("width")),
      .height = ReadUnsigned<uint32_t>(value.at("height")), .fx = ReadNumber(value.at("fx")),
      .fy = ReadNumber(value.at("fy")), .cx = ReadNumber(value.at("cx")), .cy = ReadNumber(value.at("cy")),
      .nearMeters = ReadNumber(value.at("nearMetres")), .farMeters = ReadNumber(value.at("farMetres"))};
  if (const auto& distortion = value.at("distortion"); !distortion.is_null()) {
    const auto coefficients = ReadNumbers<5>(distortion);
    settings.distortion = SensorCameraDistortion{
        coefficients[0], coefficients[1], coefficients[2], coefficients[3], coefficients[4]};
  }
  return settings;
}

bool Near(double observed, double expected) {
  return std::isfinite(observed) && std::isfinite(expected) &&
      std::abs(observed - expected) <= 1e-8 * std::max(1.0, std::abs(expected));
}

void ValidateDocument(const PhotoRegistrationDocument& document) {
  ValidateAsset(document.photo);
  ValidateAsset(document.model);
  const auto& settings = document.calibration;
  validatePhotoRegistrationCalibration(settings);
  if (!std::isfinite(settings.nearMeters) || !std::isfinite(settings.farMeters) ||
      settings.nearMeters <= 0 || settings.farMeters <= settings.nearMeters)
    Invalid("expected positive, ordered camera clip distances");
  const auto threshold = document.inlierThresholdPixels;
  if (!std::isfinite(threshold) || threshold <= 0 || threshold > 100)
    Invalid("inlier threshold must be in (0, 100] pixels");
  const auto& fit = document.fit;
  if (document.points.size() < kPhotoRegistrationMinFitPoints || document.points.size() > kPhotoRegistrationMaxPoints ||
      fit.residuals.size() != document.points.size() || document.landmarkIds.size() != document.points.size())
    Invalid("invalid landmark, label and residual counts");
  validateSensorCameraFrame({.worldFromCamera = fit.projectFromCamera});

  size_t inliers = 0, fitPoints = 0, checks = 0;
  double inlierNorm = 0, checkNorm = 0;
  for (size_t i = 0; i < document.points.size(); ++i) {
    const auto& point = document.points[i];
    if (!point.checkOnly) ++fitPoints;
    const auto& id = document.landmarkIds[i];
    if (id.empty() || id.size() > kMaxLandmarkIdBytes ||
        std::ranges::any_of(id, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; }))
      Invalid("landmark label is empty, too long, or contains control characters");
    if (!std::ranges::all_of(WriteVector(point.projectMetres), [](double value) { return std::abs(value) <= 1e12; }) ||
        !(point.imagePixel.x >= 0 && point.imagePixel.x < settings.width &&
          point.imagePixel.y >= 0 && point.imagePixel.y < settings.height))
      Invalid("landmark is outside the image grid or project coordinate range");
    const auto projected = projectPhotoLandmark(settings, fit.projectFromCamera, point.projectMetres);
    const auto& residual = fit.residuals[i];
    if (residual.projectable != projected.has_value()) Invalid("landmark projection availability does not match the pose");
    if (!projected) {
      if (residual.inlier || residual.errorPixels != 0 || residual.projectedPixel != glm::dvec2(0))
        Invalid("an unprojectable landmark cannot have a residual");
      continue;
    }
    const auto delta = *projected - point.imagePixel;
    const auto error = std::hypot(delta.x, delta.y);
    const bool inlier = !point.checkOnly && residual.errorPixels <= threshold;
    if (!Near(residual.projectedPixel.x, projected->x) || !Near(residual.projectedPixel.y, projected->y) ||
        residual.errorPixels < 0 || !Near(residual.errorPixels, error) || inlier != residual.inlier)
      Invalid("landmark residual does not match the saved pose and threshold");
    if (inlier) {
      ++inliers;
      inlierNorm = std::hypot(inlierNorm, error);
    }
    if (point.checkOnly) {
      ++checks;
      checkNorm = std::hypot(checkNorm, error);
    }
  }
  if (inliers < kPhotoRegistrationMinFitPoints || inliers <= fitPoints / 2 || inliers != fit.inlierCount ||
      fit.inlierRmsPixels < 0 ||
      !Near(fit.inlierRmsPixels, inlierNorm / std::sqrt(static_cast<double>(inliers))))
    Invalid("invalid aggregate fit residual");
  if (fit.checkRmsPixels.has_value() != (checks > 0) ||
      (checks && (*fit.checkRmsPixels < 0 || !Near(*fit.checkRmsPixels, checkNorm / std::sqrt(static_cast<double>(checks))))))
    Invalid("invalid aggregate held-out residual");
}

Json ReadDocument(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) Invalid("could not open the registration");
  std::string bytes(kMaxDocumentBytes + 1, '\0');
  input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (input.bad() || !input.eof() || input.gcount() <= 0 || static_cast<size_t>(input.gcount()) > kMaxDocumentBytes)
    Invalid("registration is empty, unreadable, or exceeds 512 KiB");
  bytes.resize(static_cast<size_t>(input.gcount()));
  return Json::parse(bytes, [](int depth, auto, auto&) {
    if (depth > 12) Invalid("registration JSON is too deeply nested");
    return true;
  });
}

} // namespace

PhotoRegistrationDocument LoadPhotoRegistrationDocument(const fs::path& path) {
  const auto file = RegistrationFile(path);
  try {
    const auto root = ReadDocument(file);
    Fields(root, 9);
    if (root.at("format").get_ref<const std::string&>() != kFormat || ReadUnsigned<uint32_t>(root.at("version")) != 1 ||
        root.at("cameraAxes").get_ref<const std::string&>() != kCameraAxes)
      Invalid("unsupported format, version or camera axes");
    PhotoRegistrationDocument document{.photo = ReadAsset(root.at("photo"), file.parent_path()),
        .model = ReadAsset(root.at("model"), file.parent_path()), .calibration = ReadCalibration(root.at("calibration")),
        .inlierThresholdPixels = ReadNumber(root.at("inlierThresholdPixels"))};
    const auto& fit = root.at("fit");
    Fields(fit, 4);
    auto& result = document.fit;
    const auto columns = ReadNumbers<16>(fit.at("projectFromCamera"));
    result.projectFromCamera = glm::make_mat4(columns.data());
    result.inlierCount = ReadUnsigned<size_t>(fit.at("inlierCount"));
    result.inlierRmsPixels = ReadNumber(fit.at("inlierRmsPixels"));
    if (const auto& check = fit.at("checkRmsPixels"); !check.is_null()) result.checkRmsPixels = ReadNumber(check);
    const auto& entries = root.at("landmarks");
    if (!entries.is_array() || entries.size() > kPhotoRegistrationMaxPoints) Invalid("invalid landmark list");
    for (const auto& entry : entries) {
      Fields(entry, 5);
      const auto coordinates = ReadNumbers<3>(entry.at("projectMetres"));
      document.points.push_back({{coordinates[0], coordinates[1], coordinates[2]}, ReadPixel(entry.at("imagePixel")),
                                entry.at("checkOnly").get<bool>()});
      document.landmarkIds.push_back(entry.at("id").get<std::string>());
      const auto& residual = entry.at("residual");
      Fields(residual, 4);
      result.residuals.push_back({.projectedPixel = ReadPixel(residual.at("projectedPixel")),
          .errorPixels = ReadNumber(residual.at("errorPixels")), .inlier = residual.at("inlier").get<bool>(),
          .projectable = residual.at("projectable").get<bool>()});
    }
    ValidateDocument(document);
    return document;
  } catch (const Json::exception&) {
    Invalid("invalid registration JSON");
  }
}

void ValidatePhotoRegistrationAssets(const PhotoRegistrationDocument& document) {
  VerifyAsset(document.photo, "Photo");
  VerifyAsset(document.model, "Model");
}

void SavePhotoRegistrationDocument(const fs::path& path, const PhotoRegistrationDocument& document) {
  const auto file = RegistrationFile(path);
  auto resolved = document;
  for (auto* asset : {&resolved.photo, &resolved.model}) {
    ValidateAsset(*asset);
    asset->path = (file.parent_path() / asset->path).lexically_normal();
    std::error_code error;
    if (asset->path == file || fs::equivalent(asset->path, file, error))
      Invalid("registration destination matches a source file");
  }
  ValidateDocument(resolved);
  ValidatePhotoRegistrationAssets(resolved);
  auto points = Json::array();
  for (size_t index = 0; index < resolved.points.size(); ++index) {
    const auto& point = resolved.points[index];
    const auto& residual = resolved.fit.residuals[index];
    points.push_back({{"id", resolved.landmarkIds[index]},
        {"projectMetres", WriteVector(point.projectMetres)}, {"imagePixel", WriteVector(point.imagePixel)},
        {"checkOnly", point.checkOnly}, {"residual", {{"projectedPixel", WriteVector(residual.projectedPixel)},
          {"errorPixels", residual.errorPixels}, {"inlier", residual.inlier}, {"projectable", residual.projectable}}}});
  }
  const auto& fit = resolved.fit;
  std::array<double, 16> pose{};
  std::copy_n(glm::value_ptr(fit.projectFromCamera), pose.size(), pose.begin());
  const Json root{{"format", kFormat}, {"version", 1}, {"cameraAxes", kCameraAxes},
      {"photo", WriteAsset(resolved.photo, file.parent_path())}, {"model", WriteAsset(resolved.model, file.parent_path())},
      {"calibration", WriteCalibration(resolved.calibration)}, {"landmarks", std::move(points)},
      {"inlierThresholdPixels", resolved.inlierThresholdPixels},
      {"fit", {{"projectFromCamera", pose}, {"inlierCount", fit.inlierCount}, {"inlierRmsPixels", fit.inlierRmsPixels},
                {"checkRmsPixels", fit.checkRmsPixels ? Json(*fit.checkRmsPixels) : Json(nullptr)}}}};
  const auto bytes = root.dump(2) + '\n';
  if (bytes.size() > kMaxDocumentBytes) Invalid("registration exceeds 512 KiB");
  writeFileAtomically(file, bytes);
}

} // namespace container::util
