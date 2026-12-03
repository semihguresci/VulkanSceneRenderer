#include "bim_robotics_twin_ingest.h"

#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/geometry/IfcxLoader.h"
#include "Container/robotics/RoboticsScene.h"
#include "Container/robotics/TwinEquipment.h"
#include "Container/robotics/TwinIngest.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/Platform.h"
#include "TwinRecordingJson.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif

namespace container::tools {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using robotics::TwinIngest;
using robotics::TwinIngestCode;
constexpr size_t maxStreamBytes = 64 * 1024 * 1024;
constexpr size_t maxStreamLines = 65'536;
constexpr size_t maxDiagnosticBytes = 512;
constexpr size_t maxControlBytes = 512;
constexpr std::string_view streamSchema = "container.bim-twin-ingest-stream";

struct IngestOptions {
  uint64_t staleAfterNanoseconds{2'000'000'000};
  std::optional<double> metersPerRendererUnit;
  std::optional<fs::path> equipmentBindings;
};

IngestOptions parseOptions(std::span<const fs::path> options) {
  if (options.size() % 2 != 0)
    throw std::invalid_argument("Each BIM twin ingest flag requires a value");
  IngestOptions result;
  bool seenStaleness = false;
  for (size_t index = 0; index < options.size(); index += 2) {
    const auto& flag = options[index];
    const auto argument = util::pathToUtf8(options[index + 1]);
    const auto* end = argument.data() + argument.size();
    if (flag == "--stale-after-ns" && !seenStaleness) {
      const auto parsed = std::from_chars(argument.data(), end, result.staleAfterNanoseconds);
      if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::invalid_argument("--stale-after-ns must be a nonnegative 64-bit integer");
      seenStaleness = true;
    } else if (flag == "--metres-per-renderer-unit" && !result.metersPerRendererUnit) {
      double scale{};
      const auto parsed = std::from_chars(argument.data(), end, scale);
      if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(scale) || scale <= 0)
        throw std::invalid_argument("--metres-per-renderer-unit must be finite and positive");
      result.metersPerRendererUnit = scale;
    } else if (flag == "--equipment-bindings" && !result.equipmentBindings) {
      if (argument.empty()) throw std::invalid_argument("--equipment-bindings requires a file path");
      result.equipmentBindings = options[index + 1];
    } else {
      throw std::invalid_argument("Unknown or duplicate BIM twin ingest flag " + util::pathToUtf8(flag));
    }
  }
  return result;
}

geometry::dotbim::Model loadModel(const fs::path& path, std::vector<util::ContentFingerprint>& layers) {
  auto extension = util::pathToUtf8(path.extension());
  std::ranges::transform(extension, extension.begin(), [](char value) {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
  });
  if (extension == ".ifc") {
    util::ContentFingerprint fingerprint;
    auto model = geometry::ifc::LoadFromFile(path, 1.f, {}, &fingerprint);
    layers.push_back(std::move(fingerprint));
    return model;
  }
  if (extension == ".ifcx") {
    const auto snapshot = geometry::ifcx::PrepareSource(path);
    layers.reserve(snapshot.layers.size());
    for (const auto& layer : snapshot.layers) layers.push_back(layer.fingerprint);
    return geometry::ifcx::LoadFromSnapshot(snapshot);
  }
  throw std::invalid_argument("BIM twin ingest requires an IFC STEP or IFCX source model");
}

TwinIngest loadIngest(const fs::path& path, const std::string& sourceNamespace, const std::string& clockId,
                      const IngestOptions& options) {
  std::vector<util::ContentFingerprint> layers;
  const auto model = loadModel(path, layers);
  const auto scene = robotics::buildRoboticsScene(model, {sourceNamespace, options.metersPerRendererUnit});
  return TwinIngest(scene, std::move(layers), clockId, options.staleAfterNanoseconds);
}

void requireNewRecording(const fs::path& output) {
  if (!output.has_filename() || fs::exists(fs::symlink_status(output)))
    throw std::invalid_argument("Output must be a new BIM twin recording file: " + util::pathToUtf8(output));
}

void writeRecording(const fs::path& output, std::string_view bytes, util::AtomicFilePublication publication) {
  if (!output.parent_path().empty()) fs::create_directories(output.parent_path());
  util::writeFileAtomically(output, bytes, publication);
}

// Drain an oversized row to its terminator. Neither it nor a file without
// line terminators can grow the in-memory row beyond the wire limit.
bool nextLine(std::istream& input, std::string& line, size_t& bytes, bool& oversized) {
  line.clear();
  oversized = false;
  char value{};
  while (input.get(value)) {
    if (++bytes > maxStreamBytes) throw std::runtime_error("BIM twin event stream exceeds 64 MiB");
    if (value == '\n') return true;
    if (line.size() < robotics::twin_json::maxIngestLineBytes)
      line.push_back(value);
    else
      oversized = true;
  }
  if (input.bad() || !input.eof()) throw std::runtime_error("Could not read the BIM twin event stream");
  return oversized || !line.empty();
}

// Diagnostics can include an excerpt from malformed JSON containing input
// bytes. Cap receipts without emitting invalid UTF-8 after truncation.
std::string boundedDiagnostic(std::string_view diagnostic) {
  auto result = std::string(diagnostic.substr(0, maxDiagnosticBytes));
  if (diagnostic.size() > maxDiagnosticBytes) result += "...";
  return result;
}

struct ObservationReceipt {
  Json row;
  TwinIngestCode code;
};

ObservationReceipt receiptRow(Json result, const robotics::TwinIngestReceipt& receipt) {
  result["disposition"] = robotics::twinIngestCodeName(receipt.code);
  if (!receipt.diagnostic.empty()) result["detail"] = boundedDiagnostic(receipt.diagnostic);
  if (receipt.entityId) result["resolvedEntityId"] = *receipt.entityId;
  if (receipt.ifcGuid) result["originalGuid"] = *receipt.ifcGuid;
  return {std::move(result), receipt.code};
}

ObservationReceipt observe(TwinIngest& ingester, size_t line, robotics::TwinIngestMessage message) {
  Json result{{"line", line}, {"clockId", message.clockId},
              {"receivedTimestampNanoseconds", message.receivedTimestampNanoseconds},
              {"timestampNanoseconds", message.event.timestampNanoseconds},
              {"inputEntityId", message.event.entityId}, {"source", message.event.source}};
  return receiptRow(std::move(result), ingester.ingest(std::move(message)));
}

ObservationReceipt observe(TwinIngest& ingester, size_t line, robotics::TwinEquipmentObservation message) {
  Json result{{"line", line}, {"clockId", message.clockId},
              {"receivedTimestampNanoseconds", message.receivedTimestampNanoseconds},
              {"timestampNanoseconds", message.timestampNanoseconds},
              {"source", message.source}, {"channel", message.channel}};
  return receiptRow(std::move(result), ingester.ingestEquipment(std::move(message)));
}

ObservationReceipt malformed(size_t line, std::string_view detail) {
  return {{{"line", line}, {"disposition", "malformed-row"}, {"detail", boundedDiagnostic(detail)}},
          TwinIngestCode::InvalidEvent};
}

ObservationReceipt observeRow(TwinIngest& ingester, size_t lineNumber, const std::string& line, bool oversized) {
  if (oversized) return malformed(lineNumber, "BIM twin event row exceeds 512 KiB");
  std::optional<robotics::twin_json::IngestRow> message;
  try {
    message = robotics::twin_json::parseIngestRow(line);
  } catch (const std::invalid_argument& error) {
    return malformed(lineNumber, error.what());
  }
  return std::visit([&](auto&& row) { return observe(ingester, lineNumber, std::move(row)); }, std::move(*message));
}

struct IngestBatch {
  Json receipts = Json::array();
  size_t accepted{};
  size_t acceptedOutOfOrder{};
  size_t duplicates{};
  size_t rejected{};

