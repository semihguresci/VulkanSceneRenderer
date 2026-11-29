#include "Container/utility/BcfArchiveMerge.h"
#include "Container/utility/ContentFingerprint.h"

#include <tinyxml2.h>

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string_view>
#include <utility>
#include <variant>

namespace container::ui::bcf {
namespace {

using tinyxml2::XMLDocument;
using tinyxml2::XMLElement;
using tinyxml2::XMLPrinter;
using Bytes = std::variant<std::string_view, std::string>;
constexpr std::string_view topicSidecar = "markup.bcf.container.xml";
constexpr std::string_view viewpointSidecarSuffix = ".container.xml";

std::string_view view(const Bytes& bytes) {
  return std::visit([](const auto& value) { return std::string_view(value); }, bytes);
}

std::string lower(std::string_view value) {
  std::string result(value);
  for (char& c : result) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return result;
}

std::string_view trim(std::string_view value) {
  constexpr std::string_view spaces = " \t\r\n";
  const auto first = value.find_first_not_of(spaces);
  return first == std::string_view::npos ? std::string_view{} :
      value.substr(first, value.find_last_not_of(spaces) - first + 1);
}

std::optional<std::string> relativePath(std::string_view value) {
  if (value.empty()) return std::nullopt;
  std::string result(value);
  std::replace(result.begin(), result.end(), '\\', '/');
  if (std::ranges::any_of(result, [](unsigned char c) { return c == ':' || c < 0x20 || c == 0x7f; }))
    return std::nullopt;
  for (const auto part : std::string_view(result) | std::views::split('/')) {
    const std::string_view segment(part.begin(), part.end());
    if (segment.empty() || segment == "." || segment == "..") return std::nullopt;
  }
  return result;
}

std::string_view folderOf(std::string_view path) {
  const auto slash = path.rfind('/');
  return slash == std::string_view::npos ? std::string_view{} : path.substr(0, slash);
}

std::string_view text(const XMLElement& element) {
  return element.GetText() ? element.GetText() : "";
}

bool isGuid(std::string_view value) {
  if (value.size() != 36) return false;
  for (size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return false;
    } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
      return false;
    }
  }
  return true;
}

std::string digest(std::string_view bytes) {
  return container::util::FingerprintContent(
      {reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()}).digest;
}

std::unique_ptr<XMLDocument> readXml(std::string_view bytes, const char* root) {
  if (bytes.empty() || bytes.find('\0') != std::string_view::npos) return {};
  auto doc = std::make_unique<XMLDocument>();
  if (doc->Parse(bytes.data(), bytes.size()) != tinyxml2::XML_SUCCESS ||
      !doc->RootElement() || std::string_view(doc->RootElement()->Name()) != root ||
      doc->RootElement()->NextSiblingElement()) return {};
  return doc;
}

std::string serialize(const tinyxml2::XMLNode& node, bool compact = false) {
  XMLPrinter printer(nullptr, compact);
  node.Accept(&printer);
  return printer.CStr();
}

std::string_view elementName(const XMLElement& element) { return element.Name(); }

void normalizeGuids(XMLElement& element) {
  if (const char* guid = element.Attribute("Guid"); guid && isGuid(guid))
    element.SetAttribute("Guid", lower(guid).c_str());
  if (elementName(element) == "DocumentGuid" && isGuid(text(element)))
    element.SetText(lower(text(element)).c_str());
  for (auto* child = element.FirstChildElement(); child; child = child->NextSiblingElement())
    normalizeGuids(*child);
}

struct File {
  std::string path;
  Bytes bytes;
};
using Files = std::map<std::string, File>;

bool put(Files& files, std::string path, Bytes bytes) {
  auto key = lower(path);
  return files.try_emplace(std::move(key), File{std::move(path), std::move(bytes)}).second;
}

const File* fileAt(const Files& files, std::string_view key) {
  const auto it = files.find(std::string(key));
  return it == files.end() ? nullptr : &it->second;
}

struct Topic {
  std::unique_ptr<XMLDocument> markup;
  Files payload;
  std::string_view originalMarkup;
  std::string_view originalSidecar;
};

struct Package {
  Files root;
  std::map<std::string, Topic> topics;
  std::string version;
};

class Merge {
public:
  explicit Merge(std::span<const BcfMergeChoice> choices) {
    for (const auto& choice : choices) {
      if (!choices_.emplace(choice.key, choice.side).second)
        result.unresolved.push_back("More than one decision for " + choice.key);
    }
  }

  BcfMergeSide conflict(const std::string& key, std::string left, std::string right) {
    result.conflicts.push_back({key, key, std::move(left), std::move(right)});
    const auto choice = choices_.find(key);
    if (choice != choices_.end()) {
      answered_.insert(key);
      return choice->second;
    }
    pending_ = true;
    // A provisional choice keeps building the preview of independent fields.
    return BcfMergeSide::Left;
  }

