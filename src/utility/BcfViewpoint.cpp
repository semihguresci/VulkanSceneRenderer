#include "Container/utility/BcfViewpoint.h"

#include "Container/renderer/bim/BimCoordinationOverlay.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/utility/AtomicFile.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <glm/geometric.hpp>
#include <glm/trigonometric.hpp>
#include <miniz/miniz.h>

namespace container::ui::bcf {

struct BcfArchiveSource {
  std::vector<std::pair<std::string, std::string>> rootFiles;
};

struct BcfArchiveTopicSource {
  struct Viewpoint {
    std::string xml;
    std::string canonicalXml;
  };

  std::shared_ptr<const BcfArchiveSource> archive;
  std::string folder;
  std::string markupXml;
  std::string canonicalMarkupXml;
  std::vector<Viewpoint> viewpoints;
};

namespace {

constexpr uint32_t kInvalidIndex = std::numeric_limits<uint32_t>::max();

std::string escapeXml(std::string_view value) {
  std::string escaped;
  escaped.reserve(value.size());
  for (char c : value) {
    switch (c) {
    case '&':
      escaped += "&amp;";
      break;
    case '<':
      escaped += "&lt;";
      break;
    case '>':
      escaped += "&gt;";
      break;
    case '"':
      escaped += "&quot;";
      break;
    case '\'':
      escaped += "&apos;";
      break;
    default:
      escaped.push_back(c);
      break;
    }
  }
  return escaped;
}

std::string unescapeXml(std::string value) {
  auto replaceAll = [](std::string& text, std::string_view from,
                       std::string_view to) {
    size_t offset = 0;
    while ((offset = text.find(from, offset)) != std::string::npos) {
      text.replace(offset, from.size(), to);
      offset += to.size();
    }
  };
  replaceAll(value, "&quot;", "\"");
  replaceAll(value, "&apos;", "'");
  replaceAll(value, "&gt;", ">");
  replaceAll(value, "&lt;", "<");
  replaceAll(value, "&amp;", "&");
  return value;
}

std::string scalar(float value) {
  std::ostringstream stream;
  stream << std::setprecision(9) << value;
  return stream.str();
}

std::string scalar(uint32_t value) {
  return value == kInvalidIndex ? "" : std::to_string(value);
}

std::string scalar(bool value) { return value ? "true" : "false"; }

uint64_t appendFnv1a(uint64_t hash, std::string_view value) {
  constexpr uint64_t kFnvPrime = 1099511628211ull;
  for (const char c : value) {
    hash ^= static_cast<unsigned char>(c);
    hash *= kFnvPrime;
  }
  return hash;
}

std::string hex64(uint64_t value) {
  std::ostringstream stream;
  stream << std::hex << std::setfill('0') << std::setw(16) << value;
  return stream.str();
}

std::string pinGuid(const BcfPin& pin, std::string_view topicGuid) {
  if (!pin.guid.empty()) {
    return pin.guid;
  }
  return StablePinGuid(pin.ifcGuid, pin.sourceId, topicGuid);
}

glm::vec3 cameraDirection(const TransformControls& camera) {
  const float yaw = glm::radians(camera.rotationDegrees.y);
  const float pitch = glm::radians(camera.rotationDegrees.x);
  glm::vec3 forward{};
  forward.x = std::cos(yaw) * std::cos(pitch);
  forward.y = std::sin(pitch);
  forward.z = -std::sin(yaw) * std::cos(pitch);
  const float length = glm::length(forward);
  return length > 0.0f ? forward / length : glm::vec3{0.0f, 0.0f, -1.0f};
}

glm::vec3 cameraUp(const glm::vec3& forward) {
  const glm::vec3 worldUp{0.0f, 1.0f, 0.0f};
  glm::vec3 right = glm::cross(forward, worldUp);
  if (glm::length(right) <= 1.0e-6f) {
    right = {1.0f, 0.0f, 0.0f};
  } else {
    right = glm::normalize(right);
  }
  return glm::normalize(glm::cross(right, forward));
}

bool finiteVector(const glm::vec3& value) {
  return std::isfinite(value.x) && std::isfinite(value.y) &&
         std::isfinite(value.z);
}

bool nonDefaultVector(const glm::vec3& value) {
  return value.x != 0.0f || value.y != 0.0f || value.z != 0.0f;
}

std::string lowerAscii(std::string_view value) {
  std::string lowered(value);
  std::ranges::transform(lowered, lowered.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return lowered;
}

std::string_view disciplinePresetName(
    container::renderer::BimDisciplinePreset preset) {
  switch (preset) {
  case container::renderer::BimDisciplinePreset::None:
    return "None";
  case container::renderer::BimDisciplinePreset::Architecture:
    return "Architecture";
  case container::renderer::BimDisciplinePreset::MepXray:
    return "MepXray";
  }
  return "None";
}

container::renderer::BimDisciplinePreset disciplinePresetFromString(
    std::string_view value,
    container::renderer::BimDisciplinePreset fallback) {
  const std::string lowered = lowerAscii(value);
  if (lowered == "none" || lowered == "0") {
    return container::renderer::BimDisciplinePreset::None;
  }
  if (lowered == "architecture" || lowered == "1") {
    return container::renderer::BimDisciplinePreset::Architecture;
  }
  if (lowered == "mepxray" || lowered == "mep-xray" ||
      lowered == "mep_xray" || lowered == "2") {
    return container::renderer::BimDisciplinePreset::MepXray;
  }
  return fallback;
}

void writeVector(std::ostringstream& stream, std::string_view tag,
                 const glm::vec3& value, int indent) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << '<' << tag << ">\n";
  stream << spaces << "  <X>" << scalar(value.x) << "</X>\n";
  stream << spaces << "  <Y>" << scalar(value.y) << "</Y>\n";
  stream << spaces << "  <Z>" << scalar(value.z) << "</Z>\n";
  stream << spaces << "</" << tag << ">\n";
}

void writeTextElement(std::ostringstream& stream, std::string_view tag,
                      std::string_view value, int indent) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << '<' << tag << '>' << escapeXml(value) << "</" << tag
         << ">\n";
}

void writeTextElements(std::ostringstream& stream, std::string_view groupTag,
                       std::string_view itemTag,
                       const std::vector<std::string>& values, int indent) {
  if (values.empty()) {
    return;
  }
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << '<' << groupTag << ">\n";
  for (const std::string& value : values) {
    writeTextElement(stream, itemTag, value, indent + 2);
  }
  stream << spaces << "</" << groupTag << ">\n";
}

void writeAttribute(std::ostringstream& stream, std::string_view name,
                    std::string_view value) {
  stream << ' ' << name << "=\"" << escapeXml(value) << '"';
}

void writeOptionalAttribute(std::ostringstream& stream, std::string_view name,
                            std::string_view value) {
  if (!value.empty()) {
    writeAttribute(stream, name, value);
  }
}

void writeAttribute(std::ostringstream& stream, std::string_view name,
                    bool value) {
  writeAttribute(stream, name, scalar(value));
}

void writeAttribute(std::ostringstream& stream, std::string_view name,
                    float value) {
  writeAttribute(stream, name, scalar(value));
}

void writeAttribute(std::ostringstream& stream, std::string_view name,
                    uint32_t value) {
  writeAttribute(stream, name, scalar(value));
}

bool hasContainerMarkup(const BcfViewpointMarkup& markup) {
  return !markup.guid.empty() || !markup.viewpointFile.empty() ||
         !markup.snapshotFile.empty() || !markup.pins.empty() ||
         !markup.lines.empty();
}

void writePin(std::ostringstream& stream, const BcfPin& pin, int indent,
              std::string_view topicGuid) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  const bool writeLocation =
      finiteVector(pin.location) &&
      (pin.hasLocation || nonDefaultVector(pin.location));
  stream << spaces << "<Pin";
  writeOptionalAttribute(stream, "Guid", pinGuid(pin, topicGuid));
  writeOptionalAttribute(stream, "Label", pin.label);
  writeOptionalAttribute(stream, "IfcGuid", pin.ifcGuid);
  writeOptionalAttribute(stream, "AuthoringToolId", pin.sourceId);
  if (!writeLocation) {
    stream << "/>\n";
    return;
  }
  stream << ">\n";
  writeVector(stream, "Location", pin.location, indent + 2);
  stream << spaces << "</Pin>\n";
}

void writeMarkupLine(std::ostringstream& stream, const BcfMarkupLine& line,
                     int indent) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << "<MarkupLine";
  writeOptionalAttribute(stream, "Guid", line.guid);
  writeOptionalAttribute(stream, "Label", line.label);
  writeAttribute(stream, "ColorR", line.color.r);
  writeAttribute(stream, "ColorG", line.color.g);
  writeAttribute(stream, "ColorB", line.color.b);
  stream << ">\n";
  writeVector(stream, "Start", line.start, indent + 2);
  writeVector(stream, "End", line.end, indent + 2);
  stream << spaces << "</MarkupLine>\n";
}

void writeContainerMarkup(std::ostringstream& stream,
                          const BcfViewpointMarkup& markup, int indent,
                          std::string_view topicGuid = {}) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << "<ContainerMarkup";
  writeOptionalAttribute(stream, "Guid", markup.guid);
  writeOptionalAttribute(stream, "Viewpoint", markup.viewpointFile);
  writeOptionalAttribute(stream, "Snapshot", markup.snapshotFile);
  if (markup.pins.empty() && markup.lines.empty()) {
    stream << "/>\n";
    return;
  }
  stream << ">\n";
  for (const BcfPin& pin : markup.pins) {
    writePin(stream, pin, indent + 2, topicGuid);
  }
  for (const BcfMarkupLine& line : markup.lines) {
    writeMarkupLine(stream, line, indent + 2);
  }
  stream << spaces << "</ContainerMarkup>\n";
}

