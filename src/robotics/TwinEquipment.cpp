#include "Container/robotics/TwinEquipment.h"

#include "Container/utility/Platform.h"
#include "TwinTelemetryLimits.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <set>
#include <stdexcept>
#include <utility>

namespace container::robotics {
namespace {

using Json = nlohmann::json;
using namespace twin_telemetry_limits;
constexpr std::string_view schema = "container.bim-twin-equipment-bindings";
constexpr size_t maxBindingBytes = 32 * 1024 * 1024;
constexpr size_t maxBindings = maxEvents;

[[noreturn]] void invalid(std::string_view field, std::string_view problem) {
  throw std::invalid_argument("BIM equipment bindings " + std::string(field) + ": " + std::string(problem));
}

std::string fieldName(std::string_view context, std::string_view field) {
  return std::string(context) + '.' + std::string(field);
}

void validateText(std::string_view text, size_t maxBytes, std::string_view field, bool allowEmpty = false) {
  if (text.empty() && allowEmpty) return;
  if (text.size() > maxBytes || text.find_first_not_of(' ') == std::string_view::npos ||
      std::ranges::any_of(text, [](unsigned char ch) { return ch < 32 || ch == 127; }))
    invalid(field, "must be bounded nonempty text without control characters");
  if (std::ranges::any_of(text, [](unsigned char ch) { return ch >= 128; })) {
    try { static_cast<void>(Json(text).dump()); }
    catch (const Json::type_error&) { invalid(field, "must use valid UTF-8"); }
  }
}

void requireKeys(const Json& object, std::string_view context,
                 std::initializer_list<std::string_view> required,
                 std::initializer_list<std::string_view> optional = {}) {
  if (!object.is_object()) invalid(context, "must be an object");
  for (const auto& entry : object.items()) {
    const auto& key = entry.key();
    if (std::ranges::find(required, key) == required.end() && std::ranges::find(optional, key) == optional.end())
      invalid(fieldName(context, key), "unknown field");
  }
  for (auto key : required)
    if (!object.contains(key)) invalid(fieldName(context, key), "is required");
}

std::string readText(const Json& object, std::string_view key, std::string_view context) {
  const auto found = object.find(key);
  if (found == object.end()) return {};
  if (!found->is_string()) invalid(fieldName(context, key), "must be a string");
  return found->get<std::string>();
}

Json parseJson(std::string_view bytes) {
  if (bytes.empty() || bytes.size() > maxBindingBytes || bytes.find('\0') != std::string_view::npos)
    invalid("JSON", "must be nonempty, contain no raw NUL bytes, and fit in 32 MiB");
  std::vector<std::set<std::string>> keys;
  size_t events = 0;
  try {
    return Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json& value) {
      if (depth > 8 || ++events > maxBindings * 24)
        invalid("JSON", "document exceeds the binding structure limit");
      if (event == Json::parse_event_t::object_start) keys.emplace_back();
      if (event == Json::parse_event_t::object_end) keys.pop_back();
      if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
        invalid("JSON", "duplicate field " + value.get<std::string>());
      return true;
    });
  } catch (const Json::exception& error) { invalid("JSON", error.what()); }
}

} // namespace

TwinEquipmentCatalog::TwinEquipmentCatalog(const std::vector<TwinEquipmentAsset>& assets) {
  for (const auto& asset : assets) {
    if (asset.entityId.empty() || !guidByEntity_.try_emplace(asset.entityId, asset.ifcGuid).second)
      throw std::invalid_argument("BIM equipment catalog requires nonempty, unique semantic BIM entity IDs");
    if (asset.ifcGuid.empty()) continue;
    auto [entry, inserted] = entityByGuid_.try_emplace(asset.ifcGuid, asset.entityId);
    if (!inserted) entry->second.clear();
  }
}

TwinEquipmentResolution TwinEquipmentCatalog::resolve(const TwinEquipmentBinding& binding) const {
  using enum TwinEquipmentResolution::Status;
  if (!binding.entityId.empty()) {
    const auto found = guidByEntity_.find(binding.entityId);
    if (found == guidByEntity_.end()) {
      const auto fallback = entityByGuid_.find(binding.ifcGuid);
      auto diagnostic = "No BIM occurrence has entity ID '" + binding.entityId + "'";
      if (fallback != entityByGuid_.end() && fallback->second.empty())
        diagnostic += "; authored IFC GUID '" + binding.ifcGuid + "' is shared by multiple occurrences";
      return {.status = Unknown, .diagnostic = std::move(diagnostic)};
    }
    if (!binding.ifcGuid.empty() && binding.ifcGuid != found->second)
      return {.status = Mismatch, .diagnostic = "BIM occurrence '" + binding.entityId +
                  "' does not have the recorded IFC GUID '" + binding.ifcGuid + "'"};
    return {.status = Resolved, .entityId = found->first, .ifcGuid = found->second};
  }

  const auto found = entityByGuid_.find(binding.ifcGuid);
  if (found == entityByGuid_.end())
    return {.status = Unknown, .diagnostic = "No BIM occurrence uses authored IFC GUID '" + binding.ifcGuid + "'"};
  if (found->second.empty())
    return {.status = Ambiguous, .diagnostic = "Use an occurrence entity ID for shared IFC GUID '" + binding.ifcGuid + "'"};
  return {.status = Resolved, .entityId = found->second, .ifcGuid = found->first};
}