  bool ready() {
    for (const auto& [key, choice] : choices_) {
      if (!answered_.contains(key)) result.unresolved.push_back("Unknown merge decision " + key);
    }
    return result.unresolved.empty() && !pending_;
  }

  BcfArchiveMergeResult result;

private:
  std::map<std::string, BcfMergeSide> choices_;
  std::set<std::string> answered_;
  bool pending_{false};
};

bool knownRootFile(std::string_view key) {
  return key == "bcf.version" || key == "project.bcfp" || key == "extensions.xml" ||
         key == "extensions.xsd" || key == "documents.xml" || key.starts_with("documents/");
}

Package indexArchive(std::span<const BcfArchiveFile> input, std::string_view side, Merge& merge) {
  Package package;
  Files files;
  for (const auto& source : input) {
    if (const auto path = relativePath(source.path); path && !files.contains(lower(*path))) {
      put(files, *path, std::string_view(source.bytes));
    } else {
      merge.result.unresolved.push_back(std::string(side) + " archive has an invalid or duplicate path " + source.path);
    }
  }

  const auto* version = fileAt(files, "bcf.version");
  if (version) {
    const auto doc = readXml(view(version->bytes), "Version");
    const auto* value = doc ? doc->RootElement()->Attribute("VersionId") : nullptr;
    if (value && (std::string_view(value) == "3.0" || std::string_view(value) == "2.1")) {
      package.version = value;
    } else {
      merge.result.unresolved.push_back(std::string(side) + " archive needs a supported BCF 2.1 or 3.0 version");
    }
  }

  std::map<std::string, std::string> topicsByFolder;
  for (const auto& [key, file] : files) {
    if (key != "markup.bcf" && !key.ends_with("/markup.bcf")) continue;
    auto markup = readXml(view(file.bytes), "Markup");
    auto* topic = markup ? markup->RootElement()->FirstChildElement("Topic") : nullptr;
    const auto* guid = topic ? topic->Attribute("Guid") : nullptr;
    if (!guid || !isGuid(guid) || topic->NextSiblingElement("Topic")) {
      merge.result.unresolved.push_back(std::string(side) + " " + file.path + " needs a single topic GUID");
      continue;
    }
    auto id = lower(guid);
    if (package.topics.contains(id)) {
      merge.result.unresolved.push_back(std::string(side) + " archive repeats topic " + id);
      continue;
    }
    topicsByFolder.emplace(folderOf(key), id);
    package.topics.emplace(std::move(id), Topic{std::move(markup), {}, view(file.bytes), {}});
  }
  if (topicsByFolder.empty())
    merge.result.unresolved.push_back(std::string(side) + " archive has no BCF topics");

  for (const auto& [folder, id] : topicsByFolder) {
    if (folder.empty()) continue;
    auto ancestor = folderOf(folder);
    for (;;) {
      if (topicsByFolder.contains(std::string(ancestor))) {
        merge.result.unresolved.push_back(std::string(side) + " archive has overlapping topic folders");
        return package;
      }
      if (ancestor.empty()) break;
      ancestor = folderOf(ancestor);
    }
  }
  for (const auto& [key, file] : files) {
    auto ancestor = folderOf(key);
    for (;;) {
      const auto it = topicsByFolder.find(std::string(ancestor));
      if (it != topicsByFolder.end() && (!ancestor.empty() || !knownRootFile(key))) {
        auto& topic = package.topics.at(it->second);
        const auto path = file.path.substr(ancestor.empty() ? 0 : ancestor.size() + 1);
        const auto localKey = lower(path);
        if (localKey == topicSidecar) topic.originalSidecar = view(file.bytes);
        else if (localKey != "markup.bcf") put(topic.payload, path, view(file.bytes));
        break;
      }
      if (ancestor.empty()) {
        put(package.root, file.path, view(file.bytes));
        break;
      }
      ancestor = folderOf(ancestor);
    }
  }
  if (package.version.empty() && !version && !package.topics.empty()) {
    const auto& root = *package.topics.begin()->second.markup->RootElement();
    const auto* viewpoints = root.FirstChildElement("Viewpoints");
    package.version = (root.FirstChildElement("Comment") || (viewpoints && viewpoints->Attribute("Guid"))) ? "2.1" : "3.0";
  }
  return package;
}

template <typename L, typename R, typename F>
void eachKey(const std::map<std::string, L>& left, const std::map<std::string, R>& right, F visit) {
  auto a = left.begin();
  auto b = right.begin();
  while (a != left.end() || b != right.end()) {
    if (b == right.end() || (a != left.end() && a->first < b->first)) {
      visit(a->first, &a->second, nullptr);
      ++a;
    } else if (a == left.end() || b->first < a->first) {
      visit(b->first, nullptr, &b->second);
      ++b;
    } else {
      visit(a->first, &a->second, &b->second);
      ++a;
      ++b;
    }
  }
}