void writeFilter(std::ostringstream& stream, const BimFilterState& filter) {
  stream << "    <BimFilter";
  writeAttribute(stream, "TypeEnabled", filter.typeFilterEnabled);
  writeAttribute(stream, "Type", filter.type);
  writeAttribute(stream, "StoreyEnabled", filter.storeyFilterEnabled);
  writeAttribute(stream, "Storey", filter.storey);
  writeAttribute(stream, "MaterialEnabled", filter.materialFilterEnabled);
  writeAttribute(stream, "Material", filter.material);
  writeAttribute(stream, "DisciplineEnabled", filter.disciplineFilterEnabled);
  writeAttribute(stream, "Discipline", filter.discipline);
  writeAttribute(stream, "DisciplinePreset",
                 disciplinePresetName(filter.disciplinePreset));
  writeAttribute(stream, "PhaseEnabled", filter.phaseFilterEnabled);
  writeAttribute(stream, "Phase", filter.phase);
  writeAttribute(stream, "FireRatingEnabled", filter.fireRatingFilterEnabled);
  writeAttribute(stream, "FireRating", filter.fireRating);
  writeAttribute(stream, "LoadBearingEnabled", filter.loadBearingFilterEnabled);
  writeAttribute(stream, "LoadBearing", filter.loadBearing);
  writeAttribute(stream, "StatusEnabled", filter.statusFilterEnabled);
  writeAttribute(stream, "Status", filter.status);
  writeAttribute(stream, "IsolateSelection", filter.isolateSelection);
  writeAttribute(stream, "HideSelection", filter.hideSelection);
  stream << "/>\n";
}

void writePhaseTimeline(std::ostringstream& stream,
                        const BimPhaseTimelineUiState& timeline) {
  stream << "    <PhaseTimeline";
  writeAttribute(stream, "Enabled", timeline.enabled);
  writeAttribute(stream, "ActivePhaseIndex", timeline.activePhaseIndex);
  writeAttribute(stream, "ShowExisting", timeline.showExisting);
  writeAttribute(stream, "ShowNew", timeline.showNew);
  writeAttribute(stream, "ShowDemolished", timeline.showDemolished);
  writeAttribute(stream, "GhostFuture", timeline.ghostFuture);
  stream << "/>\n";
}

std::optional<std::string_view> openTag(std::string_view xml,
                                        std::string_view tag) {
  const std::string opening = "<" + std::string(tag);
  size_t begin = 0;
  while ((begin = xml.find(opening, begin)) != std::string_view::npos) {
    const size_t afterName = begin + opening.size();
    if (afterName >= xml.size() || xml[afterName] == '>' ||
        xml[afterName] == '/' ||
        std::isspace(static_cast<unsigned char>(xml[afterName])) != 0) {
      const size_t end = xml.find('>', begin);
      if (end == std::string_view::npos) {
        return std::nullopt;
      }
      return xml.substr(begin, end - begin + 1u);
    }
    begin = afterName;
  }
  return std::nullopt;
}

std::string trim(std::string_view value) {
  size_t begin = 0;
  while (begin < value.size() &&
         std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  size_t end = value.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(value[end - 1u])) != 0) {
    --end;
  }
  return std::string(value.substr(begin, end - begin));
}

std::optional<std::string> attribute(std::string_view tag,
                                     std::string_view name) {
  constexpr std::string_view whitespace = " \t\r\n";
  size_t position = tag.find_first_of(whitespace);
  while ((position = tag.find_first_not_of(whitespace, position)) !=
         std::string_view::npos) {
    if (tag[position] == '/' || tag[position] == '>') {
      break;
    }
    const size_t nameEnd = tag.find_first_of(" \t\r\n=/>", position);
    if (nameEnd == std::string_view::npos) {
      break;
    }
    const std::string_view foundName = tag.substr(position, nameEnd - position);
    const size_t equals = tag.find_first_not_of(whitespace, nameEnd);
    if (equals == std::string_view::npos || tag[equals] != '=') {
      break;
    }
    const size_t quote = tag.find_first_not_of(whitespace, equals + 1u);
    if (quote == std::string_view::npos ||
        (tag[quote] != '"' && tag[quote] != '\'')) {
      break;
    }
    const size_t end = tag.find(tag[quote], quote + 1u);
    if (end == std::string_view::npos) {
      break;
    }
    if (foundName == name) {
      return unescapeXml(std::string(tag.substr(quote + 1u, end - quote - 1u)));
    }
    position = end + 1u;
  }
  return std::nullopt;
}

float floatAttribute(std::string_view tag, std::string_view name,
                     float fallback) {
  const auto value = attribute(tag, name);
  if (!value || value->empty()) {
    return fallback;
  }
  char* end = nullptr;
  const double parsed = std::strtod(value->c_str(), &end);
  if (end == value->c_str() || end == nullptr || *end != '\0' ||
      !std::isfinite(parsed) ||
      std::abs(parsed) > std::numeric_limits<float>::max()) {
    return fallback;
  }
  return static_cast<float>(parsed);
}

uint32_t uintAttribute(std::string_view tag, std::string_view name,
                       uint32_t fallback) {
  const auto value = attribute(tag, name);
  if (!value || value->empty()) {
    return fallback;
  }
  try {
    const unsigned long parsed = std::stoul(*value);
    if (parsed <= std::numeric_limits<uint32_t>::max()) {
      return static_cast<uint32_t>(parsed);
    }
  } catch (...) {
  }
  return fallback;
}

