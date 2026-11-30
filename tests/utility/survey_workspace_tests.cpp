#include "Container/utility/SurveyRegistration.h"

#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using namespace std::string_view_literals;

constexpr SiteMatrix kIdentity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
constexpr std::string_view kXyz = "450000.123456789 5400000.5 100\r\n"
                                  "450001 5400000.5 100\r\n"
                                  "450000.123456789 5400001 100\r\n"
                                  "450005 5400005 107\r\n";

std::string ReadText(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

class SurveyWorkspaceTests : public testing::Test {
 protected:
  void SetUp() override {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    temporary = fs::temp_directory_path() / ("vsr-survey-" + std::to_string(nonce));
    ownsTemporary = fs::create_directory(temporary);
    ASSERT_TRUE(ownsTemporary);
    original = temporary / "original";
    xyz = original / "survey" / pathFromUtf8("measured-\xc3\xa9" "tage.XYZ");
    ifc = original / "models" / "design.ifc";
    sidecar = original / "review" / "registration.vsrsurvey";
    fs::create_directories(xyz.parent_path());
    fs::create_directories(ifc.parent_path());
    fs::create_directories(sidecar.parent_path());
    Text(xyz, kXyz);
    Text(ifc, "Design IFC revision A");
  }

  void TearDown() override {
    std::error_code error;
    if (ownsTemporary) fs::remove_all(temporary, error);
  }

  static void Text(const fs::path& path, std::string_view value) {
    std::ofstream output(path, std::ios::binary);
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
    ASSERT_TRUE(output);
  }

  SurveyRegistration Registration() const {
    const auto cloud = ReadSurveyXyz(xyz);
    const SiteMatrix rigid{0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 12.000001, 0, 7.5, 1};
    return {.surveyPath = xyz, .surveyFingerprint = cloud.fingerprint,
        .target = {.ifcPath = ifc, .fingerprint = FingerprintFileContent(ifc),
                   .projectFromIfcMetres = kIdentity, .metresPerIfcUnit = 0.001},
        .profile = {.axes = SurveyAxisOrder::EastingNorthingHeight, .metresPerUnit = 1.0},
        .origin = cloud.samples[0].xyz, .projectFromRebasedMetres = rigid,
        .method = SurveyRegistrationMethod::LandmarkFit,
        .landmarks = {{0, {12.0, 0, 7.5}, false}, {1, {12.0, 0.875, 7.5}, false},
                      {2, {12.0, 0, 7.0}, false}, {3, {5.0, 4.875, 2.5}, true}},
        .visible = false};
  }

  fs::path temporary, original, xyz, ifc, sidecar;
  bool ownsTemporary{};
};

TEST_F(SurveyWorkspaceTests, ReadsEveryFinitePointAndFingerprintsTheExactByteStream) {
  constexpr std::string_view text = "\t\r\n +450000.123456789\t-0 6.25e6    255 0 128\r\n"
                                    "-.25 1. 09 7 55 022";
  Text(xyz, text);
  const auto cloud = ReadSurveyXyz(xyz);
  ASSERT_EQ(cloud.samples.size(), 2u);
  EXPECT_EQ(cloud.path, xyz);
  EXPECT_EQ(cloud.samples[0].xyz, (SitePoint{450000.123456789, -0.0, 6250000.0}));
  EXPECT_TRUE(std::signbit(cloud.samples[0].xyz[1]));
  EXPECT_EQ(cloud.samples[0].rgb, (std::array<uint8_t, 3>{255, 0, 128}));
  EXPECT_EQ(cloud.samples[1].xyz, (SitePoint{-0.25, 1.0, 9.0}));
  EXPECT_EQ(cloud.samples[1].rgb, (std::array<uint8_t, 3>{7, 55, 22}));
  EXPECT_EQ(cloud.fingerprint, FingerprintFileContent(xyz));
  EXPECT_EQ(cloud.fingerprint.byteSize, text.size());

  Text(xyz, kXyz);
  const auto uncolored = ReadSurveyXyz(xyz);
  ASSERT_EQ(uncolored.samples.size(), 4u);
  EXPECT_FALSE(uncolored.samples[0].rgb);
  EXPECT_FALSE(uncolored.samples[3].rgb);
  EXPECT_NE(uncolored.fingerprint, cloud.fingerprint);
}

TEST_F(SurveyWorkspaceTests, RejectsInvalidNumericRowsAndUnsupportedProfiles) {
  const std::array invalid{
      ""sv, " \r\n\t"sv, "x y z\n"sv, "1,2,3\n"sv, "1 2\n"sv, "1 2 3 4\n"sv,
      "1 2 3 4 5 6 7\n"sv, "1 2 3\n1 2 3 4 5 6\n"sv, "nan 2 3\n"sv,
      "1 -inf 2\n"sv, "1e999 2 3\n"sv, "1 2 3.2cm\n"sv, "1 2 3 256 0 0\n"sv,
      "1 2 3 10.0 0 0\n"sv, "1 2 3 -1 0 0\n"sv, "1 2 3\0\n"sv};
  for (const auto row : invalid) {
    SCOPED_TRACE(std::string(row));
    Text(xyz, row);
    EXPECT_THROW((void)ReadSurveyXyz(xyz), std::invalid_argument);
  }
  Text(xyz, std::string(256, ' ') + "1 2 3\n");
  EXPECT_THROW((void)ReadSurveyXyz(xyz), std::invalid_argument);
  EXPECT_THROW((void)ReadSurveyXyz(ifc), std::invalid_argument);
  Text(xyz, kXyz);
  std::stop_source cancelled;
  cancelled.request_stop();
  EXPECT_THROW((void)ReadSurveyXyz(xyz, cancelled.get_token()), ModelImportCancelled);
}

TEST_F(SurveyWorkspaceTests, SavesRelativeSourceReferencesAndMovesTheWorkspaceAsAUnit) {
  const auto expected = Registration();
  SaveSurveyRegistration(sidecar, expected);
  EXPECT_EQ(LoadSurveyRegistration(sidecar), expected);
  const auto text = ReadText(sidecar);
  EXPECT_NE(text.find("\"version\": 1"), std::string::npos);
  EXPECT_NE(text.find("../survey/measured-\xc3\xa9" "tage.XYZ"), std::string::npos);
  EXPECT_NE(text.find("../models/design.ifc"), std::string::npos);

  const auto moved = temporary / "relocated";
  fs::rename(original, moved);
  auto movedExpected = expected;
  movedExpected.surveyPath = moved / "survey" / xyz.filename();
  movedExpected.target.ifcPath = moved / "models" / ifc.filename();
  const auto reopened = LoadSurveyRegistration(moved / "review" / sidecar.filename());
  EXPECT_EQ(reopened, movedExpected);
  EXPECT_EQ(FingerprintFileContent(reopened.surveyPath), reopened.surveyFingerprint);
  EXPECT_EQ(FingerprintFileContent(reopened.target.ifcPath), reopened.target.fingerprint);
}

TEST_F(SurveyWorkspaceTests, ValidatesWitnessesLandmarkRolesAndBothRigidTransforms) {
  const auto expected = Registration();
  auto value = expected;
  value.landmarks[1].sampleIndex = value.landmarks[0].sampleIndex;
  EXPECT_THROW(ValidateSurveyRegistration(value), std::invalid_argument);
  value = expected;
  value.landmarks[2].checkOnly = true;
  EXPECT_THROW(ValidateSurveyRegistration(value), std::invalid_argument);
  value.method = SurveyRegistrationMethod::Manual;
  EXPECT_NO_THROW(ValidateSurveyRegistration(value));
  value = expected;
  value.projectFromRebasedMetres[1] = 2;
  EXPECT_THROW(ValidateSurveyRegistration(value), std::invalid_argument);
  value = expected;
  value.target.projectFromIfcMetres[0] = -1;
  EXPECT_THROW(ValidateSurveyRegistration(value), std::invalid_argument);
  value = expected;
  value.target.metresPerIfcUnit = 0;
  EXPECT_THROW(ValidateSurveyRegistration(value), std::invalid_argument);
  value = expected;
  value.origin[0] = std::numeric_limits<double>::quiet_NaN();
  EXPECT_THROW(ValidateSurveyRegistration(value), std::invalid_argument);
  value = expected;
  value.surveyFingerprint.digest[0] = 'A';
  EXPECT_THROW(ValidateSurveyRegistration(value), std::invalid_argument);
  value = expected;
  value.profile.axes = static_cast<SurveyAxisOrder>(-1);
  EXPECT_THROW(ValidateSurveyRegistration(value), std::invalid_argument);
}

TEST_F(SurveyWorkspaceTests, SidecarRejectsUnexpectedFieldsVersionsAndFieldTypes) {
  SaveSurveyRegistration(sidecar, Registration());
  const auto saved = ReadText(sidecar);
  const auto damaged = [&](std::string_view before, std::string_view after) {
    auto copy = saved;
    const auto at = copy.find(before);
    ASSERT_NE(at, std::string::npos);
    copy.replace(at, before.size(), after);
    Text(sidecar, copy);
    EXPECT_THROW((void)LoadSurveyRegistration(sidecar), std::invalid_argument);
  };
  damaged("\"version\": 1", "\"version\": 2");
  damaged("\"version\": 1", "\"version\": -1");
  damaged("\"visible\": false", "\"visible\": \"false\"");
  damaged("\"visible\": false", "\"visible\": false, \"visible\": true");
  damaged("\"visible\": false", "\"visible\": false, \"unknown\": 5");
  damaged("\"sampleIndex\": 0", "\"sampleIndex\": 0.0");
  damaged("\"landmark-fit\"", "\"unrecognized\"");
  damaged("easting-northing-height", "unknown-axes");
  damaged("../models/design.ifc", "C:design.ifc");
  Text(sidecar, std::string(128 * 1024 + 1, ' '));
  EXPECT_THROW((void)LoadSurveyRegistration(sidecar), std::invalid_argument);
}

TEST_F(SurveyWorkspaceTests, AtomicSaveRefusesAliasesOfBothMeasuredAndDesignedSources) {
  const auto value = Registration();
  for (const auto& input : {xyz, ifc}) {
    std::error_code error;
    fs::create_hard_link(input, sidecar, error);
    if (error) GTEST_SKIP() << "Cannot create a file alias in the test directory: " << error.message();
    const auto fingerprint = FingerprintFileContent(input);
    EXPECT_THROW(SaveSurveyRegistration(sidecar, value), std::invalid_argument);
    EXPECT_EQ(FingerprintFileContent(input), fingerprint);
    ASSERT_TRUE(fs::remove(sidecar));
  }
}

} // namespace
} // namespace container::util