using Aliases = std::map<std::string, std::string>;

std::string suffixedPath(std::string_view path, std::string_view suffix) {
  const auto dot = path.rfind('.');
  const auto baseEnd = dot != std::string_view::npos && dot >= folderOf(path).size() ? dot : path.size();
  return std::string(path.substr(0, baseEnd)) + "-" + std::string(suffix) + std::string(path.substr(baseEnd));
}

struct Bundle {
  const File* file{};
  const File* sidecar{};
};

bool sameBundle(Bundle a, Bundle b) {
  return a.file && b.file && view(a.file->bytes) == view(b.file->bytes) &&
      ((a.sidecar && b.sidecar) ? view(a.sidecar->bytes) == view(b.sidecar->bytes) : a.sidecar == b.sidecar);
}

std::string identity(Bundle bundle) {
  auto result = digest(view(bundle.file->bytes));
  if (bundle.sidecar) result += digest(view(bundle.sidecar->bytes));
  return result;
}

void mergePayload(const Files& left, const Files& right, Files& output,
                  Aliases& leftAliases, Aliases& rightAliases, bool pairSidecars,
                  std::string_view location, Merge& merge) {
  const auto bundle = [&](const Files& files, const std::string& key) -> Bundle {
    return {fileAt(files, key), pairSidecars ? fileAt(files, key + std::string(viewpointSidecarSuffix)) : nullptr};
  };
  const auto record = [&](Bundle value, const std::string& path, Aliases& aliases) {
    aliases.emplace(lower(value.file->path), path);
    put(output, path, value.file->bytes);
    if (value.sidecar) put(output, path + std::string(viewpointSidecarSuffix), value.sidecar->bytes);
  };
  eachKey(left, right, [&](const std::string& key, const File* a, const File* b) {
    if (pairSidecars && key.ends_with(viewpointSidecarSuffix)) {
      const auto baseKey = key.substr(0, key.size() - viewpointSidecarSuffix.size());
      if ((a && fileAt(left, baseKey)) || (b && fileAt(right, baseKey))) return;
    }
    const Bundle l = bundle(left, key);
    const Bundle r = bundle(right, key);
    if (!a || !b) {
      record(a ? l : r, (a ? a : b)->path, a ? leftAliases : rightAliases);
      merge.result.added.push_back(std::string(location) + "/" + (a ? a : b)->path);
      return;
    }
    const auto& original = std::min(a->path, b->path);
    if (sameBundle(l, r)) {
      record(l, original, leftAliases);
      rightAliases.emplace(key, original);
      merge.result.unchanged.push_back(std::string(location) + "/" + original);
      return;
    }
    const std::string leftId = identity(l), rightId = identity(r);
    const bool leftFirst = leftId < rightId;
    const Bundle alternate = leftFirst ? r : l;
    const auto seed = std::string_view(leftFirst ? rightId : leftId).substr(0, 16);
    // A repeated merge may already contain the chosen alternate path.
    // Reuse that exact file and its companion instead of producing duplicates.
    std::string replacement = suffixedPath(original, seed);
    for (size_t index = 2;; ++index) {
      const auto candidate = lower(replacement);
      const auto occupied = [&](const Files& files) {
        const Bundle existing = bundle(files, candidate);
        return (existing.file || existing.sidecar) && !sameBundle(existing, alternate);
      };
      if (!occupied(left) && !occupied(right) && !occupied(output)) break;
      replacement = suffixedPath(original, std::string(seed) + "-" + std::to_string(index));
    }
    record(leftFirst ? l : r, original, leftFirst ? leftAliases : rightAliases);
    record(alternate, replacement, leftFirst ? rightAliases : leftAliases);
    merge.result.added.push_back(std::string(location) + "/" + replacement);
  });
}

std::string nodeKey(const XMLElement& child, std::string_view parent) {
  std::string key(child.Name());
  if (const auto* guid = child.Attribute("Guid")) {
    if (parent != "Comment") key += "/" + lower(guid);
  } else if (key == "Label" || key == "Tag" || key == "ReferenceLink" ||
             (key == "Labels" && !child.FirstChildElement())) {
    key += "/" + std::string(text(child));
  } else if (key == "File" || key == "DocumentReference") {
    // BCF 2.1 permits document references without a GUID. Their authored
    // local path or URL is the only stable identity available.
    const auto* ref = child.FirstChildElement(key == "File" ? "Reference" : "ReferencedDocument");
    if (!ref && key == "File") ref = child.FirstChildElement("Filename");
    key += "/" + (ref ? std::string(text(*ref)) : digest(serialize(child, true)));
  }
  return key;
}