bool boolAttribute(std::string_view tag, std::string_view name,
                   bool fallback) {
  auto value = attribute(tag, name);
  if (!value) {
    return fallback;
  }
  std::ranges::transform(*value, value->begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  if (*value == "true" || *value == "1") {
    return true;
  }
  if (*value == "false" || *value == "0") {
    return false;
  }
  return fallback;
}

std::string stringAttribute(std::string_view tag, std::string_view name) {
  return attribute(tag, name).value_or("");
}

std::string firstStringAttribute(std::string_view tag,
                                 std::initializer_list<std::string_view> names) {
  for (std::string_view name : names) {
    if (auto value = attribute(tag, name)) {
      return *value;
    }
  }
  return {};
}

void readFilter(std::string_view tag, BimFilterState& filter) {
  filter.typeFilterEnabled = boolAttribute(tag, "TypeEnabled", false);
  filter.type = stringAttribute(tag, "Type");
  filter.storeyFilterEnabled = boolAttribute(tag, "StoreyEnabled", false);
  filter.storey = stringAttribute(tag, "Storey");
  filter.materialFilterEnabled = boolAttribute(tag, "MaterialEnabled", false);
  filter.material = stringAttribute(tag, "Material");
  filter.disciplineFilterEnabled =
      boolAttribute(tag, "DisciplineEnabled", false);
  filter.discipline = stringAttribute(tag, "Discipline");
  filter.disciplinePreset = disciplinePresetFromString(
      stringAttribute(tag, "DisciplinePreset"), filter.disciplinePreset);
  filter.phaseFilterEnabled = boolAttribute(tag, "PhaseEnabled", false);
  filter.phase = stringAttribute(tag, "Phase");
  filter.fireRatingFilterEnabled =
      boolAttribute(tag, "FireRatingEnabled", false);
  filter.fireRating = stringAttribute(tag, "FireRating");
  filter.loadBearingFilterEnabled =
      boolAttribute(tag, "LoadBearingEnabled", false);
  filter.loadBearing = stringAttribute(tag, "LoadBearing");
  filter.statusFilterEnabled = boolAttribute(tag, "StatusEnabled", false);
  filter.status = stringAttribute(tag, "Status");
  filter.isolateSelection = boolAttribute(tag, "IsolateSelection", false);
  filter.hideSelection = boolAttribute(tag, "HideSelection", false);
}

void readPhaseTimeline(std::string_view tag,
                       BimPhaseTimelineUiState& timeline) {
  timeline.enabled = boolAttribute(tag, "Enabled", false);
  timeline.activePhaseIndex =
      uintAttribute(tag, "ActivePhaseIndex", timeline.activePhaseIndex);
  timeline.showExisting = boolAttribute(tag, "ShowExisting", true);
  timeline.showNew = boolAttribute(tag, "ShowNew", true);
  timeline.showDemolished = boolAttribute(tag, "ShowDemolished", false);
  timeline.ghostFuture = boolAttribute(tag, "GhostFuture", false);
}

std::optional<std::string_view> tagBody(std::string_view xml,
                                        std::string_view tag) {
  const std::string opening = "<" + std::string(tag);
  size_t begin = 0;
  while ((begin = xml.find(opening, begin)) != std::string_view::npos) {
    const size_t afterName = begin + opening.size();
    if (afterName < xml.size() && xml[afterName] != '>' &&
        xml[afterName] != '/' &&
        std::isspace(static_cast<unsigned char>(xml[afterName])) == 0) {
      begin = afterName;
      continue;
    }
    const size_t openEnd = xml.find('>', begin);
    if (openEnd == std::string_view::npos || xml[openEnd - 1u] == '/') {
      return std::nullopt;
    }
    const std::string closing = "</" + std::string(tag) + ">";
    const size_t closeBegin = xml.find(closing, openEnd + 1u);
    if (closeBegin == std::string_view::npos) {
      return std::nullopt;
    }
    return xml.substr(openEnd + 1u, closeBegin - openEnd - 1u);
  }
  return std::nullopt;
}

std::string stringElement(std::string_view xml, std::string_view tag) {
  const auto body = tagBody(xml, tag);
  return body ? unescapeXml(trim(*body)) : std::string{};
}

struct XmlElementView {
  std::string_view tag;
  std::string_view body;
};

bool tagNameBoundary(std::string_view xml, size_t afterName) {
  return afterName >= xml.size() || xml[afterName] == '>' ||
         xml[afterName] == '/' ||
         std::isspace(static_cast<unsigned char>(xml[afterName])) != 0;
}

std::vector<XmlElementView> elements(std::string_view xml,
                                     std::string_view tag) {
  std::vector<XmlElementView> views;
  const std::string opening = "<" + std::string(tag);
  const std::string closing = "</" + std::string(tag) + ">";
  size_t begin = 0;
  while ((begin = xml.find(opening, begin)) != std::string_view::npos) {
    const size_t afterName = begin + opening.size();
    if (!tagNameBoundary(xml, afterName)) {
      begin = afterName;
      continue;
    }
    const size_t openEnd = xml.find('>', begin);
    if (openEnd == std::string_view::npos) {
      break;
    }

    const std::string_view tagView = xml.substr(begin, openEnd - begin + 1u);
    if (openEnd > begin && xml[openEnd - 1u] == '/') {
      views.push_back({tagView, {}});
      begin = openEnd + 1u;
      continue;
    }

    size_t search = openEnd + 1u;
    size_t closeBegin = std::string_view::npos;
    uint32_t depth = 1u;
    while (depth > 0u) {
      size_t nextOpen = xml.find(opening, search);
      while (nextOpen != std::string_view::npos &&
             !tagNameBoundary(xml, nextOpen + opening.size())) {
        nextOpen = xml.find(opening, nextOpen + opening.size());
      }
      const size_t nextClose = xml.find(closing, search);
      if (nextClose == std::string_view::npos) {
        closeBegin = std::string_view::npos;
        break;
      }
      if (nextOpen != std::string_view::npos && nextOpen < nextClose) {
        ++depth;
        search = nextOpen + opening.size();
        continue;
      }
      --depth;
      if (depth == 0u) {
        closeBegin = nextClose;
      }
      search = nextClose + closing.size();
    }
    if (closeBegin == std::string_view::npos) {
      break;
    }
    views.push_back(
        {tagView, xml.substr(openEnd + 1u, closeBegin - openEnd - 1u)});
    begin = closeBegin + closing.size();
  }
  return views;
}

std::vector<std::string> stringElements(std::string_view xml,
                                        std::string_view tag) {
  std::vector<std::string> values;
  for (const XmlElementView element : elements(xml, tag)) {
    values.push_back(unescapeXml(trim(element.body)));
  }
  return values;
}

std::vector<std::string> groupedStringElements(std::string_view xml,
                                               std::string_view groupTag,
                                               std::string_view itemTag) {
  const auto body = tagBody(xml, groupTag);
  return body ? stringElements(*body, itemTag) : std::vector<std::string>{};
}

std::optional<glm::vec3> vectorElement(std::string_view xml,
                                       std::string_view tag);

std::vector<BcfPin> readPins(std::string_view xml) {
  std::vector<BcfPin> pins;
  for (const XmlElementView pinElement : elements(xml, "Pin")) {
    BcfPin pin{};
    pin.guid = stringAttribute(pinElement.tag, "Guid");
    pin.label = stringAttribute(pinElement.tag, "Label");
    pin.ifcGuid = firstStringAttribute(pinElement.tag, {"IfcGuid", "ifcGuid"});
    pin.sourceId = firstStringAttribute(
        pinElement.tag, {"AuthoringToolId", "SourceId", "OriginatingSystem"});
    if (const auto location = vectorElement(pinElement.body, "Location")) {
      pin.hasLocation = true;
      pin.location = *location;
    } else if (const auto point = vectorElement(pinElement.body, "Point")) {
      pin.hasLocation = true;
      pin.location = *point;
    }
    pins.push_back(std::move(pin));
  }
  return pins;
}

std::vector<BcfMarkupLine> readMarkupLines(std::string_view xml) {
  std::vector<BcfMarkupLine> lines;
  for (const XmlElementView lineElement : elements(xml, "MarkupLine")) {
    const auto start = vectorElement(lineElement.body, "Start");
    const auto end = vectorElement(lineElement.body, "End");
    if (!start || !end) {
      continue;
    }

    BcfMarkupLine line{};
    line.guid = stringAttribute(lineElement.tag, "Guid");
    line.label = stringAttribute(lineElement.tag, "Label");
    line.start = *start;
    line.end = *end;
    line.color.r = floatAttribute(lineElement.tag, "ColorR", 1.0f);
    line.color.g = floatAttribute(lineElement.tag, "ColorG", 1.0f);
    line.color.b = floatAttribute(lineElement.tag, "ColorB", 1.0f);
    lines.push_back(std::move(line));
  }
  return lines;
}

BcfViewpointMarkup readViewpointMarkup(std::string_view tag,
                                       std::string_view body) {
  BcfViewpointMarkup markup{};
  markup.guid = stringAttribute(tag, "Guid");
  markup.viewpointFile = stringAttribute(tag, "Viewpoint");
  markup.snapshotFile = stringAttribute(tag, "Snapshot");
  if (markup.viewpointFile.empty()) {
    markup.viewpointFile = stringElement(body, "Viewpoint");
  }
  if (markup.snapshotFile.empty()) {
    markup.snapshotFile = stringElement(body, "Snapshot");
  }
  if (const auto containerBody = tagBody(body, "ContainerMarkup")) {
    if (const auto containerTag = openTag(body, "ContainerMarkup")) {
      if (markup.guid.empty()) {
        markup.guid = stringAttribute(*containerTag, "Guid");
      }
      if (markup.viewpointFile.empty()) {
        markup.viewpointFile = stringAttribute(*containerTag, "Viewpoint");
      }
      if (markup.snapshotFile.empty()) {
        markup.snapshotFile = stringAttribute(*containerTag, "Snapshot");
      }
    }
    markup.pins = readPins(*containerBody);
    markup.lines = readMarkupLines(*containerBody);
  } else {
    markup.pins = readPins(body);
    markup.lines = readMarkupLines(body);
  }
  return markup;
}

void ensurePinGuids(BcfMarkup& markup) {
  for (BcfViewpointMarkup& viewpoint : markup.viewpoints) {
    for (BcfPin& pin : viewpoint.pins) {
      if (pin.guid.empty()) {
        pin.guid = StablePinGuid(pin.ifcGuid, pin.sourceId, markup.topic.guid);
      }
    }
  }
}

std::optional<float> floatElement(std::string_view xml,
                                  std::string_view tag) {
  const auto body = tagBody(xml, tag);
  if (!body) {
    return std::nullopt;
  }
  std::string text(*body);
  char* end = nullptr;
  const double parsed = std::strtod(text.c_str(), &end);
  if (end == text.c_str() || end == nullptr || !std::isfinite(parsed) ||
      std::abs(parsed) > std::numeric_limits<float>::max()) {
    return std::nullopt;
  }
  while (*end != '\0') {
    if (std::isspace(static_cast<unsigned char>(*end)) == 0) {
      return std::nullopt;
    }
    ++end;
  }
  return static_cast<float>(parsed);
}

std::optional<glm::vec3> vectorElement(std::string_view xml,
                                       std::string_view tag) {
  const auto body = tagBody(xml, tag);
  if (!body) {
    return std::nullopt;
  }
  const auto x = floatElement(*body, "X");
  const auto y = floatElement(*body, "Y");
  const auto z = floatElement(*body, "Z");
  if (!x || !y || !z) {
    return std::nullopt;
  }
  return glm::vec3{*x, *y, *z};
}

bool readStandardCamera(std::string_view xml, ViewpointSnapshotState& snapshot) {
  ViewpointProjectionState projection{};
  auto cameraBody = tagBody(xml, "PerspectiveCamera");
  if (!cameraBody) {
    cameraBody = tagBody(xml, "OrthogonalCamera");
    projection.orthographic = true;
  }
  if (!cameraBody) {
    return false;
  }
  const auto position = vectorElement(*cameraBody, "CameraViewPoint");
  const auto direction = vectorElement(*cameraBody, "CameraDirection");
  if (!position || !direction) {
    return false;
  }

  const float directionLength = glm::length(*direction);
  if (!std::isfinite(directionLength) || directionLength <= 1.0e-6f) {
    return false;
  }
  const auto aspectRatio = floatElement(*cameraBody, "AspectRatio");
  if (openTag(*cameraBody, "AspectRatio") &&
      (!aspectRatio || *aspectRatio <= 0.0f)) {
    return false;
  }
  projection.aspectRatio = aspectRatio.value_or(projection.aspectRatio);
  if (projection.orthographic) {
    const auto height = floatElement(*cameraBody, "ViewToWorldScale");
    if (!height || *height <= 0.0f) {
      return false;
    }
    projection.orthographicViewHeight = *height;
  } else {
    const auto fov = floatElement(*cameraBody, "FieldOfView");
    if (openTag(*cameraBody, "FieldOfView") &&
        (!fov || *fov <= 0.0f || *fov >= 180.0f)) {
      return false;
    }
    projection.verticalFieldOfViewDegrees =
        fov.value_or(projection.verticalFieldOfViewDegrees);
  }

  TransformControls& camera = snapshot.camera;
  const glm::vec3 forward = *direction / directionLength;
  camera.position = *position;
  camera.rotationDegrees.x =
      glm::degrees(std::asin(std::clamp(forward.y, -1.0f, 1.0f)));
  camera.rotationDegrees.y = glm::degrees(std::atan2(-forward.z, forward.x));
  camera.rotationDegrees.z = 0.0f;
  camera.scale = {1.0f, 1.0f, 1.0f};
  snapshot.projection = projection;
  return true;
}

void readStandardComponentSelection(std::string_view xml,
                                    ViewpointSnapshotState& snapshot) {
  const auto selection = tagBody(xml, "Selection");
  if (!selection) {
    return;
  }
  for (const auto& component : elements(*selection, "Component")) {
    ViewpointBimComponent identity;
    identity.guid = firstStringAttribute(component.tag, {"IfcGuid", "ifcGuid"});
    identity.sourceId = stringAttribute(component.tag, "AuthoringToolId");
    if (identity.sourceId.empty()) {
      identity.sourceId = stringElement(component.body, "AuthoringToolId");
    }
    if (identity.sourceId.empty()) {
      identity.sourceId = stringAttribute(component.tag, "OriginatingSystem");
    }
    if (identity.sourceId.empty()) {
      identity.sourceId = stringElement(component.body, "OriginatingSystem");
    }
    if (identity.guid.empty() && identity.sourceId.empty()) continue;
    if (snapshot.selectedBimGuid.empty() && snapshot.selectedBimSourceId.empty()) {
      snapshot.selectedBimGuid = std::move(identity.guid);
      snapshot.selectedBimSourceId = std::move(identity.sourceId);
    } else if (snapshot.selectedBimGuid != identity.guid || snapshot.selectedBimSourceId != identity.sourceId) {
      snapshot.additionalBimSelections.push_back(std::move(identity));
    }
  }
}

std::optional<std::string> readTextFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return std::nullopt;
  }
  try {
    return std::string((std::istreambuf_iterator<char>(file)),
                       std::istreambuf_iterator<char>());
  } catch (const std::ios_base::failure&) {
    return std::nullopt;
  }
}

