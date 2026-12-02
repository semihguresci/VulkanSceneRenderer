#include "Container/capture/LocalCapture.h"
#include "capture_runtime.h"

#include <charconv>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

namespace {

namespace capture = container::capture;
namespace fs = std::filesystem;

void printUsage() {
  std::cout << "capture_example validate RECIPE [--renderer FILE] [--api-version N]\n"
               "capture_example run|resume RECIPE --output DIRECTORY [--renderer FILE] [--api-version N]\n"
               "    [--validation] [--cancel-after N]\n"
               "capture_example inspect DIRECTORY [--samples]\n"
               "capture_example sample DIRECTORY SAMPLE_ID\n"
               "capture_example cancel DIRECTORY\n";
}

std::uint32_t positiveInteger(const fs::path& argument, const char* option) {
  const auto text = argument.string();
  std::uint32_t value{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value == 0) {
    throw std::invalid_argument(std::string{option} + " requires a positive integer");
  }
  return value;
}

int invoke(std::span<const fs::path> arguments) {
  if (arguments.empty() || (arguments.size() == 1 && arguments.front() == "--help")) {
    printUsage();
    return arguments.empty() ? 1 : 0;
  }

  const auto& command = arguments.front();
  if (command == "inspect") {
    const bool includeSamples = arguments.size() == 3 && arguments.back() == "--samples";
    if (arguments.size() != 2 && !includeSamples) {
      throw std::invalid_argument("inspect requires a batch directory and accepts --samples");
    }
    std::cout << capture::inspectBatch(arguments[1], includeSamples) << '\n';
    return 0;
  }
  if (command == "sample") {
    if (arguments.size() != 3) throw std::invalid_argument("sample requires a batch directory and sample ID");
    std::cout << capture::readSample(arguments[1], arguments[2].string()) << '\n';
    return 0;
  }
  if (command == "cancel") {
    if (arguments.size() != 2) throw std::invalid_argument("cancel requires a batch directory");
    const bool requested = capture::cancelBatch(arguments[1]);
    std::cout << (requested ? "{\"cancelRequested\":true}\n" : "{\"cancelRequested\":false}\n");
    return requested ? 0 : 1;
  }

  const bool validate = command == "validate";
  if (!validate && command != "run" && command != "resume") {
    throw std::invalid_argument("Unknown capture command. See --help");
  }
  if (arguments.size() < 2) throw std::invalid_argument("A recipe path is required");
  const auto& recipe = arguments[1];
  capture::Options options{.renderer = fs::path{installedRenderer}};
  fs::path output;
  std::uint32_t cancelAfter{};
  for (std::size_t index = 2; index < arguments.size(); ++index) {
    const auto& argument = arguments[index];
    if (argument == "--validation") {
      options.validation = true;
      continue;
    }
    if (argument != "--renderer" && argument != "--api-version" &&
        argument != "--output" && argument != "--cancel-after") {
      throw std::invalid_argument("Unknown capture option. See --help");
    }
    if (index + 1 == arguments.size()) throw std::invalid_argument("A capture option is missing its value");
    const auto& value = arguments[++index];
    if (argument == "--renderer") options.renderer = value;
    else if (argument == "--api-version") options.version = positiveInteger(value, "--api-version");
    else if (argument == "--output") output = value;
    else cancelAfter = positiveInteger(value, "--cancel-after");
  }

  if (validate) {
    if (!output.empty() || cancelAfter) {
      throw std::invalid_argument("--output and --cancel-after require run or resume");
    }
    std::cout << capture::validateRecipe(recipe, options) << '\n';
    return 0;
  }
  if (output.empty()) throw std::invalid_argument("run and resume require --output DIRECTORY");
  const auto mode = command == "resume" ? capture::RunMode::Resume : capture::RunMode::New;
  std::stop_source cancel;
  return capture::runBatch(recipe, output, options, mode, cancel.get_token(),
                           [&](const capture::Progress& progress) {
    std::cout << progress.json << '\n' << std::flush;
    if (cancelAfter && progress.completed >= cancelAfter) cancel.request_stop();
  });
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
  try {
    std::vector<fs::path> arguments;
    for (int i = 1; i < argc; ++i) arguments.emplace_back(argv[i]);
    return invoke(arguments);
  } catch (const capture::CaptureError& error) {
    std::cerr << capture::errorCodeName(error.code()) << " — " << error.what() << '\n';
    return 1;
  } catch (const std::exception& error) {
    std::cerr << "Capture failed. " << error.what() << '\n';
    return 1;
  }
}