std::string_view childOrder(std::string_view name) {
  if (name == "Markup") return "Header/Topic/Comment/Viewpoints/";
  if (name == "Topic") return "ReferenceLink/ReferenceLinks/Title/Priority/Index/Labels/CreationDate/"
      "CreationAuthor/ModifiedDate/ModifiedAuthor/DueDate/AssignedTo/Stage/Description/"
      "BimSnippet/DocumentReference/DocumentReferences/RelatedTopic/RelatedTopics/Comments/Viewpoints/";
  if (name == "Comment") return "Date/Author/Text/Comment/Viewpoint/ModifiedDate/ModifiedAuthor/";
  if (name == "ViewPoint" || name == "Viewpoints") return "Viewpoint/Snapshot/Index/ViewPoint/";
  if (name == "File") return "Filename/Date/Reference/";
  if (name == "BimSnippet") return "Reference/ReferenceSchema/";
  if (name == "DocumentReference") return "ReferencedDocument/DocumentGuid/Url/Description/";
  if (name == "Document") return "Filename/Description/";
  return {};
}

size_t childRank(std::string_view parent, std::string_view name) {
  const auto order = childOrder(parent);
  size_t offset = 0;
  for (const auto part : order | std::views::split('/')) {
    const std::string_view field(part.begin(), part.end());
    if (name == field) return offset;
    offset += field.size() + 1;
  }
  return std::string_view::npos;
}

bool structuredElement(const XMLElement& node) {
  constexpr std::array<std::string_view, 22> types{
      "Markup", "Header", "Topic", "Comments", "Comment", "Viewpoints", "ViewPoint",
      "File", "Files", "BimSnippet", "DocumentReference", "DocumentReferences", "RelatedTopics",
      "Labels", "ReferenceLinks", "DocumentInfo", "Documents", "Document", "ContainerTags",
      "ContainerMarkup", "ContainerPins", "ContainerLines"};
  return (node.FirstChildElement() || text(node).empty()) &&
      std::ranges::find(types, elementName(node)) != types.end();
}

std::string valueDescription(const XMLElement& element) {
  if (!element.FirstAttribute() && !element.FirstChildElement()) return std::string(text(element));
  return serialize(element, true);
}

XMLElement* mergeElement(const XMLElement* l, const XMLElement* r, XMLDocument& doc,
                         const std::string& key, Merge& merge) {
  const auto clone = [&](const XMLElement& node) { return node.DeepClone(&doc)->ToElement(); };
  if (!l || !r) {
    merge.result.added.push_back(key);
    return clone(l ? *l : *r);
  }
  if (serialize(*l, true) == serialize(*r, true)) {
    merge.result.unchanged.push_back(key);
    return clone(*l);
  }
  if (!structuredElement(*l) || !structuredElement(*r) ||
      (elementName(*l) == "DocumentReference" &&
       ((l->FirstChildElement("DocumentGuid") && r->FirstChildElement("Url")) ||
        (r->FirstChildElement("DocumentGuid") && l->FirstChildElement("Url"))))) {
    return clone(merge.conflict(key, valueDescription(*l), valueDescription(*r)) == BcfMergeSide::Left ? *l : *r);
  }

  auto* merged = doc.NewElement(l->Name());
  const auto attributes = [](const XMLElement& input) {
    std::map<std::string, std::string_view> result;
    for (auto* attr = input.FirstAttribute(); attr; attr = attr->Next()) result.emplace(attr->Name(), attr->Value());
    return result;
  };
  eachKey(attributes(*l), attributes(*r), [&](const std::string& name, const std::string_view* a,
      const std::string_view* b) {
    const auto field = key + "/@" + name;
    auto value = a ? *a : *b;
    if (!a || !b) {
      merge.result.added.push_back(field);
    } else if (*a == *b) {
      merge.result.unchanged.push_back(field);
    } else if (merge.conflict(field, std::string(*a), std::string(*b)) == BcfMergeSide::Right) {
      value = *b;
    }
    merged->SetAttribute(name.c_str(), std::string(value).c_str());
  });

  const auto children = [&](const XMLElement& input) {
    std::map<std::string, const XMLElement*> result;
    for (auto* child = input.FirstChildElement(); child; child = child->NextSiblingElement()) {
      auto identity = nodeKey(*child, input.Name());
      const auto [it, inserted] = result.emplace(identity, child);
      if (!inserted && serialize(*it->second, true) != serialize(*child, true))
        merge.result.unresolved.push_back(key + "/" + identity + " occurs more than once in an input");
    }
    return result;
  };
  const auto left = children(*l), right = children(*r);
  std::vector<std::pair<std::pair<size_t, std::string>, XMLElement*>> ordered;
  eachKey(left, right, [&](const std::string& name, const XMLElement* const* a, const XMLElement* const* b) {
    const auto* node = a ? *a : *b;
    ordered.push_back({{childRank(l->Name(), node->Name()), name},
                       mergeElement(a ? *a : nullptr, b ? *b : nullptr, doc, key + "/" + name, merge)});
  });
  std::ranges::sort(ordered, [](const auto& a, const auto& b) { return a.first < b.first; });
  for (const auto& entry : ordered) merged->InsertEndChild(entry.second);
  return merged;
}