bool writeTextFile(const std::filesystem::path& path, std::string_view text) {
  if (path.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      return false;
    }
  }
  std::ofstream file(path, std::ios::binary);
  if (!file) {
    return false;
  }
  file << text;
  return static_cast<bool>(file);
}

bool safeRelativePath(const std::filesystem::path& path) {
  if (path.empty() || path.is_absolute()) {
    return false;
  }
  for (const std::filesystem::path& part : path) {
    if (part == "..") {
      return false;
    }
  }
  return true;
}

std::string defaultViewpointFile(size_t index) {
  std::ostringstream stream;
  stream << "viewpoint-" << std::setfill('0') << std::setw(4)
         << (index + 1u) << ".bcfv";
  return stream.str();
}

BcfViewpointMarkup mergedViewpointMarkup(const BcfViewpointMarkup& markup,
                                         const BcfViewpointMarkup& fallback,
                                         size_t index) {
  BcfViewpointMarkup result = markup;
  if (result.guid.empty()) {
    result.guid = fallback.guid.empty()
                      ? "viewpoint-" + std::to_string(index + 1u)
                      : fallback.guid;
  }
  if (result.viewpointFile.empty()) {
    result.viewpointFile =
        fallback.viewpointFile.empty() ? defaultViewpointFile(index)
                                       : fallback.viewpointFile;
  }
  if (result.snapshotFile.empty()) {
    result.snapshotFile = fallback.snapshotFile;
  }
  if (result.pins.empty()) {
    result.pins = fallback.pins;
  }
  if (result.lines.empty()) {
    result.lines = fallback.lines;
  }
  return result;
}

std::optional<std::string> archiveRelativePath(std::string_view path) {
  std::string value(path);
  std::replace(value.begin(), value.end(), '\\', '/');
  if (value.empty() || value.front() == '/' ||
      value.find(':') != std::string::npos ||
      std::any_of(value.begin(), value.end(), [](unsigned char c) {
        return c < 0x20u || c == 0x7fu;
      })) {
    return std::nullopt;
  }

  size_t begin = 0;
  while (begin <= value.size()) {
    const size_t end = value.find('/', begin);
    const std::string_view part =
        end == std::string::npos
            ? std::string_view(value).substr(begin)
            : std::string_view(value).substr(begin, end - begin);
    if (part.empty() || part == "." || part == "..") {
      return std::nullopt;
    }
    if (end == std::string::npos) {
      break;
    }
    begin = end + 1u;
  }

  return value;
}

std::string archiveEntryKey(std::string_view name) {
  std::string key(name);
  for (char& c : key) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return key;
}

std::string archiveTopicFolderName(std::string_view topicGuid) {
  std::string folder;
  folder.reserve(topicGuid.empty() ? 5u : topicGuid.size());
  for (const unsigned char c : topicGuid) {
    if (std::isalnum(c) != 0 || c == '-' || c == '_' || c == '.') {
      folder.push_back(static_cast<char>(c));
    } else {
      folder.push_back('_');
    }
  }
  if (folder.empty() || folder == "." || folder == "..") {
    return "topic";
  }
  return folder;
}

std::string archiveJoin(std::string_view folder, std::string_view relativePath) {
  if (folder.empty()) {
    return std::string(relativePath);
  }
  return std::string(folder) + "/" + std::string(relativePath);
}

BcfMarkup normalizedTopicMarkup(const BcfTopicFolder& topic, bool project) {
  BcfMarkup markup = topic.markup;
  const size_t viewpointCount =
      std::max(markup.viewpoints.size(), topic.viewpoints.size());
  markup.viewpoints.resize(viewpointCount);
  for (size_t i = 0; i < viewpointCount; ++i) {
    const BcfViewpointMarkup& fallback =
        i < topic.viewpoints.size() ? topic.viewpoints[i].markup
                                    : BcfViewpointMarkup{};
    BcfViewpointMarkup& viewpoint = markup.viewpoints[i];
    const bool hasCamera =
        i < topic.viewpoints.size() && topic.viewpoints[i].snapshot;
    const bool hasReference =
        !viewpoint.viewpointFile.empty() || !fallback.viewpointFile.empty();
    viewpoint = mergedViewpointMarkup(viewpoint, fallback, i);
    if (project && !hasCamera && !hasReference) {
      viewpoint.viewpointFile.clear();
    }
    if (const auto path = archiveRelativePath(viewpoint.viewpointFile)) {
      viewpoint.viewpointFile = *path;
    }
    if (const auto path = archiveRelativePath(viewpoint.snapshotFile)) {
      viewpoint.snapshotFile = *path;
    }
  }
  ensurePinGuids(markup);
  return markup;
}

void archiveError(std::string* error, std::string message) {
  if (error) {
    *error = std::move(message);
  }
}

bool addArchiveEntry(mz_zip_archive& zip, const std::string& name,
                     std::string_view data, std::string* error) {
  if (!mz_zip_writer_add_mem(&zip, name.c_str(), data.data(), data.size(),
                             MZ_BEST_COMPRESSION)) {
    archiveError(error, "Cannot write archive entry '" + name + "'.");
    return false;
  }
  return true;
}

bool writeArchiveTopic(mz_zip_archive& zip, const BcfTopicFolder& topic,
                       std::string_view folder, bool project,
                       bool preserveSourceMarkup, std::string* error) {
  BcfMarkup markup = normalizedTopicMarkup(topic, project);
  const std::string markupName = archiveJoin(folder, "markup.bcf");
  std::unordered_map<std::string, std::optional<std::string_view>> files;
  files.emplace("markup.bcf", std::nullopt);
  for (size_t i = 0; i < markup.viewpoints.size(); ++i) {
    BcfViewpointMarkup& viewpoint = markup.viewpoints[i];
    const BcfTopicViewpoint* entry =
        i < topic.viewpoints.size() ? &topic.viewpoints[i] : nullptr;

    if (!viewpoint.viewpointFile.empty()) {
      const auto relativePath = archiveRelativePath(viewpoint.viewpointFile);
      if (!relativePath) {
        archiveError(error, markupName + ": invalid viewpoint path '" +
                                viewpoint.viewpointFile + "'.");
        return false;
      }
      viewpoint.viewpointFile = *relativePath;
      if (entry && entry->snapshot) {
        if (!files.try_emplace(archiveEntryKey(*relativePath)).second) {
          archiveError(error, markupName + ": duplicate archive entry '" +
                                  *relativePath + "'.");
          return false;
        }
        const std::string generated =
            ExportVisualizationInfo(*entry->snapshot, viewpoint);
        std::string_view data = generated;
        if (topic.archiveSource && i < topic.archiveSource->viewpoints.size()) {
          const auto& source = topic.archiveSource->viewpoints[i];
          if (source.canonicalXml == generated) {
            data = source.xml;
          }
        }
        if (!addArchiveEntry(zip, archiveJoin(folder, *relativePath), data, error)) {
          return false;
        }
      } else if (project) {
        archiveError(error, markupName + ": missing viewpoint data for '" +
                                *relativePath + "'.");
        return false;
      }
    }

    const bool hasImage = entry && entry->snapshotImage;
    if (viewpoint.snapshotFile.empty() && !hasImage) {
      continue;
    }
    if (!hasImage && !project) {
      continue;
    }
    const auto relativePath = archiveRelativePath(viewpoint.snapshotFile);
    if (!relativePath) {
      archiveError(error, markupName + ": invalid snapshot path '" +
                              viewpoint.snapshotFile + "'.");
      return false;
    }
    viewpoint.snapshotFile = *relativePath;
    if (!hasImage || entry->snapshotImage->empty()) {
      archiveError(error, markupName + ": missing snapshot data for '" +
                              *relativePath + "'.");
      return false;
    }
    const std::string_view image = *entry->snapshotImage;
    const auto [file, inserted] =
        files.try_emplace(archiveEntryKey(*relativePath), image);
    if (!inserted) {
      if (file->second != image) {
        archiveError(error, markupName + ": duplicate archive entry '" +
                                *relativePath + "'.");
        return false;
      }
      continue;
    }
    if (!addArchiveEntry(zip, archiveJoin(folder, *relativePath), image, error)) {
      return false;
    }
  }

  const std::string markupXml =
      preserveSourceMarkup ? topic.archiveSource->markupXml : ExportMarkup(markup);
  return addArchiveEntry(zip, markupName, markupXml, error);
}

