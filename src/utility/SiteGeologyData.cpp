#include "Container/utility/SiteGeologyData.h"

#include "Container/utility/ModelImportCancellation.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <istream>
#include <span>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace container::util {
namespace {

using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr size_t kMaxParseEvents = 1'200'000;
constexpr double kMaxMagnitudeMetres = 1.0e12;

std::string ReadBytes(std::istream& input, std::stop_token stop) {
  std::array<char, 65'536> chunk;
  std::string bytes;
  do {
    input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    checkModelImportCancellation(stop);
    const auto count = static_cast<size_t>(input.gcount());
    if (count > kMaxSiteGeologyFileBytes - bytes.size())
      throw std::length_error("Geology files are limited to 8 MiB.");
    bytes.append(chunk.data(), count);
  } while (input);
  if (input.bad() || !input.eof() || bytes.empty())
    throw std::invalid_argument("The geology source is empty or could not be read.");
  return bytes;
}

Json Parse(std::string_view text, std::stop_token stop) {
  size_t events{};
  std::array<std::unordered_set<std::string>, 12> objectKeys;
  return Json::parse(text, [&](int depth, Json::parse_event_t event, Json& value) {
    if ((++events & 1023u) == 0) checkModelImportCancellation(stop);
    if (depth < 0 || static_cast<size_t>(depth + 1) >= objectKeys.size() || events > kMaxParseEvents)
      throw std::length_error("Geology JSON exceeds its structural limit.");
    if (event == Json::parse_event_t::object_start) objectKeys[static_cast<size_t>(depth + 1)].clear();
    if (event == Json::parse_event_t::key &&
        !objectKeys[static_cast<size_t>(depth)].insert(value.get_ref<const std::string&>()).second)
      throw std::invalid_argument("Geology JSON contains a duplicate field.");
    return true;
  });
}

bool SafeText(std::string_view text, size_t limit) {
  return text.size() <= limit && text.find_first_not_of(' ') != std::string_view::npos &&
      std::ranges::none_of(text, [](unsigned char byte) { return byte < 0x20 || byte == 0x7f; });
}

std::string ReadText(const Json& value, std::string_view field, size_t limit = 1024) {
  if (!value.is_string() || !SafeText(value.get_ref<const std::string&>(), limit))
    throw std::invalid_argument(std::string(field) + " must be nonblank text within its byte limit.");
  return value.get<std::string>();
}

double ReadNumber(const Json& value, std::string_view field) {
  if (!value.is_number() || !std::isfinite(value.get<double>()))
    throw std::invalid_argument(std::string(field) + " must be a finite number.");
  return value.get<double>();
}

double Positive(const Json& value, std::string_view field) {
  const auto result = ReadNumber(value, field);
  if (result <= 0.0) throw std::invalid_argument(std::string(field) + " must be positive.");
  return result;
}

double Metres(const Json& value, double scale, std::string_view field) {
  const double raw = ReadNumber(value, field);
  const double metres = raw * scale;
  if (!std::isfinite(metres) || std::abs(metres) > kMaxMagnitudeMetres || (metres == 0.0 && raw != 0.0))
    throw std::invalid_argument(std::string(field) + " exceeds the supported metre range.");
  return metres;
}

SitePoint ReadPoint(const Json& value, double horizontalScale, double elevationScale) {
  if (!value.is_array() || value.size() != 3)
    throw std::invalid_argument("Expected a position in easting, northing, elevation order.");
  return {Metres(value[0], horizontalScale, "Easting"), Metres(value[1], horizontalScale, "Northing"),
          Metres(value[2], elevationScale, "Elevation")};
}

SiteGeologyProvenance ReadProvenance(const Json& value) {
  SiteGeologyProvenance source{.reference = ReadText(value.at("reference"), "Source reference", 2048)};
  if (const auto it = value.find("scaleDenominator"); it != value.end())
    source.scaleDenominator = Positive(*it, "Scale denominator");
  if (const auto it = value.find("verticalUncertaintyMetres"); it != value.end()) {
    const auto uncertainty = Metres(*it, 1.0, "Vertical uncertainty");
    if (uncertainty < 0.0) throw std::invalid_argument("Vertical uncertainty must be nonnegative.");
    source.verticalUncertaintyMetres = uncertainty;
  }
  return source;
}

const Json& ReadArray(const Json& object, std::string_view key, size_t minimum, size_t maximum) {
  const auto& array = object.at(key);
  if (!array.is_array() || array.size() < minimum)
    throw std::invalid_argument(std::string(key) + " must be an array with the required entries.");
  if (array.size() > maximum) throw std::length_error(std::string(key) + " exceeds its geology count limit.");
  return array;
}

const Json& ReadRecords(const Json& object, std::string_view key, size_t maximum) {
  static const Json empty = Json::array();
  if (!object.contains(key)) return empty;
  return ReadArray(object, key, 0, maximum);
}

std::string RecordLabel(std::string_view type, const Json& value, size_t row) {
  const auto id = value.find("id");
  std::string label(type);
  if (id != value.end() && id->is_string() && SafeText(id->get_ref<const std::string&>(), 128))
    return label + " " + id->get_ref<const std::string&>();
  return label + " record " + std::to_string(row);
}

std::string IntervalLabel(const std::string& id, size_t row) {
  return "Borehole " + id + ", interval " + std::to_string(row);
}

struct IntervalCandidate {
  SiteGeologyInterval interval;
  bool overlapping{};
};

void ReadIntervals(const Json& rows, SiteGeologyBorehole& hole, SiteGeologyData& data, std::stop_token stop) {
  std::vector<IntervalCandidate> candidates;
  candidates.reserve(rows.size());
  size_t index{};
  for (const auto& row : rows) {
    checkModelImportCancellation(stop);
    ++index;
    try {
      const auto from = Metres(row.at("from"), data.depthMetresPerUnit, "From depth");
      const auto to = Metres(row.at("to"), data.depthMetresPerUnit, "To depth");
      if (from < 0.0 || to <= from || (hole.totalDepthMetres && to > *hole.totalDepthMetres))
        throw std::invalid_argument("Depths must increase within the hole's reported extent.");
      hole.loggedDepthMetres = (std::max)(hole.loggedDepthMetres, to);
      auto& interval = candidates.emplace_back(SiteGeologyInterval{index, from, to}).interval;
      interval.lithology = ReadText(row.at("lithology"), "Lithology", 256);
    } catch (const Json::exception& error) {
      data.diagnostics.push_back({IntervalLabel(hole.id, index), error.what()});
    } catch (const std::invalid_argument& error) {
      data.diagnostics.push_back({IntervalLabel(hole.id, index), error.what()});
    }
  }
  std::ranges::sort(candidates, [](const auto& lhs, const auto& rhs) {
    const auto& a = lhs.interval;
    const auto& b = rhs.interval;
    return std::tie(a.fromDepthMetres, a.sourceRow) < std::tie(b.fromDepthMetres, b.sourceRow);
  });
  if (candidates.empty()) return;
  auto* farthest = &candidates.front();
  for (auto& candidate : std::span(candidates).subspan(1)) {
    if (candidate.interval.fromDepthMetres < farthest->interval.toDepthMetres) {
      candidate.overlapping = true;
      farthest->overlapping = true;
    }
    if (candidate.interval.toDepthMetres > farthest->interval.toDepthMetres) farthest = &candidate;
  }
  for (auto& candidate : candidates) {
    auto& interval = candidate.interval;
    if (candidate.overlapping) {
      data.diagnostics.push_back({IntervalLabel(hole.id, interval.sourceRow), "Overlapping depth interval omitted."});
    } else if (!interval.lithology.empty()) {
      hole.intervals.push_back(std::move(interval));
    }
  }
}

bool Nondegenerate(const SitePoint& a, const SitePoint& b, const SitePoint& c) {
  const SitePoint u{b[0] - a[0], b[1] - a[1], b[2] - a[2]}, v{c[0] - a[0], c[1] - a[1], c[2] - a[2]};
  return u[1] * v[2] != u[2] * v[1] || u[2] * v[0] != u[0] * v[2] || u[0] * v[1] != u[1] * v[0];
}

uint32_t VertexIndex(const Json& value, size_t vertices) {
  if (!value.is_number_integer() || value < 0 || value >= vertices)
    throw std::invalid_argument("A surface triangle refers to a vertex outside the surface.");
  return value.get<uint32_t>();
}

template<class ReadRecord>
void ReadUniqueRecords(const Json& records, std::string_view kind, SiteGeologyData& data, std::stop_token stop,
                       ReadRecord readRecord) {
  std::unordered_map<std::string, size_t> counts;
  for (const auto& record : records) {
    const auto id = record.find("id");
    if (id != record.end() && id->is_string() && SafeText(id->get_ref<const std::string&>(), 128))
      ++counts[id->get_ref<const std::string&>()];
  }
  size_t row{};
  for (const auto& record : records) {
    checkModelImportCancellation(stop);
    ++row;
    try {
      const auto id = ReadText(record.at("id"), "Stable ID", 128);
      if (counts.at(id) > 1)
        throw std::invalid_argument("Duplicate ID. Every record with this ID was omitted.");
      readRecord(record, id);
    } catch (const Json::exception& error) {
      data.diagnostics.push_back({RecordLabel(kind, record, row), error.what()});
    } catch (const std::invalid_argument& error) {
      data.diagnostics.push_back({RecordLabel(kind, record, row), error.what()});
    }
  }
}

void ReadBoreholes(const Json& records, SiteGeologyData& data, std::stop_token stop) {
  size_t remaining = kMaxSiteGeologyIntervals;
  ReadUniqueRecords(records, "Borehole", data, stop, [&](const Json& record, const std::string& id) {
    SiteGeologyBorehole hole{.id = id,
        .collarMetres = ReadPoint(record.at("collar"), data.horizontalMetresPerUnit, data.elevationMetresPerUnit),
        .source = ReadProvenance(record.at("source"))};
    const auto direction = ReadText(record.at("direction"), "Borehole direction", 16);
    if (direction != "vertical" && direction != "deviated")
      throw std::invalid_argument("Borehole direction must be vertical or deviated.");
    hole.vertical = direction == "vertical";
    if (const auto it = record.find("totalDepth"); it != record.end()) {
      const auto depth = Metres(*it, data.depthMetresPerUnit, "Total depth");
      if (depth <= 0.0) throw std::invalid_argument("Total depth must be positive.");
      hole.totalDepthMetres = depth;
      hole.loggedDepthMetres = depth;
    }
    const auto& rows = ReadRecords(record, "intervals", remaining);
    remaining -= rows.size();
    ReadIntervals(rows, hole, data, stop);
    if (!hole.vertical)
      data.diagnostics.push_back({"Borehole " + id, "Deviated trajectory unsupported. The log is excluded from the section."});
    data.boreholes.push_back(std::move(hole));
  });
}

void ReadSurfaces(const Json& records, SiteGeologyData& data, std::stop_token stop) {
  size_t verticesRemaining = kMaxSiteGeologyVertices, trianglesRemaining = kMaxSiteGeologyTriangles;
  ReadUniqueRecords(records, "Interpreted surface", data, stop, [&](const Json& record, const std::string& id) {
    SiteGeologySurface surface{.id = id, .name = ReadText(record.at("name"), "Surface name", 256),
        .source = ReadProvenance(record.at("source"))};
    const auto& vertices = ReadArray(record, "vertices", 3, verticesRemaining);
    const auto& triangles = ReadArray(record, "triangles", 1, trianglesRemaining);
    verticesRemaining -= vertices.size();
    trianglesRemaining -= triangles.size();
    surface.verticesMetres.reserve(vertices.size());
    surface.triangles.reserve(triangles.size());
    for (const auto& point : vertices) {
      checkModelImportCancellation(stop);
      surface.verticesMetres.push_back(ReadPoint(point, data.horizontalMetresPerUnit, data.elevationMetresPerUnit));
    }
    for (const auto& input : triangles) {
      checkModelImportCancellation(stop);
      if (!input.is_array() || input.size() != 3)
        throw std::invalid_argument("Each surface triangle needs three zero-based vertex indices.");
      const auto a = VertexIndex(input[0], vertices.size()), b = VertexIndex(input[1], vertices.size());
      const auto c = VertexIndex(input[2], vertices.size());
      if (!Nondegenerate(surface.verticesMetres[a], surface.verticesMetres[b], surface.verticesMetres[c]))
        throw std::invalid_argument("The supplied surface contains a degenerate triangle.");
      surface.triangles.push_back({a, b, c});
    }
    data.surfaces.push_back(std::move(surface));
  });
}

void ReadHeader(const Json& root, SiteGeologyData& data) {
  if (root.at("format") != "VulkanSceneRendererSiteGeology" ||
      !root.at("version").is_number_integer() || root.at("version") != 1)
    throw std::invalid_argument("Expected a VulkanSceneRendererSiteGeology version 1 source.");
  data.horizontalReference = NormalizeSiteReference(ReadText(root.at("horizontalReference"), "Horizontal reference"));
  data.verticalReference = NormalizeSiteReference(ReadText(root.at("verticalReference"), "Vertical reference"));
  if (data.horizontalReference.empty() ||
      (data.horizontalReference.starts_with("EPSG:") && !IsSiteMapEpsgLabel(data.horizontalReference)))
    throw std::invalid_argument("Declare a named projected horizontal reference.");
  if (data.verticalReference.empty()) throw std::invalid_argument("Declare a named vertical reference.");
  data.horizontalMetresPerUnit = Positive(root.at("horizontalMetresPerUnit"), "Horizontal metre scale");
  data.elevationMetresPerUnit = Positive(root.at("elevationMetresPerUnit"), "Elevation metre scale");
  data.depthMetresPerUnit = Positive(root.at("depthMetresPerUnit"), "Depth metre scale");
}

} // namespace