template <typename Element, typename Visit>
void visitRecords(Element& markup, const char* groupName, const char* recordName, Visit visit) {
  const auto inGroup = [&](Element& owner) {
    for (auto* group = owner.FirstChildElement(groupName); group; group = group->NextSiblingElement(groupName)) {
      // BCF 2.1's singular ViewPoint type is written as <Viewpoints Guid=...>.
      if (group->Attribute("Guid")) visit(*group);
      else {
        for (auto* node = group->FirstChildElement(recordName); node; node = node->NextSiblingElement(recordName))
          visit(*node);
      }
    }
  };
  inGroup(markup);
  if (auto* topic = markup.FirstChildElement("Topic")) inGroup(*topic);
  if (std::string_view(recordName) == "Comment") {
    for (auto* comment = markup.FirstChildElement("Comment"); comment; comment = comment->NextSiblingElement("Comment"))
      visit(*comment);
  }
}

std::string_view pathValue(const XMLElement& element, const char* field) {
  if (const auto* child = element.FirstChildElement(field)) return trim(text(*child));
  if (const auto* value = element.Attribute(field)) return trim(value);
  return {};
}

bool externalReference(const XMLElement& element, bool defaultValue = false) {
  const auto* value = element.Attribute("IsExternal");
  if (!value) value = element.Attribute("isExternal");
  return value ? (std::string_view(value) == "true" || std::string_view(value) == "1") : defaultValue;
}

bool referenceText(const XMLElement& element) {
  const auto* parent = element.Parent() ? element.Parent()->ToElement() : nullptr;
  if (!parent) return false;
  auto tag = elementName(element), container = elementName(*parent);
  if (container == "ViewPoint" || (container == "Viewpoints" && parent->Attribute("Guid")))
    return tag == "Viewpoint" || tag == "Snapshot";
  if (tag == "Reference" && container == "Bitmap") return true;
  if (tag == "Reference" && (container == "BimSnippet" || container == "File"))
    return !externalReference(*parent, container == "File");
  return tag == "ReferencedDocument" && container == "DocumentReference" && !externalReference(*parent);
}

bool rewritePaths(XMLElement& element, const Aliases& aliases) {
  const auto rename = [&](std::string_view path) -> const std::string* {
    if (auto valid = relativePath(trim(path))) {
      if (const auto it = aliases.find(lower(*valid)); it != aliases.end() && it->second != path)
        return &it->second;
    }
    return nullptr;
  };
  bool changed = false;
  if (referenceText(element)) {
    if (const auto* path = rename(text(element))) {
      element.SetText(path->c_str());
      changed = true;
    }
  }
  if (elementName(element) == "ViewPoint") {
    for (const char* attribute : {"Viewpoint", "Snapshot"}) {
      if (const auto* value = element.Attribute(attribute)) {
        if (const auto* path = rename(value)) {
          element.SetAttribute(attribute, path->c_str());
          changed = true;
        }
      }
    }
  }
  for (auto* child = element.FirstChildElement(); child; child = child->NextSiblingElement())
    changed = rewritePaths(*child, aliases) || changed;
  return changed;
}

void checkMarkupGuids(const XMLElement& markup, const std::string& key, Merge& merge) {
  const auto check = [&](const char* group, const char* tag) {
    std::set<std::string> ids;
    visitRecords(markup, group, tag, [&](const XMLElement& record) {
      const auto* guid = record.Attribute("Guid");
      if (!guid || !isGuid(guid) || !ids.insert(lower(guid)).second)
        merge.result.unresolved.push_back(key + " needs a unique " + tag + " GUID for every record");
    });
  };
  check("Comments", "Comment");
  check("Viewpoints", "ViewPoint");
}

struct TopicPayload {
  Files binaries;
  Files viewpoints;
};

std::set<std::string> collectViewpointPaths(const Topic* topic) {
  std::set<std::string> viewpoints;
  if (!topic) return viewpoints;
  visitRecords(*topic->markup->RootElement(), "Viewpoints", "ViewPoint", [&](const XMLElement& node) {
    const auto value = pathValue(node, "Viewpoint");
    if (const auto path = relativePath(value); path && topic->payload.contains(lower(*path)))
      viewpoints.insert(lower(*path));
  });
  return viewpoints;
}