std::optional<std::string> extractArchiveText(mz_zip_archive& zip,
                                              mz_uint fileIndex) {
  size_t size = 0u;
  const std::unique_ptr<void, decltype(&mz_free)> data(
      mz_zip_reader_extract_to_heap(&zip, fileIndex, &size, 0), mz_free);
  if (!data) {
    return std::nullopt;
  }
  return std::string(static_cast<const char*>(data.get()), size);
}

struct BcfArchiveIndex {
  std::unordered_map<std::string, mz_uint> files;
  std::vector<std::string> markups;
};

std::optional<BcfArchiveIndex> indexBcfArchive(mz_zip_archive& zip,
                                               std::string* error) {
  BcfArchiveIndex index;
  const mz_uint entryCount = mz_zip_reader_get_num_files(&zip);
  index.files.reserve(entryCount);
  for (mz_uint i = 0; i < entryCount; ++i) {
    if (mz_zip_reader_is_file_a_directory(&zip, i)) {
      continue;
    }
    const mz_uint size = mz_zip_reader_get_filename(&zip, i, nullptr, 0);
    std::string name(size, '\0');
    if (size == 0 ||
        mz_zip_reader_get_filename(&zip, i, name.data(), size) != size) {
      archiveError(error, "Cannot read a ZIP entry name.");
      return std::nullopt;
    }
    name.pop_back();
    const auto path = archiveRelativePath(name);
    if (!path) {
      archiveError(error, "Invalid ZIP entry path '" + name + "'.");
      return std::nullopt;
    }
    const std::string key = archiveEntryKey(*path);
    if (!index.files.try_emplace(key, i).second) {
      archiveError(error, "Duplicate ZIP entry '" + *path + "'.");
      return std::nullopt;
    }
    if (key == "markup.bcf" || key.ends_with("/markup.bcf")) {
      index.markups.push_back(*path);
    }
  }
  return index;
}

std::string_view archiveParentFolder(std::string_view name) {
  const size_t slash = name.rfind('/');
  return slash == std::string_view::npos ? std::string_view{}
                                         : name.substr(0, slash);
}

std::shared_ptr<const BcfArchiveSource> readArchiveSource(
    mz_zip_archive& zip, const BcfArchiveIndex& index) {
  const auto versionFile = index.files.find("bcf.version");
  if (versionFile == index.files.end()) {
    return {};
  }
  auto versionXml = extractArchiveText(zip, versionFile->second);
  const auto versionTag = versionXml ? openTag(*versionXml, "Version") : std::nullopt;
  const auto version = versionTag ? attribute(*versionTag, "VersionId") : std::nullopt;
  if (version != "2.1" && version != "3.0") {
    return {};
  }

  auto source = std::make_shared<BcfArchiveSource>();
  source->rootFiles.emplace_back("bcf.version", std::move(*versionXml));
  for (const std::string_view name : {"project.bcfp", "extensions.xml", "extensions.xsd"}) {
    const auto file = index.files.find(std::string(name));
    if (file != index.files.end()) {
      if (auto data = extractArchiveText(zip, file->second)) {
        source->rootFiles.emplace_back(name, std::move(*data));
      } else {
        return {};
      }
    }
  }
  return source;
}

bool archiveTopicIsUnchanged(const BcfTopicFolder& topic) {
  const auto& source = topic.archiveSource;
  if (!source || !source->archive ||
      source->viewpoints.size() != topic.viewpoints.size()) {
    return false;
  }
  const BcfMarkup markup = normalizedTopicMarkup(topic, true);
  if (ExportMarkup(markup) != source->canonicalMarkupXml) {
    return false;
  }
  for (size_t i = 0; i < topic.viewpoints.size(); ++i) {
    const auto& viewpoint = topic.viewpoints[i];
    const auto& original = source->viewpoints[i];
    if (viewpoint.snapshot) {
      if (ExportVisualizationInfo(*viewpoint.snapshot, markup.viewpoints[i]) !=
          original.canonicalXml) {
        return false;
      }
    } else if (!original.xml.empty()) {
      return false;
    }
  }
  return true;
}

std::optional<std::string> readArchiveReference(
    mz_zip_archive& zip, const BcfArchiveIndex& index,
    std::string_view markupName, const std::string& path,
    std::string_view kind, std::string* error) {
  const auto relativePath = archiveRelativePath(path);
  const std::string prefix = std::string(markupName) + ": ";
  if (!relativePath) {
    archiveError(error, prefix + "invalid " + std::string(kind) +
                            " path '" + path + "'.");
    return std::nullopt;
  }
  const std::string name =
      archiveJoin(archiveParentFolder(markupName), *relativePath);
  const auto file = index.files.find(archiveEntryKey(name));
  if (file == index.files.end()) {
    archiveError(error, prefix + "missing " + std::string(kind) +
                            " file '" + path + "'.");
    return std::nullopt;
  }
  auto data = extractArchiveText(zip, file->second);
  if (!data || data->empty()) {
    archiveError(error, prefix + "cannot read " + std::string(kind) +
                            " file '" + path + "'.");
    return std::nullopt;
  }
  return data;
}

std::optional<BcfTopicFolder> readArchiveTopic(
    mz_zip_archive& zip, const BcfArchiveIndex& index,
    const std::string& markupName,
    const std::shared_ptr<const BcfArchiveSource>& archive, bool project,
    std::string* error) {
  auto markupText =
      extractArchiveText(zip, index.files.at(archiveEntryKey(markupName)));
  auto markup = markupText ? ImportMarkup(*markupText) : std::nullopt;
  if (!markup) {
    archiveError(error, markupName + ": cannot read BCF topic markup.");
    return std::nullopt;
  }

  BcfTopicFolder topic{};
  std::shared_ptr<BcfArchiveTopicSource> source;
  if (project) {
    source = std::make_shared<BcfArchiveTopicSource>();
    source->archive = archive;
    source->folder = archiveParentFolder(markupName);
    if (archive) {
      source->markupXml = std::move(*markupText);
    }
    source->viewpoints.resize(markup->viewpoints.size());
  }
  topic.markup = std::move(*markup);
  topic.viewpoints.reserve(topic.markup.viewpoints.size());
  for (BcfViewpointMarkup& viewpoint : topic.markup.viewpoints) {
    BcfTopicViewpoint entry{.markup = viewpoint};
    if (!viewpoint.viewpointFile.empty()) {
      auto text = readArchiveReference(
          zip, index, markupName, viewpoint.viewpointFile, "viewpoint", error);
      if (text) {
        entry.snapshot = ImportVisualizationInfo(*text);
        if (project && !entry.snapshot) {
          archiveError(error, markupName + ": cannot parse viewpoint file '" +
                                  viewpoint.viewpointFile + "'.");
          return std::nullopt;
        }
        if (const auto data =
                ImportVisualizationInfoMarkup(*text, topic.markup.topic.guid)) {
          entry.markup = mergedViewpointMarkup(viewpoint, *data,
                                               topic.viewpoints.size());
          entry.markup.snapshotFile = viewpoint.snapshotFile;
        }
        if (source) {
          source->viewpoints[topic.viewpoints.size()].xml = std::move(*text);
        }
      } else if (project) {
        return std::nullopt;
      }
    }
    if (!viewpoint.snapshotFile.empty()) {
      entry.snapshotImage = readArchiveReference(
          zip, index, markupName, viewpoint.snapshotFile, "snapshot", error);
      if (project && !entry.snapshotImage) {
        return std::nullopt;
      }
    }
    viewpoint = entry.markup;
    topic.viewpoints.push_back(std::move(entry));
  }
  if (source) {
    const BcfMarkup canonical = normalizedTopicMarkup(topic, true);
    if (archive) {
      source->canonicalMarkupXml = ExportMarkup(canonical);
    }
    for (size_t i = 0; i < topic.viewpoints.size(); ++i) {
      if (topic.viewpoints[i].snapshot) {
        source->viewpoints[i].canonicalXml = ExportVisualizationInfo(
            *topic.viewpoints[i].snapshot, canonical.viewpoints[i]);
      }
    }
    topic.archiveSource = std::move(source);
  }
  return topic;
}

}  // namespace

std::string StablePinGuid(std::string_view ifcGuid, std::string_view sourceId,
                          std::string_view topicGuid) {
  if (ifcGuid.empty() && sourceId.empty() && topicGuid.empty()) {
    return {};
  }

  constexpr uint64_t kFnvOffset = 14695981039346656037ull;
  uint64_t hash = appendFnv1a(kFnvOffset, "topic:");
  hash = appendFnv1a(hash, topicGuid);
  hash = appendFnv1a(hash, "\nifc:");
  hash = appendFnv1a(hash, ifcGuid);
  hash = appendFnv1a(hash, "\nsource:");
  hash = appendFnv1a(hash, sourceId);
  return "container-pin-" + hex64(hash);
}