SiteGeologyData LoadSiteGeologyData(const fs::path& path, std::stop_token stop) {
  checkModelImportCancellation(stop);
  if (NormalizeSiteReference(path.extension().string()) != ".VSRGEOLOGY")
    throw std::invalid_argument("Choose a local .vsrgeology source.");
  SiteGeologyData data{.path = fs::absolute(path).lexically_normal()};
  try {
    std::string bytes;
    data.fingerprint = FingerprintFileWhileReading(data.path,
        [&](std::istream& input) { bytes = ReadBytes(input, stop); }, stop);
    const auto root = Parse(bytes, stop);
    ReadHeader(root, data);
    const auto& holes = ReadRecords(root, "boreholes", kMaxSiteGeologyBoreholes);
    const auto& surfaces = ReadRecords(root, "surfaces", kMaxSiteGeologySurfaces);
    if (holes.empty() && surfaces.empty())
      throw std::invalid_argument("Supply at least one borehole or interpreted surface.");
    ReadBoreholes(holes, data, stop);
    ReadSurfaces(surfaces, data, stop);
    checkModelImportCancellation(stop);
  } catch (const Json::exception& error) {
    throw std::invalid_argument("Invalid site geology JSON. " + std::string(error.what()));
  } catch (const std::length_error& error) {
    throw std::invalid_argument(error.what());
  }
  return data;
}

} // namespace container::util
