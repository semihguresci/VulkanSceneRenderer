#include "BimCoordinationJson.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/BimCoordinationReport.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace container::util {
namespace {

using Json = nlohmann::json;
constexpr std::array<std::string_view, 4> kLifecycle{"new", "persistent", "resolved", "notRechecked"};
constexpr std::array<std::string_view, 4> kDisposition{"open", "inReview", "accepted", "rejected"};

void Require(bool condition, const char* message) {
  if (!condition) throw std::invalid_argument(std::string("BIM coordination: ") + message);
}

void Fields(const Json& value, size_t count) {
  Require(value.is_object() && value.size() == count, "unexpected fields");
}

template <typename Enum>
Enum ReadEnum(const Json& value, const auto& names) {
  const auto found = std::ranges::find(names, value.get_ref<const std::string&>());
  Require(found != names.end(), "unknown lifecycle or disposition");
  return static_cast<Enum>(found - names.begin());
}

template <typename T>
T Unsigned(const Json& value) {
  Require(value.is_number_unsigned() && value.get<uint64_t>() <= std::numeric_limits<T>::max(),
          "expected an unsigned revision, count or size");
  return value.get<T>();
}

double Number(const Json& value) {
  Require(value.is_number() && std::isfinite(value.get<double>()), "expected a finite number");
  return value.get<double>();
}

std::array<double, 3> Point(const Json& value) {
  Require(value.is_array() && value.size() == 3, "expected three coordinates");
  return {Number(value[0]), Number(value[1]), Number(value[2])};
}

template <typename T>
std::optional<T> Optional(const Json& value, T (*decode)(const Json&)) {
  if (value.is_null()) return std::nullopt;
  return decode(value);
}

template <typename T>
std::vector<T> Rows(const Json& rows, T (*decode)(const Json&)) {
  Require(rows.is_array(), "expected an array");
  std::vector<T> result;
  for (const auto& row : rows) result.push_back(decode(row));
  return result;
}

BimCoordinationOccurrence ReadOccurrence(const Json& value) {
  Fields(value, 3);
  return {value.at("sourceKey").get<std::string>(), value.at("sourceId").get<std::string>(),
          value.at("guid").get<std::string>()};
}

BimCoordinationGroup ReadGroup(const Json& value) {
  Fields(value, 3);
  return {value.at("category").get<std::string>(), Rows(value.at("members"), ReadOccurrence),
          value.at("sourceKeys").get<std::vector<std::string>>()};
}

BimCoordinationDefinition ReadDefinition(const Json& value) {
  Fields(value, 5);
  const auto minimum = Optional(value.at("minimumClearanceMeters"), Number);
  Require(value.at("algorithm") == (minimum ? "minimumClearance" : "hardClash"),
          "algorithm and minimum clearance disagree");
  return {ReadGroup(value.at("first")), ReadGroup(value.at("second")), minimum, Number(value.at("toleranceMeters"))};
}

BimCoordinationSource ReadSource(const Json& value) {
  Fields(value, 3);
  const auto& fingerprint = value.at("fingerprint");
  Fields(fingerprint, 2);
  return {value.at("sourceKey").get<std::string>(),
          {fingerprint.at("sha256").get<std::string>(), Unsigned<uint64_t>(fingerprint.at("byteSize"))},
          value.at("placementRevision").get<std::string>()};
}

BimCoordinationPair ReadPair(const Json& value) {
  Fields(value, 2);
  return {ReadOccurrence(value.at("first")), ReadOccurrence(value.at("second"))};
}

BimCoordinationHit ReadHit(const Json& value) {
  Fields(value, 7);
  return {ReadPair(value.at("pair")), Number(value.at("volumeCubicMeters")),
          Optional(value.at("clearanceMeters"), Number), value.at("relation").get<std::string>(),
          Point(value.at("position")), Point(value.at("firstPoint")), Point(value.at("secondPoint"))};
}

BimCoordinationRun ReadRun(const Json& value) {
  Fields(value, 13);
  return {.revision = Unsigned<uint64_t>(value.at("revision")),
          .definition = ReadDefinition(value.at("definition")),
          .sources = Rows(value.at("sources"), ReadSource),
          .first = Rows(value.at("first"), ReadOccurrence), .second = Rows(value.at("second"), ReadOccurrence),
          .hits = Rows(value.at("hits"), ReadHit), .skipped = Rows(value.at("skipped"), ReadOccurrence),
          .failedPairs = Rows(value.at("failedPairs"), ReadPair),
          .diagnostics = value.at("diagnostics").get<std::vector<std::string>>(),
          .checkedPairs = Unsigned<size_t>(value.at("checkedPairs")),
          .cancelled = value.at("cancelled").get<bool>(), .limited = value.at("limited").get<bool>(),
          .failed = value.at("failed").get<bool>()};
}

BimCoordinationEvidence ReadEvidence(const Json& value) {
  Fields(value, 3);
  const auto& sources = value.at("sources");
  Require(sources.is_array() && sources.size() == 2, "expected both source revisions");
  return {Unsigned<uint64_t>(value.at("revision")), ReadHit(value.at("hit")),
          {ReadSource(sources[0]), ReadSource(sources[1])}};
}

BimCoordinationReview ReadReview(const Json& value) {
  Fields(value, 3);
  return {ReadEnum<BimCoordinationDisposition>(value.at("disposition"), kDisposition),
          value.at("note").get<std::string>(), ReadEvidence(value.at("evidence"))};
}

BimCoordinationFinding ReadFinding(const Json& value) {
  Fields(value, 7);
  return {.before = Optional(value.at("before"), ReadEvidence),
          .current = Optional(value.at("current"), ReadEvidence),
          .lifecycle = ReadEnum<BimCoordinationLifecycle>(value.at("lifecycle"), kLifecycle),
          .lastResolvedRevision = Unsigned<uint64_t>(value.at("lastResolvedRevision")),
          .reviews = Rows(value.at("reviews"), ReadReview), .needsReview = value.at("needsReview").get<bool>(),
          .topicGuid = value.at("topicGuid").get<std::string>()};
}

BimCoordinationCheck ReadCheck(const Json& value) {
  Fields(value, 6);
  return {value.at("id").get<std::string>(), value.at("name").get<std::string>(),
          ReadDefinition(value.at("definition")), Optional(value.at("latest"), ReadRun),
          Optional(value.at("lastComplete"), ReadRun), Rows(value.at("findings"), ReadFinding)};
}

Json Array(const auto& rows, auto encode) {
  auto result = Json::array();
  for (const auto& row : rows) result.push_back(encode(row));
  return result;
}

Json Occurrence(const BimCoordinationOccurrence& item) {
  return {{"sourceKey", item.sourceKey}, {"sourceId", item.sourceId}, {"guid", item.guid}};
}

Json Group(const BimCoordinationGroup& group) {
  return {{"category", group.category}, {"members", Array(group.members, Occurrence)}, {"sourceKeys", group.sourceKeys}};
}

Json Definition(const BimCoordinationDefinition& def) {
  const auto minimum = def.minimumClearanceMeters;
  return {{"first", Group(def.first)}, {"second", Group(def.second)},
          {"algorithm", minimum ? "minimumClearance" : "hardClash"},
          {"minimumClearanceMeters", minimum ? Json(*minimum) : Json(nullptr)},
          {"toleranceMeters", def.toleranceMeters}};
}

Json Source(const BimCoordinationSource& source) {
  return {{"sourceKey", source.sourceKey}, {"placementRevision", source.placementRevision},
          {"fingerprint", {{"byteSize", source.fingerprint.byteSize}, {"sha256", source.fingerprint.digest}}}};
}

Json Pair(const BimCoordinationPair& pair) {
  return {{"first", Occurrence(pair.first)}, {"second", Occurrence(pair.second)}};
}

Json Hit(const BimCoordinationHit& hit) {
  return {{"pair", Pair(hit.pair)}, {"volumeCubicMeters", hit.volume},
          {"clearanceMeters", hit.clearanceMeters ? Json(*hit.clearanceMeters) : Json(nullptr)},
          {"relation", hit.relation}, {"position", hit.position},
          {"firstPoint", hit.firstPoint}, {"secondPoint", hit.secondPoint}};
}

Json Run(const std::optional<BimCoordinationRun>& run) {
  if (!run) return nullptr;
  Json result{{"revision", run->revision}, {"checkedPairs", run->checkedPairs}, {"cancelled", run->cancelled},
              {"limited", run->limited}, {"failed", run->failed}};
  result["definition"] = Definition(run->definition);
  result["sources"] = Array(run->sources, Source);
  result["first"] = Array(run->first, Occurrence);
  result["second"] = Array(run->second, Occurrence);
  result["hits"] = Array(run->hits, Hit);
  result["skipped"] = Array(run->skipped, Occurrence);
  result["failedPairs"] = Array(run->failedPairs, Pair);
  result["diagnostics"] = run->diagnostics;
  return result;
}

Json Evidence(const BimCoordinationEvidence& item) {
  return {{"revision", item.revision}, {"hit", Hit(item.hit)}, {"sources", Array(item.sources, Source)}};
}

Json Review(const BimCoordinationReview& review) {
  return {{"disposition", kDisposition.at(static_cast<size_t>(review.disposition))},
          {"note", review.note}, {"evidence", Evidence(review.evidence)}};
}

Json Finding(const BimCoordinationFinding& row) {
  Json result{{"lifecycle", kLifecycle.at(static_cast<size_t>(row.lifecycle))},
              {"lastResolvedRevision", row.lastResolvedRevision}, {"needsReview", row.needsReview},
              {"topicGuid", row.topicGuid}};
  result["before"] = row.before ? Evidence(*row.before) : Json(nullptr);
  result["current"] = row.current ? Evidence(*row.current) : Json(nullptr);
  result["reviews"] = Array(row.reviews, Review);
  return result;
}

Json Check(const BimCoordinationCheck& check) {
  Json result{{"id", check.id}, {"name", check.name}};
  result["definition"] = Definition(check.definition);
  result["latest"] = Run(check.latest);
  result["lastComplete"] = Run(check.lastComplete);
  result["findings"] = Array(check.findings, Finding);
  return result;
}

} // namespace