std::string ExportVisualizationInfo(const ViewpointSnapshotState& snapshot) {
  return ExportVisualizationInfo(snapshot, BcfViewpointMarkup{});
}

std::string ExportVisualizationInfo(const ViewpointSnapshotState& snapshot,
                                    const BcfViewpointMarkup& markup) {
  std::ostringstream stream;
  const glm::vec3 direction = cameraDirection(snapshot.camera);
  const glm::vec3 up = cameraUp(direction);
  const auto projection = snapshot.projection.value_or(ViewpointProjectionState{});
  const std::string_view cameraTag =
      projection.orthographic ? "OrthogonalCamera" : "PerspectiveCamera";

  stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
  stream << "<VisualizationInfo>\n";
  stream << "  <" << cameraTag << ">\n";
  writeVector(stream, "CameraViewPoint", snapshot.camera.position, 4);
  writeVector(stream, "CameraDirection", direction, 4);
  writeVector(stream, "CameraUpVector", up, 4);
  if (projection.orthographic) {
    stream << "    <ViewToWorldScale>" << projection.orthographicViewHeight
           << "</ViewToWorldScale>\n";
  } else {
    stream << "    <FieldOfView>" << projection.verticalFieldOfViewDegrees
           << "</FieldOfView>\n";
  }
  if (snapshot.projection) {
    stream << "    <AspectRatio>" << projection.aspectRatio << "</AspectRatio>\n";
  }
  stream << "  </" << cameraTag << ">\n";
  stream << "  <Components>\n";
  stream << "    <Selection>\n";
  const auto writeComponent = [&](std::string_view guid, std::string_view sourceId) {
    if (guid.empty() && sourceId.empty()) return;
    stream << "      <Component";
    writeAttribute(stream, "IfcGuid", guid);
    writeAttribute(stream, "AuthoringToolId", sourceId);
    stream << "/>\n";
  };
  writeComponent(snapshot.selectedBimGuid, snapshot.selectedBimSourceId);
  for (const auto& component : snapshot.additionalBimSelections)
    writeComponent(component.guid, component.sourceId);
  stream << "    </Selection>\n";
  stream << "    <Visibility DefaultVisibility=\"true\"/>\n";
  stream << "  </Components>\n";
  if (hasContainerMarkup(markup)) {
    writeContainerMarkup(stream, markup, 2);
  }
  stream << "  <ContainerSnapshot>\n";
  stream << "    <Label Value=\"" << escapeXml(snapshot.label) << "\"/>\n";
  stream << "    <Camera";
  writeAttribute(stream, "PositionX", snapshot.camera.position.x);
  writeAttribute(stream, "PositionY", snapshot.camera.position.y);
  writeAttribute(stream, "PositionZ", snapshot.camera.position.z);
  writeAttribute(stream, "RotationX", snapshot.camera.rotationDegrees.x);
  writeAttribute(stream, "RotationY", snapshot.camera.rotationDegrees.y);
  writeAttribute(stream, "RotationZ", snapshot.camera.rotationDegrees.z);
  writeAttribute(stream, "ScaleX", snapshot.camera.scale.x);
  writeAttribute(stream, "ScaleY", snapshot.camera.scale.y);
  writeAttribute(stream, "ScaleZ", snapshot.camera.scale.z);
  stream << "/>\n";
  if (snapshot.projection) {
    stream << "    <Projection";
    writeAttribute(stream, "Orthographic", projection.orthographic);
    writeAttribute(stream, "VerticalFieldOfView", projection.verticalFieldOfViewDegrees);
    writeAttribute(stream, "OrthographicViewHeight", projection.orthographicViewHeight);
    writeAttribute(stream, "AspectRatio", projection.aspectRatio);
    stream << "/>\n";
  }
  stream << "    <SelectionState";
  writeAttribute(stream, "MeshNode", snapshot.selectedMeshNode);
  writeAttribute(stream, "BimObjectIndex", snapshot.selectedBimObjectIndex);
  writeAttribute(stream, "BimGuid", snapshot.selectedBimGuid);
  writeAttribute(stream, "BimType", snapshot.selectedBimType);
  writeAttribute(stream, "BimSourceId", snapshot.selectedBimSourceId);
  writeAttribute(stream, "BimModelPath", snapshot.bimModelPath);
  stream << "/>\n";
  writeFilter(stream, snapshot.bimFilter);
  writePhaseTimeline(stream, snapshot.phaseTimeline);
  stream << "  </ContainerSnapshot>\n";
  stream << "</VisualizationInfo>\n";
  return stream.str();
}

std::optional<ViewpointSnapshotState> ImportVisualizationInfo(
    std::string_view xml) {
  if (!tagBody(xml, "VisualizationInfo")) {
    return std::nullopt;
  }

  ViewpointSnapshotState snapshot{};
  if (const auto tag = openTag(xml, "Label")) {
    snapshot.label = stringAttribute(*tag, "Value");
  }
  if (const auto tag = openTag(xml, "Camera")) {
    snapshot.camera.position.x = floatAttribute(*tag, "PositionX", 0.0f);
    snapshot.camera.position.y = floatAttribute(*tag, "PositionY", 0.0f);
    snapshot.camera.position.z = floatAttribute(*tag, "PositionZ", 0.0f);
    snapshot.camera.rotationDegrees.x =
        floatAttribute(*tag, "RotationX", 0.0f);
    snapshot.camera.rotationDegrees.y =
        floatAttribute(*tag, "RotationY", 0.0f);
    snapshot.camera.rotationDegrees.z =
        floatAttribute(*tag, "RotationZ", 0.0f);
    snapshot.camera.scale.x = floatAttribute(*tag, "ScaleX", 1.0f);
    snapshot.camera.scale.y = floatAttribute(*tag, "ScaleY", 1.0f);
    snapshot.camera.scale.z = floatAttribute(*tag, "ScaleZ", 1.0f);
    if (const auto projectionTag = openTag(xml, "Projection")) {
      ViewpointProjectionState projection{};
      projection.orthographic = boolAttribute(*projectionTag, "Orthographic", false);
      projection.verticalFieldOfViewDegrees = floatAttribute(
          *projectionTag, "VerticalFieldOfView", projection.verticalFieldOfViewDegrees);
      projection.orthographicViewHeight = floatAttribute(
          *projectionTag, "OrthographicViewHeight", projection.orthographicViewHeight);
      projection.aspectRatio =
          floatAttribute(*projectionTag, "AspectRatio", projection.aspectRatio);
      if (projection.verticalFieldOfViewDegrees <= 0.0f ||
          projection.verticalFieldOfViewDegrees >= 180.0f ||
          projection.orthographicViewHeight <= 0.0f ||
          projection.aspectRatio <= 0.0f) {
        return std::nullopt;
      }
      snapshot.projection = projection;
    }
  } else if (!readStandardCamera(xml, snapshot)) {
    return std::nullopt;
  }
  if (const auto tag = openTag(xml, "SelectionState")) {
    snapshot.selectedMeshNode = uintAttribute(*tag, "MeshNode", kInvalidIndex);
    snapshot.selectedBimObjectIndex =
        uintAttribute(*tag, "BimObjectIndex", kInvalidIndex);
    snapshot.selectedBimGuid = stringAttribute(*tag, "BimGuid");
    snapshot.selectedBimType = stringAttribute(*tag, "BimType");
    snapshot.selectedBimSourceId = stringAttribute(*tag, "BimSourceId");
    snapshot.bimModelPath = stringAttribute(*tag, "BimModelPath");
  }
  readStandardComponentSelection(xml, snapshot);
  if (const auto tag = openTag(xml, "BimFilter")) {
    readFilter(*tag, snapshot.bimFilter);
  }
  if (const auto tag = openTag(xml, "PhaseTimeline")) {
    readPhaseTimeline(*tag, snapshot.phaseTimeline);
  }
  return snapshot;
}

std::optional<BcfViewpointMarkup> ImportVisualizationInfoMarkup(
    std::string_view xml) {
  return ImportVisualizationInfoMarkup(xml, std::string_view{});
}

std::optional<BcfViewpointMarkup> ImportVisualizationInfoMarkup(
    std::string_view xml, std::string_view topicGuid) {
  if (xml.find("<VisualizationInfo") == std::string_view::npos) {
    return std::nullopt;
  }

  const auto markupTag = openTag(xml, "ContainerMarkup");
  if (!markupTag) {
    return std::nullopt;
  }

  const auto markupBody = tagBody(xml, "ContainerMarkup");
  BcfViewpointMarkup markup = readViewpointMarkup(
      *markupTag, markupBody ? *markupBody : std::string_view{});
  for (BcfPin& pin : markup.pins) {
    if (pin.guid.empty()) {
      pin.guid = StablePinGuid(pin.ifcGuid, pin.sourceId, topicGuid);
    }
  }
  return markup;
}

bool SaveVisualizationInfo(const ViewpointSnapshotState& snapshot,
                           const std::filesystem::path& path) {
  return SaveVisualizationInfo(snapshot, BcfViewpointMarkup{}, path);
}

bool SaveVisualizationInfo(const ViewpointSnapshotState& snapshot,
                           const BcfViewpointMarkup& markup,
                           const std::filesystem::path& path) {
  std::ofstream file(path, std::ios::binary);
  if (!file) {
    return false;
  }
  file << ExportVisualizationInfo(snapshot, markup);
  file.close();
  return static_cast<bool>(file);
}