TopicPayload partitionPayload(const Topic* topic, const std::set<std::string>& viewpoints,
                              const std::string& key, Merge& merge) {
  TopicPayload payload;
  if (!topic) return payload;
  for (const auto& [name, file] : topic->payload) {
    bool paired = false;
    if (name.ends_with(viewpointSidecarSuffix)) {
      const auto base = name.substr(0, name.size() - viewpointSidecarSuffix.size());
      paired = viewpoints.contains(base);
      if (paired && !topic->payload.contains(base))
        merge.result.unresolved.push_back(key + ": orphaned viewpoint sidecar " + file.path);
    }
    auto& output = paired || viewpoints.contains(name) ? payload.viewpoints : payload.binaries;
    output.emplace(name, file);
  }
  return payload;
}

void rewriteViewpoints(Files& viewpoints, const std::set<std::string>& references, const Aliases& aliases,
                       const Files& payload, const std::string& scope, Merge& merge) {
  for (const auto& path : references) {
    auto& file = viewpoints.at(path);
    const auto original = view(file.bytes);
    auto docs = readXml(original, "VisualizationInfo");
    if (!docs) {
      merge.result.unresolved.push_back(scope + ": cannot parse viewpoint " + file.path);
      continue;
    }
    auto& root = *docs->RootElement();
    const auto checkBitmap = [&](const XMLElement& bitmap) {
      const auto path = relativePath(pathValue(bitmap, "Reference"));
      if (!path || !payload.contains(lower(*path)))
        merge.result.unresolved.push_back(scope + ": viewpoint " + file.path + " has a missing bitmap");
    };
    for (auto* bitmap = root.FirstChildElement("Bitmap"); bitmap; bitmap = bitmap->NextSiblingElement("Bitmap"))
      checkBitmap(*bitmap);
    if (auto* bitmaps = root.FirstChildElement("Bitmaps"))
      for (auto* bitmap = bitmaps->FirstChildElement("Bitmap"); bitmap; bitmap = bitmap->NextSiblingElement("Bitmap"))
        checkBitmap(*bitmap);
    if (!rewritePaths(root, aliases)) continue;
    if (auto sidecar = viewpoints.find(path + std::string(viewpointSidecarSuffix)); sidecar != viewpoints.end()) {
      auto extra = readXml(view(sidecar->second.bytes), "ContainerViewpoint");
      if (extra && extra->RootElement()->Attribute("VisualizationSha256", digest(original).c_str())) {
        file.bytes = serialize(*docs);
        extra->RootElement()->SetAttribute("VisualizationSha256", digest(view(file.bytes)).c_str());
        sidecar->second.bytes = serialize(*extra);
        continue;
      }
    }
    file.bytes = serialize(*docs);
  }
}

bool mergeInTopicSidecar(const Topic& topic, const std::string& scope, Merge& merge) {
  if (topic.originalSidecar.empty()) return false;
  auto sidecar = readXml(topic.originalSidecar, "ContainerTopic");
  if (!sidecar || !sidecar->RootElement()->Attribute("Version", "1") ||
      !sidecar->RootElement()->Attribute("MarkupSha256", digest(topic.originalMarkup).c_str())) return false;
  const auto* local = sidecar->RootElement()->FirstChildElement("Markup");
  const auto* localTopic = local ? local->FirstChildElement("Topic") : nullptr;
  if (!localTopic) return false;
  auto& standard = *topic.markup->RootElement();
  auto& standardTopic = *standard.FirstChildElement("Topic");
  if (const auto* tags = localTopic->FirstChildElement("ContainerTags"))
    standardTopic.InsertEndChild(tags->DeepClone(topic.markup.get()));

  std::vector<XMLElement*> standardViews;
  visitRecords(standard, "Viewpoints", "ViewPoint", [&](XMLElement& view) { standardViews.push_back(&view); });
  visitRecords(*local, "Viewpoints", "ViewPoint", [&](const XMLElement& localView) {
    const auto* data = localView.FirstChildElement("ContainerMarkup");
    if (!data) return;
    XMLElement* matching = nullptr;
    const auto* localGuid = localView.Attribute("Guid");
    if (localGuid && isGuid(localGuid)) {
      const auto candidate = std::ranges::find_if(standardViews, [&](const auto* standardView) {
        const auto* guid = standardView->Attribute("Guid");
        return guid && lower(guid) == lower(localGuid);
      });
      if (candidate != standardViews.end()) matching = *candidate;
    }
    if (!matching) {
      const auto localFile = lower(pathValue(localView, "Viewpoint"));
      const auto localImage = lower(pathValue(localView, "Snapshot"));
      if (!localFile.empty() || !localImage.empty()) {
        for (auto* standardView : standardViews) {
          if (lower(pathValue(*standardView, "Viewpoint")) == localFile &&
              lower(pathValue(*standardView, "Snapshot")) == localImage) {
            if (matching) {
              matching = nullptr;
              break;
            }
            matching = standardView;
          }
        }
      }
    }
    if (!matching) {
      merge.result.unresolved.push_back(scope + ": viewpoint markup cannot be matched to a standard GUID");
      return;
    }
    auto* clone = data->DeepClone(topic.markup.get())->ToElement();
    // The standard row owns the GUID and file references after reconciliation.
    for (const char* name : {"Guid", "Viewpoint", "Snapshot"}) clone->DeleteAttribute(name);
    matching->InsertEndChild(clone);
  });
  return true;
}