void validateTwinEquipmentBindings(const TwinEquipmentBindings& document) {
  validateText(document.sourceNamespace, maxIdentityBytes, "sourceNamespace");
  if (document.bindings.size() > maxBindings) invalid("bindings", "too many channel bindings");
  std::set<std::pair<std::string_view, std::string_view>> keys;
  for (size_t index = 0; index < document.bindings.size(); ++index) {
    const auto& binding = document.bindings[index];
    const auto context = "bindings[" + std::to_string(index) + ']';
    validateText(binding.source, maxLabelBytes, fieldName(context, "source"));
    validateText(binding.channel, maxIdentityBytes, fieldName(context, "channel"));
    validateText(binding.name, maxLabelBytes, fieldName(context, "name"));
    validateText(binding.unit, maxLabelBytes, fieldName(context, "unit"), true);
    validateText(binding.entityId, maxIdentityBytes, fieldName(context, "entityId"), true);
    validateText(binding.ifcGuid, maxIdentityBytes, fieldName(context, "ifcGuid"), true);
    if (binding.entityId.empty() && binding.ifcGuid.empty())
      invalid(context, "requires an entityId or IFC GUID");
    if (binding.type != TwinMeasurementType::Number && binding.type != TwinMeasurementType::State)
      invalid(fieldName(context, "type"), "expected number or state");
    if (!keys.emplace(binding.source, binding.channel).second) invalid(context, "duplicate source/channel binding");
  }
}

TwinEquipmentBindings parseTwinEquipmentBindings(std::string_view bytes) {
  const auto json = parseJson(bytes);
  requireKeys(json, "root", {"schema", "version", "sourceNamespace", "bindings"});
  const auto& version = json.at("version");
  if (readText(json, "schema", "root") != schema || !version.is_number_integer() || version != 1)
    invalid("schema", "expected container.bim-twin-equipment-bindings version 1");
  const auto& rows = json.at("bindings");
  if (!rows.is_array() || rows.size() > maxBindings) invalid("bindings", "must be a bounded array");
  TwinEquipmentBindings result{.sourceNamespace = readText(json, "sourceNamespace", "root")};
  result.bindings.reserve(rows.size());
  for (const auto& row : rows) {
    const auto context = "bindings[" + std::to_string(result.bindings.size()) + ']';
    requireKeys(row, context, {"source", "channel", "name", "unit", "type"}, {"entityId", "ifcGuid"});
    TwinEquipmentBinding binding{
      .source = readText(row, "source", context), .channel = readText(row, "channel", context),
      .entityId = readText(row, "entityId", context), .ifcGuid = readText(row, "ifcGuid", context),
      .name = readText(row, "name", context), .unit = readText(row, "unit", context)};
    try { binding.type = parseTwinMeasurementType(readText(row, "type", context)); }
    catch (const std::invalid_argument&) { invalid(fieldName(context, "type"), "expected number or state"); }
    result.bindings.push_back(std::move(binding));
  }
  validateTwinEquipmentBindings(result);
  return result;
}

TwinEquipmentBindings loadTwinEquipmentBindings(const std::filesystem::path& path) {
  const auto filename = util::pathToUtf8(path);
  if (!std::filesystem::is_regular_file(path)) invalid(filename, "expected a regular binding file");
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) invalid(filename, "cannot open the binding file");
  const auto length = input.tellg();
  if (length <= 0 || length > static_cast<std::streamoff>(maxBindingBytes))
    invalid(filename, "must contain at most 32 MiB of data");
  std::string bytes(static_cast<size_t>(length), '\0');
  input.seekg(0);
  if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
      input.peek() != std::char_traits<char>::eof() || input.bad())
    invalid(filename, "cannot read the complete binding file");
  return parseTwinEquipmentBindings(bytes);
}

std::string serializeTwinEquipmentBindings(const TwinEquipmentBindings& bindings) {
  validateTwinEquipmentBindings(bindings);
  auto rows = Json::array();
  for (const auto& binding : bindings.bindings) {
    Json row{{"source", binding.source}, {"channel", binding.channel}, {"name", binding.name},
             {"unit", binding.unit}, {"type", twinMeasurementTypeName(binding.type)}};
    if (!binding.entityId.empty()) row["entityId"] = binding.entityId;
    if (!binding.ifcGuid.empty()) row["ifcGuid"] = binding.ifcGuid;
    rows.push_back(std::move(row));
  }
  const Json json{{"schema", schema}, {"version", 1}, {"sourceNamespace", bindings.sourceNamespace},
                  {"bindings", std::move(rows)}};
  auto bytes = json.dump(2);
  bytes += '\n';
  if (bytes.size() > maxBindingBytes) invalid("JSON", "encoded bindings exceed 32 MiB");
  return bytes;
}

} // namespace container::robotics
