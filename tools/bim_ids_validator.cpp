#include "Container/utility/BimIdsReport.h"

#include <filesystem>
#include <iostream>

namespace {

namespace ids = container::util::ids;
namespace fs = std::filesystem;

constexpr std::string_view kUsage =
    "Usage: BimIdsValidator MODEL.ifc REQUIREMENTS.ids [--report REPORT.json]\n"
    "Exit codes: 0 passed, 1 model failed, 2 invalid IDS or command line, "
    "3 unsupported evaluation, 4 file or model error.\n";

template <class Char>
int Run(int count, Char** args) {
  if (count == 2 && fs::path(args[1]) == "--help") {
    std::cout << kUsage;
    return 0;
  }
  const bool writeReport = count == 5 && fs::path(args[3]) == "--report";
  if (count != 3 && !writeReport) {
    std::cerr << kUsage;
    return 2;
  }
  try {
    const auto run = ids::ValidateFiles(fs::path(args[1]), fs::path(args[2]));
    if (writeReport) ids::WriteReport(fs::path(args[4]), run);
    else std::cout << ids::SerializeReport(run);
    switch (run.report.outcome) {
    case ids::Outcome::Pass: return 0;
    case ids::Outcome::Fail: return 1;
    case ids::Outcome::InvalidIds: return 2;
    case ids::Outcome::Unsupported: return 3;
    }
  } catch (const std::exception& error) {
    std::cerr << "BimIdsValidator: " << error.what() << '\n';
  }
  return 4;
}

} // namespace

#ifdef _WIN32
int wmain(int count, wchar_t** args) { return Run(count, args); }
#else
int main(int count, char** args) { return Run(count, args); }
#endif