std::vector<BimCoordinationCheck> coordination_json::read(const Json& rows) {
  Require(!rows.empty(), "expected at least one named check");
  return Rows(rows, ReadCheck);
}

Json coordination_json::write(std::span<const BimCoordinationCheck> checks) {
  return Array(checks, Check);
}

std::string ExportBimCoordinationJson(const BimCoordinationCheck& check) {
  Require(check.latest.has_value(), "run the check before exporting");
  ValidateBimCoordinationChecks({&check, 1});
  std::array<size_t, kLifecycle.size()> totals{};
  size_t needsReview = 0;
  for (const auto& row : check.findings) {
    ++totals.at(static_cast<size_t>(row.lifecycle));
    if (row.needsReview) ++needsReview;
  }
  Json result{{"format", "VulkanSceneRendererCoordinationReport"}, {"version", 1},
              {"complete", BimCoordinationRunComplete(*check.latest)}};
  auto& counts = result["counts"];
  for (size_t i = 0; i < totals.size(); ++i) counts[kLifecycle[i]] = totals[i];
  counts["needsReview"] = needsReview;
  result["check"] = Check(check);
  return result.dump(2) + '\n';
}

void SaveBimCoordinationReport(const std::filesystem::path& path, const BimCoordinationCheck& check) {
  auto extension = path.extension().string();
  for (auto& ch : extension)
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  Require(extension == ".json", "choose a .json destination");
  writeFileAtomically(path, ExportBimCoordinationJson(check), AtomicFilePublication::CreateNew);
}

} // namespace container::util