std::optional<ViewpointSnapshotState> LoadVisualizationInfo(
    const std::filesystem::path& path) {
  const auto xml = readTextFile(path);
  return xml ? ImportVisualizationInfo(*xml) : std::nullopt;
}

std::optional<BcfVisualizationInfo> LoadVisualizationInfoWithMarkup(
    const std::filesystem::path& path) {
  const auto xml = readTextFile(path);
  if (!xml) {
    return std::nullopt;
  }
  auto snapshot = ImportVisualizationInfo(*xml);
  if (!snapshot) {
    return std::nullopt;
  }
  return BcfVisualizationInfo{
      .snapshot = std::move(*snapshot),
      .markup =
          ImportVisualizationInfoMarkup(*xml).value_or(BcfViewpointMarkup{}),
  };
}

std::string ExportMarkup(const BcfMarkup& markup) {
  std::ostringstream stream;
  stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
  stream << "<Markup>\n";
  stream << "  <Topic";
  writeOptionalAttribute(stream, "Guid", markup.topic.guid);
  writeOptionalAttribute(stream, "TopicStatus", markup.topic.status);
  stream << ">\n";
  writeTextElement(stream, "Title", markup.topic.title, 4);
  if (!markup.topic.priority.empty()) {
    writeTextElement(stream, "Priority", markup.topic.priority, 4);
  }
  writeTextElements(stream, "Labels", "Label", markup.topic.labels, 4);
  writeTextElements(stream, "ContainerTags", "Tag", markup.topic.tags, 4);
  stream << "  </Topic>\n";

  for (const BcfComment& comment : markup.comments) {
    stream << "  <Comment";
    writeOptionalAttribute(stream, "Guid", comment.guid);
    stream << ">\n";
    if (!comment.date.empty()) {
      writeTextElement(stream, "Date", comment.date, 4);
    }
    if (!comment.author.empty()) {
      writeTextElement(stream, "Author", comment.author, 4);
    }
    writeTextElement(stream, "Text", comment.text, 4);
    if (!comment.viewpointGuid.empty()) {
      stream << "    <Viewpoint";
      writeAttribute(stream, "Guid", comment.viewpointGuid);
      stream << "/>\n";
    }
    stream << "  </Comment>\n";
  }

  if (!markup.viewpoints.empty()) {
    stream << "  <Viewpoints>\n";
    for (const BcfViewpointMarkup& viewpoint : markup.viewpoints) {
      stream << "    <ViewPoint";
      writeOptionalAttribute(stream, "Guid", viewpoint.guid);
      writeOptionalAttribute(stream, "Viewpoint", viewpoint.viewpointFile);
      writeOptionalAttribute(stream, "Snapshot", viewpoint.snapshotFile);
      if (viewpoint.pins.empty() && viewpoint.lines.empty()) {
        stream << "/>\n";
      } else {
        stream << ">\n";
        writeContainerMarkup(stream, viewpoint, 6, markup.topic.guid);
        stream << "    </ViewPoint>\n";
      }
    }
    stream << "  </Viewpoints>\n";
  }

  stream << "</Markup>\n";
  return stream.str();
}

std::optional<BcfMarkup> ImportMarkup(std::string_view xml) {
  if (xml.find("<Markup") == std::string_view::npos) {
    return std::nullopt;
  }

  const auto markupBody = tagBody(xml, "Markup");
  if (!markupBody) {
    return std::nullopt;
  }

  BcfMarkup markup{};
  const std::vector<XmlElementView> topicElements =
      elements(*markupBody, "Topic");
  if (topicElements.size() != 1) {
    return std::nullopt;
  }
  const XmlElementView topicElement = topicElements.front();
  markup.topic.guid = stringAttribute(topicElement.tag, "Guid");
  markup.topic.status =
      firstStringAttribute(topicElement.tag, {"TopicStatus", "Status"});
  markup.topic.title = stringElement(topicElement.body, "Title");
  if (markup.topic.title.empty()) {
    markup.topic.title = stringAttribute(topicElement.tag, "Title");
  }
  markup.topic.priority = stringElement(topicElement.body, "Priority");
  if (markup.topic.priority.empty()) {
    markup.topic.priority = stringAttribute(topicElement.tag, "Priority");
  }
  for (const XmlElementView labels : elements(topicElement.body, "Labels")) {
    if (const auto values = stringElements(labels.body, "Label");
        !values.empty()) {
      markup.topic.labels.insert(markup.topic.labels.end(), values.begin(),
                                 values.end());
    } else if (const auto label = trim(labels.body); !label.empty()) {
      markup.topic.labels.push_back(unescapeXml(label));
    }
  }
  markup.topic.tags =
      groupedStringElements(topicElement.body, "ContainerTags", "Tag");

  for (const XmlElementView commentElement : elements(*markupBody, "Comment")) {
    BcfComment comment{};
    comment.guid = stringAttribute(commentElement.tag, "Guid");
    comment.date = stringElement(commentElement.body, "Date");
    comment.author = stringElement(commentElement.body, "Author");
    comment.text = stringElement(commentElement.body, "Text");
    if (comment.text.empty()) {
      comment.text = stringElement(commentElement.body, "Comment");
    }
    comment.viewpointGuid = firstStringAttribute(
        commentElement.tag, {"ViewpointGuid", "Viewpoint"});
    if (comment.viewpointGuid.empty()) {
      if (const auto viewpointTag = openTag(commentElement.body, "Viewpoint")) {
        comment.viewpointGuid = stringAttribute(*viewpointTag, "Guid");
      }
    }
    markup.comments.push_back(std::move(comment));
  }

  for (const XmlElementView group : elements(*markupBody, "Viewpoints")) {
    const auto viewpoints = elements(group.body, "ViewPoint");
    for (const XmlElementView viewpointElement : viewpoints) {
      markup.viewpoints.push_back(
          readViewpointMarkup(viewpointElement.tag, viewpointElement.body));
    }
    // BCF 2.1 uses a separate Viewpoints element for each viewpoint.
    if (viewpoints.empty() && attribute(group.tag, "Guid")) {
      markup.viewpoints.push_back(readViewpointMarkup(group.tag, group.body));
    }
  }

  ensurePinGuids(markup);
  return markup;
}

bool SaveMarkup(const BcfMarkup& markup, const std::filesystem::path& path) {
  std::ofstream file(path, std::ios::binary);
  if (!file) {
    return false;
  }
  file << ExportMarkup(markup);
  return static_cast<bool>(file);
}

std::optional<BcfMarkup> LoadMarkup(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return std::nullopt;
  }
  std::string text((std::istreambuf_iterator<char>(file)),
                   std::istreambuf_iterator<char>());
  return ImportMarkup(text);
}

bool SaveTopicFolder(const BcfTopicFolder& topic,
                     const std::filesystem::path& folder) {
  std::error_code ec;
  std::filesystem::create_directories(folder, ec);
  if (ec) {
    return false;
  }

  BcfMarkup markup = topic.markup;
  const size_t viewpointCount =
      std::max(markup.viewpoints.size(), topic.viewpoints.size());
  markup.viewpoints.resize(viewpointCount);
  for (size_t i = 0; i < viewpointCount; ++i) {
    const BcfViewpointMarkup fallback =
        i < topic.viewpoints.size() ? topic.viewpoints[i].markup
                                    : BcfViewpointMarkup{};
    markup.viewpoints[i] =
        mergedViewpointMarkup(markup.viewpoints[i], fallback, i);
    if (!safeRelativePath(markup.viewpoints[i].viewpointFile)) {
      return false;
    }
  }
  ensurePinGuids(markup);

  if (!writeTextFile(folder / "markup.bcf", ExportMarkup(markup))) {
    return false;
  }

  for (size_t i = 0; i < topic.viewpoints.size(); ++i) {
    if (!topic.viewpoints[i].snapshot) {
      continue;
    }
    const BcfViewpointMarkup& viewpoint = markup.viewpoints[i];
    const std::filesystem::path viewpointPath = folder / viewpoint.viewpointFile;
    if (!writeTextFile(viewpointPath,
                       ExportVisualizationInfo(*topic.viewpoints[i].snapshot,
                                               viewpoint))) {
      return false;
    }
  }

  return true;
}

std::optional<BcfTopicFolder> LoadTopicFolder(
    const std::filesystem::path& folder) {
  auto markup = LoadMarkup(folder / "markup.bcf");
  if (!markup) {
    return std::nullopt;
  }

  BcfTopicFolder topic{};
  topic.markup = std::move(*markup);
  topic.viewpoints.reserve(topic.markup.viewpoints.size());

  for (BcfViewpointMarkup& viewpoint : topic.markup.viewpoints) {
    BcfTopicViewpoint entry{};
    entry.markup = viewpoint;
    if (!entry.markup.viewpointFile.empty() &&
        safeRelativePath(entry.markup.viewpointFile)) {
      const std::filesystem::path viewpointPath =
          folder / entry.markup.viewpointFile;
      if (const auto text = readTextFile(viewpointPath)) {
        entry.snapshot = ImportVisualizationInfo(*text);
        if (auto viewpointMarkup =
                ImportVisualizationInfoMarkup(*text, topic.markup.topic.guid)) {
          entry.markup = mergedViewpointMarkup(entry.markup, *viewpointMarkup,
                                               topic.viewpoints.size());
        }
      }
    }
    for (BcfPin& pin : entry.markup.pins) {
      if (pin.guid.empty()) {
        pin.guid =
            StablePinGuid(pin.ifcGuid, pin.sourceId, topic.markup.topic.guid);
      }
    }
    viewpoint = entry.markup;
    topic.viewpoints.push_back(std::move(entry));
  }

  return topic;
}