  void addReceipt(ObservationReceipt receipt) {
    switch (receipt.code) {
    case TwinIngestCode::Accepted: ++accepted; break;
    case TwinIngestCode::AcceptedOutOfOrder: ++accepted; ++acceptedOutOfOrder; break;
    case TwinIngestCode::Duplicate: ++duplicates; break;
    default: ++rejected; break;
    }
    receipts.push_back(std::move(receipt.row));
  }
};

void ingestRows(TwinIngest& ingester, std::istream& input, IngestBatch& batch) {
  std::string line;
  size_t bytes = 0;
  bool oversized = false;
  while (nextLine(input, line, bytes, oversized)) {
    const auto lineNumber = batch.receipts.size() + 1;
    if (lineNumber > maxStreamLines) throw std::runtime_error("BIM twin event stream exceeds 65,536 rows");
    batch.addReceipt(observeRow(ingester, lineNumber, line, oversized));
  }
}

bool isCheckpointRequest(const std::string& line, bool oversized) {
  if (oversized || line.size() > maxControlBytes) return false;
  size_t keys = 0;
  const auto request = Json::parse(line, [&](int, Json::parse_event_t event, Json&) {
    if (event == Json::parse_event_t::key) ++keys;
    return true;
  }, false);
  static const Json checkpoint{{"schema", "container.bim-twin-ingest-control"}, {"version", 1}, {"action", "checkpoint"}};
  return keys == 3 && request == checkpoint && request.at("version").is_number_integer();
}

void writeStreamReply(std::string_view kind, Json fields) {
  fields["schema"] = streamSchema;
  fields["version"] = 1;
  fields["kind"] = kind;
  if (!(std::cout << fields.dump(-1, ' ', false, Json::error_handler_t::replace) << '\n' << std::flush))
    throw std::runtime_error("Could not write BIM twin ingest stream reply");
}

// First publication is exclusive. A later checkpoint only replaces the
// unchanged snapshot last written by this process.
class RecordingCheckpoint {
public:
  explicit RecordingCheckpoint(fs::path path) : path_(std::move(path)) {}

