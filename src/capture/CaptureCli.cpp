#include "Container/capture/LocalCapture.h"
#include "Container/utility/Platform.h"
#include "CaptureDiagnostics.h"
#include "../utility/MetadataPolicy.h"
#include "ContainerBuildRevision.h"

#include <charconv>
#include <csignal>
#include <iostream>
#include <vector>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

using namespace container::capture;
using nlohmann::json;
namespace fs = std::filesystem;

volatile std::sig_atomic_t interrupted = 0;
void onInterrupt(int) { interrupted = 1; }

void help() {
  std::cout << "ContainerCapture version\n"
            << "ContainerCapture validate RECIPE [--renderer FILE] [--api-version N] [--windowed]\n"
            << "ContainerCapture diagnose --output REPORT.json [--recipe RECIPE] [--dataset-output DIRECTORY] [--renderer FILE]\n"
            << "ContainerCapture run|resume RECIPE --output DIRECTORY [--renderer FILE] [--api-version N]\n"
            << "    [--windowed] [--validation] [--cancel-after COMMITTED_SAMPLES]\n"
            << "ContainerCapture inspect DIRECTORY [--samples] [--api-version N]\n"
            << "ContainerCapture sample DIRECTORY SAMPLE_ID [--api-version N]\n"
            << "ContainerCapture cancel DIRECTORY [--api-version N]\n"
            << "For trusted input only, append --trusted-metadata to allow large metadata.\n";
}

[[noreturn]] void usage(const std::string& message) {
  throw CaptureError(ErrorCode::InvalidRecipe, message);
}

uint32_t natural(std::string_view value, std::string_view option) {
  uint32_t result = 0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
  if (error != std::errc{} || end != value.data() + value.size() || result == 0)
    usage(std::string(option) + " requires a positive integer");
  return result;
}

int cli(const std::vector<std::string>& arguments) {
  if (arguments.empty() || arguments.front() == "--help" || arguments.front() == "help") {
    help();
    return 0;
  }
  const auto& command = arguments.front();
  if (command == "version" || command == "--version") {
    if (arguments.size() != 1) usage("version does not accept arguments");
    std::cout << json({{"schema", "container.capture-api"}, {"version", protocolVersion}}).dump() << '\n';
    return 0;
  }
  const bool invoking = command == "run" || command == "resume";
  const bool diagnosing = command == "diagnose";
  const bool inspect = command == "inspect";
  const bool sample = command == "sample";
  if (!invoking && !diagnosing && !inspect && !sample && command != "validate" && command != "cancel")
    usage("unknown capture command " + command);
  if (!diagnosing && (arguments.size() < 2 || arguments[1].starts_with("--")))
    usage(command + " requires a recipe or batch directory");
  if (sample && (arguments.size() < 3 || arguments[2].starts_with("--"))) usage("sample requires a sample ID");
  const auto input = diagnosing ? fs::path{} : container::util::pathFromUtf8(arguments[1]);
  fs::path output, diagnosticRecipe, diagnosticDestination;
  Options options;
  bool samples = false;
  uint32_t cancelAfter = 0;
  for (size_t i = diagnosing ? 1 : sample ? 3 : 2; i < arguments.size(); ++i) {
    const auto& flag = arguments[i];
    const auto requireValue = [&]() -> const std::string& {
      if (++i == arguments.size()) usage(flag + " requires a value");
      return arguments[i];
    };
    if (flag == "--api-version") options.version = natural(requireValue(), flag);
    else if (flag == "--trusted-metadata") container::util::trustedMetadataLaunch = true;
    else if (flag == "--renderer" && (invoking || diagnosing || command == "validate"))
      options.renderer = container::util::pathFromUtf8(requireValue());
    else if (flag == "--windowed" && (invoking || command == "validate")) options.headless = false;
    else if (flag == "--output" && (invoking || diagnosing)) output = container::util::pathFromUtf8(requireValue());
    else if (flag == "--recipe" && diagnosing) diagnosticRecipe = container::util::pathFromUtf8(requireValue());
    else if (flag == "--dataset-output" && diagnosing) diagnosticDestination = container::util::pathFromUtf8(requireValue());
    else if (flag == "--validation" && invoking) options.validation = true;
    else if (flag == "--cancel-after" && invoking) cancelAfter = natural(requireValue(), flag);
    else if (flag == "--samples" && inspect) samples = true;
    else usage("unknown capture option " + flag);
  }
  if (options.version != protocolVersion)
    throw CaptureError(ErrorCode::IncompatibleVersion, "capture API version " + std::to_string(options.version) +
                       " is unsupported; this runtime implements version " + std::to_string(protocolVersion));
  if (diagnosing) {
    if (output.empty()) usage("diagnose requires --output REPORT.json");
    const auto report = fs::absolute(output);
    const auto status = detail::diagnoseCapture(report, diagnosticRecipe, diagnosticDestination, options,
        {.revision = container::util::kBuildRevision, .configuration = CONTAINER_BUILD_CONFIG});
    std::cout << json{{"ok", status == 0}, {"report", container::util::pathToUtf8(report)}}.dump() << '\n';
    return status;
  }
  if (command == "validate") {
    std::cout << validateRecipe(input, options) << '\n';
    return 0;
  }
  if (inspect) {
    std::cout << inspectBatch(input, samples) << '\n';
    return 0;
  }
  if (sample) {
    std::cout << readSample(input, arguments[2]) << '\n';
    return 0;
  }
  if (command == "cancel") {
    if (!cancelBatch(input)) throw CaptureError(ErrorCode::Conflict, "batch is not running");
    std::cout << "{\"cancelRequested\":true}\n";
    return 0;
  }
  if (output.empty()) usage("run and resume require --output DIRECTORY");
  std::signal(SIGINT, onInterrupt);
  std::signal(SIGTERM, onInterrupt);
#ifdef SIGBREAK
  std::signal(SIGBREAK, onInterrupt);
#endif
  std::stop_source stop;
  return runBatch(input, output, options, command == "run" ? RunMode::New : RunMode::Resume,
      stop.get_token(), [&](const Progress& step) {
        std::cout << step.json << '\n' << std::flush;
        if (interrupted || (cancelAfter && step.completed >= cancelAfter)) stop.request_stop();
      });
}

int invoke(const std::vector<std::string>& arguments) {
  try {
    return cli(arguments);
  } catch (const CaptureError& error) {
    const auto message = json{{"schema", "container.capture-api-error"}, {"version", protocolVersion},
                              {"code", errorCodeName(error.code())}, {"message", error.what()}};
    std::cerr << message.dump(-1, ' ', false, json::error_handler_t::replace) << '\n';
  } catch (const std::exception& error) {
    const auto message = json{{"schema", "container.capture-api-error"}, {"version", protocolVersion},
                              {"code", "io"}, {"message", error.what()}};
    std::cerr << message.dump(-1, ' ', false, json::error_handler_t::replace) << '\n';
  }
  return 1;
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
  // Renderer subprocesses inherit this mode, including failures before main.
  SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  std::vector<std::string> arguments;
  for (int i = 1; i < argc; ++i) arguments.push_back(container::util::pathToUtf8(argv[i]));
  return invoke(arguments);
}
#else
int main(int argc, char** argv) {
  return invoke(std::vector<std::string>(argv + 1, argv + argc));
}
#endif