namespace {

bool saveBcfArchive(std::span<const BcfTopicFolder* const> topics,
                    const std::filesystem::path& path, bool project,
                    std::string* error) {
  if (error) {
    error->clear();
  }
  if (topics.empty()) {
    archiveError(error, "No BCF topics to export.");
    return false;
  }

  mz_zip_archive zip{};
  if (!mz_zip_writer_init_heap(&zip, 0, 0)) {
    archiveError(error, "Cannot create the BCF ZIP archive.");
    return false;
  }
  std::unique_ptr<mz_zip_archive, decltype(&mz_zip_writer_end)> writer(
      &zip, mz_zip_writer_end);
  std::shared_ptr<const BcfArchiveSource> source;
  if (project && topics.front() && topics.front()->archiveSource) {
    source = topics.front()->archiveSource->archive;
  }
  if (source && !std::ranges::all_of(topics, [&source](const auto* topic) {
        return topic && topic->archiveSource &&
               topic->archiveSource->archive == source &&
               archiveTopicIsUnchanged(*topic);
      })) {
    source.reset();
  }
  if (source) {
    for (const auto& [name, data] : source->rootFiles) {
      if (!addArchiveEntry(zip, name, data, error)) {
        return false;
      }
    }
  }

  std::unordered_set<std::string> guids;
  std::unordered_set<std::string> folders;
  for (const BcfTopicFolder* topic : topics) {
    if (!topic) {
      archiveError(error, "Missing BCF topic to export.");
      return false;
    }
    const std::string& guid = topic->markup.topic.guid;
    if (topics.size() > 1 && guid.empty()) {
      archiveError(error, "Topic '" + topic->markup.topic.title +
                              "' has no BCF topic GUID.");
      return false;
    }
    if (!guids.insert(archiveEntryKey(guid)).second) {
      archiveError(error, "Duplicate BCF topic GUID '" + guid + "'.");
      return false;
    }
    const std::string folder =
        source ? topic->archiveSource->folder : archiveTopicFolderName(guid);
    if (!folders.insert(archiveEntryKey(folder)).second) {
      archiveError(error, "Duplicate BCF topic folder '" + folder +
                              "' for topic '" + guid + "'.");
      return false;
    }
    if (!writeArchiveTopic(zip, *topic, folder, project,
                           static_cast<bool>(source), error)) {
      return false;
    }
  }

  void* buffer = nullptr;
  size_t size = 0;
  if (!mz_zip_writer_finalize_heap_archive(&zip, &buffer, &size)) {
    archiveError(error, "Cannot finalize the BCF ZIP archive.");
    return false;
  }
  const std::unique_ptr<void, decltype(&mz_free)> contents(buffer, mz_free);
  if (!mz_zip_writer_end(writer.release())) {
    archiveError(error, "Cannot close the BCF ZIP writer.");
    return false;
  }
  try {
    if (path.has_parent_path()) {
      std::filesystem::create_directories(path.parent_path());
    }
    container::util::writeFileAtomically(
        path, std::string_view(static_cast<const char*>(contents.get()), size));
  } catch (const std::runtime_error& failure) {
    archiveError(error, std::string("Cannot publish BCF archive. ") +
                            failure.what());
    return false;
  }
  return true;
}

std::optional<std::vector<BcfTopicFolder>> loadBcfArchive(
    const std::filesystem::path& path, bool project, std::string* error) {
  if (error) {
    error->clear();
  }

  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) {
    archiveError(error, "Cannot open the BCF archive file.");
    return std::nullopt;
  }
  const std::streamoff size = input.tellg();
  if (size < 0) {
    archiveError(error, "Cannot determine the BCF archive size.");
    return std::nullopt;
  }
  mz_zip_archive zip{};
  // Keep the stream in this module when miniz uses a different Windows CRT.
  zip.m_pIO_opaque = &input;
  zip.m_pRead = [](void* file, mz_uint64 offset, void* buffer,
                  size_t count) -> size_t {
    if (offset > std::numeric_limits<std::streamoff>::max() ||
        count > std::numeric_limits<std::streamsize>::max()) {
      return 0;
    }
    auto& stream = *static_cast<std::ifstream*>(file);
    stream.clear();
    stream.seekg(static_cast<std::streamoff>(offset));
    stream.read(static_cast<char*>(buffer), static_cast<std::streamsize>(count));
    return static_cast<size_t>(stream.gcount());
  };
  if (!mz_zip_reader_init(&zip, static_cast<mz_uint64>(size), 0)) {
    archiveError(error, "Cannot read the BCF ZIP archive.");
    return std::nullopt;
  }
  const std::unique_ptr<mz_zip_archive, decltype(&mz_zip_reader_end)> reader(
      &zip, mz_zip_reader_end);

  const auto index = indexBcfArchive(zip, error);
  if (!index) {
    return std::nullopt;
  }
  if (index->markups.empty()) {
    archiveError(error, "The BCF archive has no markup.bcf topic files.");
    return std::nullopt;
  }
  if (!project && index->markups.size() != 1) {
    return std::nullopt;
  }

  std::unordered_set<std::string> markupNames;
  for (const std::string& markupName : index->markups) {
    markupNames.insert(archiveEntryKey(markupName));
  }
  for (const std::string& markupName : index->markups) {
    for (std::string_view folder = archiveParentFolder(markupName);
         !folder.empty();) {
      folder = archiveParentFolder(folder);
      if (markupNames.contains(archiveEntryKey(archiveJoin(folder, "markup.bcf")))) {
        archiveError(error, markupName + ": nested BCF topic folders overlap.");
        return std::nullopt;
      }
    }
  }

  std::vector<BcfTopicFolder> topics;
  topics.reserve(index->markups.size());
  const auto source = project ? readArchiveSource(zip, *index) : nullptr;
  std::unordered_set<std::string> guids;
  for (const std::string& markupName : index->markups) {
    auto topic = readArchiveTopic(zip, *index, markupName, source, project, error);
    if (!topic) {
      return std::nullopt;
    }
    const std::string& guid = topic->markup.topic.guid;
    if (index->markups.size() > 1 && guid.empty()) {
      archiveError(error, markupName + ": missing BCF topic GUID.");
      return std::nullopt;
    }
    if (!guids.insert(archiveEntryKey(guid)).second) {
      archiveError(error, markupName + ": duplicate BCF topic GUID '" + guid +
                              "'.");
      return std::nullopt;
    }
    topics.push_back(std::move(*topic));
  }
  return topics;
}

}  // namespace

bool SaveBcfArchive(const BcfTopicFolder& topic,
                    const std::filesystem::path& path) {
  const BcfTopicFolder* topics[] = {&topic};
  return saveBcfArchive(topics, path, false, nullptr);
}

std::optional<BcfTopicFolder> LoadBcfArchive(
    const std::filesystem::path& path) {
  if (auto topics = loadBcfArchive(path, false, nullptr)) {
    return std::move(topics->front());
  }
  return std::nullopt;
}

std::optional<std::vector<BcfTopicFolder>> LoadBcfProjectArchive(
    const std::filesystem::path& path, std::string* error) {
  return loadBcfArchive(path, true, error);
}

bool SaveBcfProjectArchive(std::span<const BcfTopicFolder> topics,
                           const std::filesystem::path& path,
                           std::string* error) {
  std::vector<const BcfTopicFolder*> pointers;
  pointers.reserve(topics.size());
  for (const BcfTopicFolder& topic : topics) {
    pointers.push_back(&topic);
  }
  return SaveBcfProjectArchive(pointers, path, error);
}

bool SaveBcfProjectArchive(std::span<const BcfTopicFolder* const> topics,
                           const std::filesystem::path& path,
                           std::string* error) {
  return saveBcfArchive(topics, path, true, error);
}

}  // namespace container::ui::bcf

namespace container::renderer {
namespace {

[[nodiscard]] bool finiteIssuePinPosition(glm::vec3 position) {
  return std::isfinite(position.x) && std::isfinite(position.y) &&
         std::isfinite(position.z);
}

void appendBcfIssuePins(const container::ui::bcf::BcfViewpointMarkup& markup,
                       std::vector<BimCoordinationOverlayIssuePin>& issuePins) {
  issuePins.reserve(issuePins.size() + markup.pins.size());
  for (const container::ui::bcf::BcfPin& pin : markup.pins) {
    if (!pin.hasLocation || !finiteIssuePinPosition(pin.location)) {
      continue;
    }
    issuePins.push_back({.position = pin.location,
                         .label = pin.label,
                         .ifcGuid = pin.ifcGuid,
                         .sourceId = pin.sourceId,
                         .primaryObjectIndex =
                             kInvalidBimCoordinationOverlayObjectIndex,
                         .secondaryObjectIndex =
                             kInvalidBimCoordinationOverlayObjectIndex});
  }
}

} // namespace

std::vector<BimCoordinationOverlayIssuePin>
exportBcfPinsAsIssueOverlayMarkers(
    const container::ui::bcf::BcfMarkup &markup) {
  std::vector<BimCoordinationOverlayIssuePin> issuePins;
  for (const container::ui::bcf::BcfViewpointMarkup &viewpoint :
       markup.viewpoints) {
    appendBcfIssuePins(viewpoint, issuePins);
  }
  return issuePins;
}

std::vector<BimCoordinationOverlayIssuePin> exportBcfPinsAsIssueOverlayMarkers(
    const container::ui::bcf::BcfViewpointMarkup& markup) {
  std::vector<BimCoordinationOverlayIssuePin> issuePins;
  appendBcfIssuePins(markup, issuePins);
  return issuePins;
}

} // namespace container::renderer