  bool publish(const TwinIngest& ingester, size_t accepted) {
    if (accepted == publishedCount_) return false;
    const auto bytes = robotics::serializeTwinRecording(ingester.recording());
    const auto latest = util::FingerprintContent({reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()});
    if (published_) {
      if (!fs::is_regular_file(fs::symlink_status(path_)) || fs::file_size(path_) != published_->byteSize ||
          util::FingerprintFileContent(path_) != *published_)
        throw std::runtime_error("BIM twin recording changed outside this ingest stream: " + util::pathToUtf8(path_));
    }
    writeRecording(path_, bytes, published_ ? util::AtomicFilePublication::ReplaceExisting :
                                              util::AtomicFilePublication::CreateNew);
    published_ = latest;
    publishedCount_ = accepted;
    return true;
  }

  [[nodiscard]] bool hasPublished() const { return published_.has_value(); }

private:
  fs::path path_;
  std::optional<util::ContentFingerprint> published_;
  size_t publishedCount_{};
};

} // namespace

int runTwinIngest(std::span<const fs::path> arguments) {
  const IngestOptions options = parseOptions(arguments.subspan(5));
  const auto& output = arguments[2];
  requireNewRecording(output);
  const auto sourceNamespace = util::pathToUtf8(arguments[3]);
  const auto clockId = util::pathToUtf8(arguments[4]);
  std::ifstream input(arguments[1], std::ios::binary);
  if (!input) throw std::runtime_error("Could not open BIM twin event stream " + util::pathToUtf8(arguments[1]));
  auto ingester = loadIngest(arguments[0], sourceNamespace, clockId, options);
  IngestBatch batch;
  bool published = false;
  std::string error;
  try {
    if (options.equipmentBindings) ingester.setEquipmentBindings(robotics::loadTwinEquipmentBindings(*options.equipmentBindings));
    ingestRows(ingester, input, batch);
    if (batch.accepted == 0) {
      error = "No BIM twin observations were accepted";
    } else {
      const auto bytes = robotics::serializeTwinRecording(ingester.recording());
      writeRecording(output, bytes, util::AtomicFilePublication::CreateNew);
      published = true;
    }
  } catch (const std::exception& failure) {
    error = failure.what();
  }
  Json result{{"schema", "container.bim-twin-ingest-result"}, {"version", 1},
      {"sourceNamespace", sourceNamespace}, {"clockId", clockId},
      {"staleAfterNanoseconds", options.staleAfterNanoseconds}, {"lines", batch.receipts.size()},
      {"accepted", batch.accepted}, {"acceptedOutOfOrder", batch.acceptedOutOfOrder},
      {"duplicates", batch.duplicates}, {"rejected", batch.rejected},
      {"outputPublished", published}, {"receipts", std::move(batch.receipts)}};
  if (!error.empty()) result["error"] = boundedDiagnostic(error);
  if (!(std::cout << result.dump(-1, ' ', false, Json::error_handler_t::replace) << '\n'))
    throw std::runtime_error("Could not write BIM twin ingest receipts");
  if (!error.empty()) {
    std::cerr << "BimRoboticsTwin: " << error << '\n';
    return 1;
  }
  return 0;
}

