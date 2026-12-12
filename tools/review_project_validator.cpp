#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProject.h"
#include "../src/utility/MetadataPolicy.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <iostream>
#include <string_view>

namespace {
using namespace container::util;
using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr std::string_view kUsage =
    "Usage: ReviewProjectValidator [--trusted-metadata] [--inspect-local] FILE.vsrproject\n"
    "Use --trusted-metadata only for trusted files that exceed the default metadata limits.\n"
    "Exit codes: 0 valid, 1 local issues, 2 invalid manifest, 3 input error, 64 usage error.\n";

const char *StatusName(ReviewProjectLocalStatus status) {
  using Status = ReviewProjectLocalStatus;
  switch (status) {
    case Status::Identical: return "identical";
    case Status::Changed: return "changed";
    case Status::Missing: return "missing";
    case Status::Unreadable: return "unreadable";
    case Status::Available: return "available";
    case Status::Unresolved: return "unresolved";
  }
  throw std::logic_error("Unknown local inspection result");
}

int Report(const ReviewProjectValidation &result) {
  using Stage = ReviewProjectValidationStage;
  Json output{{"schema", "container.review-project-validation"}, {"version", 1},
              {"projectVersion", result.projectVersion ? Json(*result.projectVersion) : Json(nullptr)},
              {"manifestValid", result.manifestValid()}, {"inspected", result.inspected},
              {"checks", Json::array()}, {"diagnostics", Json::array()}};
  int code = 0;
  if (!result.manifestValid()) {
    const bool input = result.stage == Stage::Input;
    const char *phase = input ? "input" : result.stage == Stage::Structure ? "structure" : "semantic";
    output["diagnostics"].push_back({{"phase", phase}, {"pointer", result.pointer}, {"message", result.message}});
    code = input ? 3 : 2;
  }
  for (const auto &check : result.checks) {
    Json row{{"pointer", check.pointer}, {"status", StatusName(check.status)}, {"message", check.message}};
    if (!check.path.empty()) row["path"] = pathToUtf8(check.path);
    output["checks"].push_back(row);
    if (check.status != ReviewProjectLocalStatus::Identical && check.status != ReviewProjectLocalStatus::Available) {
      row["phase"] = "dependency";
      output["diagnostics"].push_back(std::move(row));
      code = 1;
    }
  }
  std::cout << output.dump(-1, ' ', false, Json::error_handler_t::replace) << '\n';
  return code;
}

template <typename Char>
int Run(int count, Char **args) {
  if (count == 2 && fs::path(args[1]) == "--help") {
    std::cout << kUsage;
    return 0;
  }
  bool inspect = false;
  for (int i = 1; i < count - 1; ++i) {
    if (fs::path(args[i]) == "--inspect-local" && !inspect) inspect = true;
    else if (fs::path(args[i]) == "--trusted-metadata" && !trustedMetadataLaunch) trustedMetadataLaunch = true;
    else {
      std::cerr << kUsage;
      return 64;
    }
  }
  if (count < 2 || pathToUtf8(args[count - 1]).starts_with("--")) {
    std::cerr << kUsage;
    return 64;
  }
  try {
    return Report(ValidateReviewProjectFile(args[count - 1], inspect));
  } catch (const std::exception &error) {
    ReviewProjectValidation failed;
    failed.message = error.what();
    return Report(failed);
  }
}
}  // namespace

#ifdef _WIN32
int wmain(int count, wchar_t **args) { return Run(count, args); }
#else
int main(int count, char **args) { return Run(count, args); }
#endif