void stripTopicSidecarMarkup(XMLElement& parent) {
  for (auto* child = parent.FirstChildElement(); child;) {
    auto* next = child->NextSiblingElement();
    if (elementName(*child) == "ContainerTags" || elementName(*child) == "ContainerMarkup") {
      parent.DeleteChild(child);
    } else {
      stripTopicSidecarMarkup(*child);
    }
    child = next;
  }
}

void validateAttachmentReferences(const XMLElement& markup, const Files& payload, const Files& rootFiles,
                                  const std::string& scope, Merge& merge) {
  const auto checkPayload = [&](std::string_view value) {
    if (value.empty()) return;
    if (const auto local = relativePath(value); !local || !payload.contains(lower(*local)))
      merge.result.unresolved.push_back(scope + ": missing or unsafe attachment " + std::string(value));
  };
  visitRecords(markup, "Viewpoints", "ViewPoint", [&](const XMLElement& node) {
    if (const auto* path = node.Attribute("Viewpoint")) checkPayload(path);
    if (const auto* path = node.Attribute("Snapshot")) checkPayload(path);
  });
  const auto visit = [&](const auto& self, const XMLElement& node) -> void {
    if (referenceText(node)) checkPayload(trim(text(node)));
    if (elementName(node) == "DocumentGuid" &&
        (!isGuid(text(node)) || !rootFiles.contains("documents/" + lower(text(node)))))
      merge.result.unresolved.push_back(scope + ": document reference has no package attachment " + std::string(text(node)));
    for (auto* child = node.FirstChildElement(); child; child = child->NextSiblingElement()) self(self, *child);
  };
  visit(visit, markup);
}

void validateCommentViewpoints(const XMLElement& markup, const std::string& scope, Merge& merge) {
  std::set<std::string> viewpointIds;
  visitRecords(markup, "Viewpoints", "ViewPoint", [&](const XMLElement& node) {
    if (const auto* guid = node.Attribute("Guid")) viewpointIds.insert(lower(guid));
  });
  visitRecords(markup, "Comments", "Comment", [&](const XMLElement& node) {
    if (const auto* viewpoint = node.FirstChildElement("Viewpoint")) {
      if (const auto* guid = viewpoint->Attribute("Guid"); !guid || !viewpointIds.contains(lower(guid)))
        merge.result.unresolved.push_back(scope + ": comment references a missing viewpoint GUID");
    }
  });
}

void mergeTopic(const std::string& id, const Topic* l, const Topic* r, const Files& leftRoot,
                const Files& rightRoot, Files& result, Merge& merge) {
  const auto scope = "Topic " + id;
  const auto validateSource = [&](const Topic* topic, const Files& root, std::string_view side) {
    if (!topic) return;
    auto& markup = *topic->markup->RootElement();
    const auto source = std::string(side) + " archive, " + scope;
    normalizeGuids(markup);
    checkMarkupGuids(markup, source, merge);
    validateAttachmentReferences(markup, topic->payload, root, source, merge);
  };
  validateSource(l, leftRoot, "Left");
  validateSource(r, rightRoot, "Right");
  const auto leftReferences = collectViewpointPaths(l), rightReferences = collectViewpointPaths(r);
  auto viewpointPaths = leftReferences;
  viewpointPaths.insert(rightReferences.begin(), rightReferences.end());
  auto left = partitionPayload(l, viewpointPaths, scope, merge);
  auto right = partitionPayload(r, viewpointPaths, scope, merge);
  Aliases leftAliases, rightAliases;
  Files payload;
  mergePayload(left.binaries, right.binaries, payload, leftAliases, rightAliases, false, scope, merge);
  rewriteViewpoints(left.viewpoints, leftReferences, leftAliases, left.binaries, "Left archive, " + scope, merge);
  rewriteViewpoints(right.viewpoints, rightReferences, rightAliases, right.binaries, "Right archive, " + scope, merge);
  mergePayload(left.viewpoints, right.viewpoints, payload, leftAliases, rightAliases, true, scope, merge);

  const auto prepare = [&](const Topic* topic, const Aliases& aliases) {
    if (!topic) return false;
    const auto sidecar = mergeInTopicSidecar(*topic, scope, merge);
    rewritePaths(*topic->markup->RootElement(), aliases);
    return sidecar;
  };
  const bool leftSidecar = prepare(l, leftAliases), rightSidecar = prepare(r, rightAliases);

  XMLDocument merged;
  merged.InsertEndChild(merged.NewDeclaration());
  auto* root = mergeElement(l ? l->markup->RootElement() : nullptr,
                            r ? r->markup->RootElement() : nullptr, merged, scope, merge);
  merged.InsertEndChild(root);
  validateAttachmentReferences(*root, payload, result, scope, merge);
  validateCommentViewpoints(*root, scope, merge);

  const auto augmented = leftSidecar || rightSidecar ? serialize(*root) : std::string{};
  stripTopicSidecarMarkup(*root);
  auto xml = serialize(merged);
  const auto write = [&](std::string path, Bytes bytes) {
    if (!put(result, id + "/" + path, std::move(bytes)))
      merge.result.unresolved.push_back(scope + ": archive file conflicts with " + path);
  };
  if (!augmented.empty()) {
    write(std::string(topicSidecar),
        "<ContainerTopic Version=\"1\" MarkupSha256=\"" + digest(xml) + "\">\n" +
        augmented + "\n</ContainerTopic>\n");
  }
  write("markup.bcf", std::move(xml));
  for (auto& [name, file] : payload) write(file.path, std::move(file.bytes));
}