int runTwinIngestStream(std::span<const fs::path> arguments) {
  const IngestOptions options = parseOptions(arguments.subspan(4));
  if (!options.equipmentBindings) throw std::invalid_argument("ingest-stream requires --equipment-bindings");
  const auto& output = arguments[1];
  requireNewRecording(output);
  const auto sourceNamespace = util::pathToUtf8(arguments[2]);
  const auto clockId = util::pathToUtf8(arguments[3]);
  auto ingester = loadIngest(arguments[0], sourceNamespace, clockId, options);
  ingester.setEquipmentBindings(robotics::loadTwinEquipmentBindings(*options.equipmentBindings));
#ifdef _WIN32
  if (_setmode(_fileno(stdin), _O_BINARY) == -1)
    throw std::runtime_error("Could not open BIM twin ingest stdin in binary mode");
#endif
  std::cin.tie(nullptr);
  writeStreamReply("ready", {{"sourceNamespace", sourceNamespace}, {"clockId", clockId},
                             {"staleAfterNanoseconds", options.staleAfterNanoseconds}});

  RecordingCheckpoint checkpoint(output);
  std::string line;
  size_t bytes = 0, rows = 0, controls = 0, accepted = 0;
  bool oversized = false;
  while (nextLine(std::cin, line, bytes, oversized)) {
    if (isCheckpointRequest(line, oversized)) {
      if (++controls > maxStreamLines) throw std::runtime_error("BIM twin ingest stream exceeds 65,536 checkpoints");
      writeStreamReply("checkpoint", {{"eventCount", accepted}, {"published", checkpoint.publish(ingester, accepted)}});
      continue;
    }
    if (++rows > maxStreamLines) throw std::runtime_error("BIM twin event stream exceeds 65,536 rows");
    auto receipt = observeRow(ingester, rows, line, oversized);
    if (receipt.code == TwinIngestCode::Accepted || receipt.code == TwinIngestCode::AcceptedOutOfOrder) ++accepted;
    writeStreamReply("receipt", {{"receipt", std::move(receipt.row)}});
  }
  checkpoint.publish(ingester, accepted);
  writeStreamReply("closed", {{"eventCount", accepted}, {"published", checkpoint.hasPublished()}});
  return 0;
}

} // namespace container::tools
