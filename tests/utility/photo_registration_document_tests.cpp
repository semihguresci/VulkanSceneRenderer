#include "Container/utility/PhotoRegistrationDocument.h"

#include "Container/utility/AtomicFile.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace container::util {
namespace {

namespace fs = std::filesystem;

std::string Text(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

class PhotoRegistrationDocumentTests : public testing::Test {
 protected:
  void SetUp() override {
    root = fs::temp_directory_path() / ("container-photo-registration-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ownsRoot = fs::create_directory(root);
    ASSERT_TRUE(ownsRoot);
    original = root / "original";
    photo = original / "source" / "photo.png";
    model = original / "source" / "building.ifc";
    manifest = original / "review" / "placement.vsrphotoregistration";
    fs::create_directories(photo.parent_path());
    fs::create_directories(manifest.parent_path());
    writeFileAtomically(photo, "photograph revision");
    writeFileAtomically(model, "IFC geometry revision A");
  }

  void TearDown() override {
    if (ownsRoot) {
      std::error_code error;
      fs::remove_all(root, error);
    }
  }

  PhotoRegistrationDocument document() const {
    PhotoRegistrationDocument result{.photo = {photo, FingerprintFileContent(photo)},
        .model = {model, FingerprintFileContent(model)},
        .calibration = {.width = 1800, .height = 1200, .fx = 1300, .fy = 1250, .cx = 905, .cy = 606,
                        .nearMeters = .03, .farMeters = 35.0,
                        .distortion = robotics::SensorCameraDistortion{.k1 = -.03, .p2 = .004}}};
    const std::array<glm::dvec3, 8> landmarks{{{-.7, -.5, -4}, {.7, -.5, -4}, {.7, .5, -4}, {-.7, .5, -4},
                                             {.35, -.15, -3}, {-.35, .15, -5}, {-.1, .6, -6}, {.3, -.65, -4}}};
    for (size_t index = 0; index < landmarks.size(); ++index) {
      const auto predicted = robotics::projectPhotoLandmark(result.calibration, result.fit.projectFromCamera,
                                                            landmarks[index]).value();
      const bool checkOnly = index == 7;
      const double error = index == 6 ? 14.0 : checkOnly ? .25 : 0.0;
      result.points.push_back({landmarks[index], predicted + glm::dvec2(error, 0), checkOnly});
      result.landmarkIds.push_back("IfcWall occurrence #" + std::to_string(index + 54));
      result.fit.residuals.push_back({predicted, error, index < 6, true});
    }
    result.fit.inlierCount = 6;
    result.fit.checkRmsPixels = .25;
    return result;
  }

  fs::path root, original, photo, model, manifest;
  bool ownsRoot{};
};

TEST_F(PhotoRegistrationDocumentTests, RelocatesFilesAndPreservesPoseAndExactEvidence) {
  auto saved = document();
  SavePhotoRegistrationDocument(manifest, saved);
  const auto json = Text(manifest);
  EXPECT_NE(json.find("../source/photo.png"), std::string::npos);
  EXPECT_NE(json.find("../source/building.ifc"), std::string::npos);
  EXPECT_NE(json.find("\"cameraAxes\": \"rightUpBack\""), std::string::npos);

  const auto moved = root / "moved";
  fs::rename(original, moved);
  const auto reopened = LoadPhotoRegistrationDocument(moved / "review" / manifest.filename());
  saved.photo.path = moved / "source" / photo.filename();
  saved.model.path = moved / "source" / model.filename();
  EXPECT_EQ(reopened.photo, saved.photo);
  EXPECT_EQ(reopened.model, saved.model);
  EXPECT_NO_THROW(ValidatePhotoRegistrationAssets(reopened));
  EXPECT_EQ(reopened.landmarkIds, saved.landmarkIds);
  EXPECT_EQ(reopened.calibration.width, saved.calibration.width);
  ASSERT_TRUE(reopened.calibration.distortion);
  EXPECT_EQ(reopened.calibration.distortion->p2, saved.calibration.distortion->p2);
  EXPECT_EQ(reopened.fit.projectFromCamera, saved.fit.projectFromCamera);
  EXPECT_EQ(reopened.fit.inlierCount, 6);
  EXPECT_EQ(reopened.fit.checkRmsPixels, .25);
  EXPECT_FALSE(reopened.fit.residuals[6].inlier);
  EXPECT_EQ(reopened.fit.residuals[6].errorPixels, 14.0);
  EXPECT_TRUE(reopened.points.back().checkOnly);
  EXPECT_FALSE(reopened.fit.residuals.back().inlier);
}

TEST_F(PhotoRegistrationDocumentTests, RejectsStaleAssetsAndInconsistentResidualsWithoutReplacingSourceFiles) {
  const auto originalDocument = document();
  SavePhotoRegistrationDocument(manifest, originalDocument);
  const auto unchanged = Text(manifest);

  auto invalid = originalDocument;
  invalid.fit.residuals.back().errorPixels = 3.0;
  EXPECT_THROW(SavePhotoRegistrationDocument(manifest, invalid), std::invalid_argument);
  EXPECT_EQ(Text(manifest), unchanged);
  invalid = originalDocument;
  invalid.landmarkIds.pop_back();
  EXPECT_THROW(SavePhotoRegistrationDocument(manifest, invalid), std::invalid_argument);
  EXPECT_EQ(Text(manifest), unchanged);

  writeFileAtomically(model, "IFC geometry revision B");
  ASSERT_EQ(fs::file_size(model), originalDocument.model.fingerprint.byteSize);
  EXPECT_THROW(ValidatePhotoRegistrationAssets(LoadPhotoRegistrationDocument(manifest)), std::invalid_argument);
  EXPECT_THROW(SavePhotoRegistrationDocument(manifest, originalDocument), std::invalid_argument);
  EXPECT_EQ(Text(manifest), unchanged);
  EXPECT_EQ(Text(photo), "photograph revision");
  EXPECT_EQ(Text(model), "IFC geometry revision B");

  const auto protectedSource = original / "source" / "do-not-overwrite.vsrphotoregistration";
  writeFileAtomically(protectedSource, "existing model source bytes");
  auto aliasesSource = originalDocument;
  aliasesSource.model = {protectedSource, FingerprintFileContent(protectedSource)};
  EXPECT_THROW(SavePhotoRegistrationDocument(protectedSource, aliasesSource), std::invalid_argument);
  EXPECT_EQ(Text(protectedSource), "existing model source bytes");
}

TEST_F(PhotoRegistrationDocumentTests, RejectsCorruptPoseStatisticsAndOversizedInput) {
  SavePhotoRegistrationDocument(manifest, document());
  auto bytes = Text(manifest);
  constexpr std::string_view statistic = "\"inlierCount\": 6";
  const auto offset = bytes.find(statistic);
  ASSERT_NE(offset, std::string::npos);
  bytes.replace(offset, statistic.size(), "\"inlierCount\": 7");
  writeFileAtomically(manifest, bytes);
  EXPECT_THROW((void)LoadPhotoRegistrationDocument(manifest), std::invalid_argument);

  writeFileAtomically(manifest, std::string(512 * 1024 + 1, ' '));
  EXPECT_THROW((void)LoadPhotoRegistrationDocument(manifest), std::invalid_argument);
}

} // namespace
} // namespace container::util