Files mergeRootFiles(const Package& left, const Package& right, Merge& merge) {
  Files result, leftPayload, rightPayload;
  eachKey(left.root, right.root, [&](const std::string& key, const File* a, const File* b) {
    if (!knownRootFile(key)) {
      if (a) leftPayload.emplace(key, *a);
      if (b) rightPayload.emplace(key, *b);
      return;
    }
    if (key == "bcf.version") {
      const auto* file = (a && b) ? (view(a->bytes) < view(b->bytes) ? a : b) : (a ? a : b);
      put(result, key, file->bytes);
      return;
    }
    if (key == "documents.xml") {
      auto l = a ? readXml(view(a->bytes), "DocumentInfo") : nullptr;
      auto r = b ? readXml(view(b->bytes), "DocumentInfo") : nullptr;
      if ((a && !l) || (b && !r)) {
        merge.result.unresolved.push_back("Invalid documents.xml");
      } else {
        XMLDocument doc;
        doc.InsertEndChild(doc.NewDeclaration());
        if (l) normalizeGuids(*l->RootElement());
        if (r) normalizeGuids(*r->RootElement());
        doc.InsertEndChild(mergeElement(l ? l->RootElement() : nullptr, r ? r->RootElement() : nullptr, doc, key, merge));
        put(result, key, serialize(doc));
      }
      return;
    }
    const bool document = key.starts_with("documents/") && isGuid(std::string_view(key).substr(10));
    if (!a || !b) {
      const File& file = a ? *a : *b;
      merge.result.added.push_back(file.path);
      put(result, document ? key : file.path, file.bytes);
    } else if (view(a->bytes) == view(b->bytes)) {
      merge.result.unchanged.push_back(key);
      put(result, document ? key : std::min(a->path, b->path), a->bytes);
    } else {
      const auto describe = [&](const File& file) {
        const auto bytes = view(file.bytes);
        return document ? std::to_string(bytes.size()) + " bytes (SHA-256 " + digest(bytes) + ")" : std::string(bytes);
      };
      const bool keepLeft = merge.conflict(key, describe(*a), describe(*b)) == BcfMergeSide::Left;
      put(result, document ? key : std::min(a->path, b->path), (keepLeft ? a : b)->bytes);
    }
  });
  Aliases leftAliases, rightAliases;
  mergePayload(leftPayload, rightPayload, result, leftAliases, rightAliases, false, "Archive", merge);
  if (!result.contains("bcf.version"))
    put(result, "bcf.version", "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Version VersionId=\"" +
        left.version + "\"/>\n");
  return result;
}

}  // namespace

BcfArchiveMergeResult MergeBcfArchiveEntries(std::span<const BcfArchiveFile> left,
                                            std::span<const BcfArchiveFile> right,
                                            std::span<const BcfMergeChoice> choices) {
  Merge merge(choices);
  auto a = indexArchive(left, "Left", merge);
  auto b = indexArchive(right, "Right", merge);
  if (!a.version.empty() && !b.version.empty() && a.version != b.version)
    merge.result.unresolved.push_back("Both review archives must use the same BCF version");
  if (!merge.result.unresolved.empty()) return std::move(merge.result);

  auto files = mergeRootFiles(a, b, merge);
  eachKey(a.topics, b.topics, [&](const std::string& id, const Topic* l, const Topic* r) {
    mergeTopic(id, l, r, a.root, b.root, files, merge);
  });
  if (merge.ready()) {
    merge.result.files.reserve(files.size());
    for (auto& [name, file] : files) {
      auto bytes = std::holds_alternative<std::string>(file.bytes)
          ? std::move(std::get<std::string>(file.bytes)) : std::string(view(file.bytes));
      merge.result.files.push_back({std::move(file.path), std::move(bytes)});
    }
  }
  return std::move(merge.result);
}

}  // namespace container::ui::bcf
