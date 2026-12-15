#include "Container/utility/Platform.h"
#include "Container/utility/ReviewHandoff.h"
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
    "       ReviewProjectValidator [--trusted-metadata] [--exclude-media] --preview-handoff FILE.vsrproject\n"
    "       ReviewProjectValidator [--trusted-metadata] [--exclude-media] --collect-handoff FILE.vsrproject NEW_FOLDER\n"
    "       ReviewProjectValidator [--trusted-metadata] --verify-handoff FOLDER\n"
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

Json Digest(const std::optional<ContentFingerprint>& value) {
  if (!value) return nullptr;
  return {{"sha256", value->digest}, {"byteSize", value->byteSize}};
}

int Handoff(const fs::path& action, const fs::path& input, bool media, const fs::path& destination) {
  const bool verify = action == "--verify-handoff";
  Json output{{"schema", "container.review-handoff-report"}, {"version", 1},
              {"action", pathToUtf8(action).substr(2)}};
  int code = 1;
  try {
    if (verify) {
      auto report = VerifyReviewHandoff(input);
      output["valid"] = report.valid;
      output["complete"] = report.complete;
      output["totalBytes"] = report.totalBytes;
      output["diagnostics"] = std::move(report.diagnostics);
      if (report.valid) code = 0;
    } else {
      const auto plan = PreviewReviewHandoff(input, media);
      output["ready"] = plan.ready;
      output["complete"] = plan.complete;
      output["totalBytes"] = plan.totalBytes;
      output["includeMedia"] = plan.includeMedia;
      output["projectVersion"] = plan.projectVersion;
      output["diagnostics"] = plan.diagnostics;
      auto& files = output["files"] = Json::array();
      for (const auto& file : plan.files) {
        files.push_back({{"pointer", file.pointer}, {"kind", file.kind},
                         {"original", pathToUtf8(file.original)}, {"destination", file.destination},
                         {"included", file.included}, {"required", file.required},
                         {"fingerprint", Digest(file.fingerprint)}, {"expected", Digest(file.expected)},
                         {"status", ReviewHandoffStatusName(file.status)}, {"diagnostic", file.diagnostic}});
      }
      if (plan.ready) {
        if (action == "--collect-handoff")
          output["project"] = pathToUtf8(CollectReviewHandoff(plan, destination));
        code = 0;
      }
    }
  } catch (const std::exception& error) {
    output[verify ? "valid" : "ready"] = false;
    output["complete"] = false;
    output["diagnostics"] = Json::array({error.what()});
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
  bool inspect = false, media = true;
  for (int i = 1; i < count - 1; ++i) {
    const fs::path flag(args[i]);
    const bool collect = flag == "--collect-handoff";
    if (flag == "--inspect-local" && !inspect) inspect = true;
    else if (flag == "--trusted-metadata" && !trustedMetadataLaunch) trustedMetadataLaunch = true;
    else if (flag == "--exclude-media" && media) media = false;
    else if (!inspect && (collect || flag == "--preview-handoff" || (media && flag == "--verify-handoff")) &&
             count == i + (collect ? 3 : 2) && !pathToUtf8(args[i + 1]).starts_with("--") &&
             (!collect || !pathToUtf8(args[i + 2]).starts_with("--")))
      return Handoff(flag, args[i + 1], media, collect ? fs::path(args[i + 2]) : fs::path{});
    else {
      std::cerr << kUsage;
      return 64;
    }
  }
  if (count < 2 || !media || pathToUtf8(args[count - 1]).starts_with("--")) {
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
