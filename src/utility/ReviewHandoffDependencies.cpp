#include "ReviewHandoffDependencies.h"

#include "../geometry/GltfSourceJson.h"
#include "BoundedJson.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/NativeFilePath.h"
#include "Container/utility/Platform.h"
#include "ReviewProjectLocalInspection.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace container::util::detail {
namespace {

namespace fs = std::filesystem;
using Json = bounded_json::Json;
using Paths = std::set<fs::path>;
using Aliases = std::map<fs::path, fs::path>;

void Require(bool ok, const char* message) {
  if (!ok) throw std::invalid_argument(message);
}

std::string Extension(const fs::path& path) {
  auto value = pathToUtf8(path.extension());
  for (auto& ch : value)
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 'a' - 'A');
  return value;
}

void CheckLocalFile(const fs::path& path) {
  Require(IsLocalReviewPath(path) && fs::is_regular_file(nativeFilePath(path)), "Expected a direct local file.");
}

// Only inspect metadata. A GLB binary chunk may be much larger than its JSON.
std::string ReadText(const fs::path& path, std::stop_token stop) {
  CheckLocalFile(path);
  std::ifstream input(nativeFilePath(path), std::ios::binary | std::ios::ate);
  const std::streamoff size = input.tellg();
  Require(size >= 0, "Cannot read file size.");
  input.seekg(0);
  uint64_t count = static_cast<uint64_t>(size);
  if (Extension(path) == ".glb") {
    namespace glb = geometry::gltf::detail;
    std::array<unsigned char, glb::kGlbJsonOffset> prefix{};
    input.read(reinterpret_cast<char*>(prefix.data()), prefix.size());
    const auto length = glb::GlbJsonChunkLength(prefix, count);
    Require(input.good() && length.has_value(), "Invalid GLB header or JSON chunk.");
    count = *length;
  }
  std::string bytes;
  Require(count <= bytes.max_size(), "File metadata exceeds available address space.");
  std::array<char, 65536> block;
  while (count) {
    checkModelImportCancellation(stop);
    const auto part = static_cast<size_t>((std::min<uint64_t>)(count, block.size()));
    input.read(block.data(), static_cast<std::streamsize>(part));
    Require(input.good(), "Resource changed during dependency discovery.");
    bytes.append(block.data(), part);
    count -= part;
  }
  return bytes;
}

Json ReadJson(const fs::path& path, std::stop_token stop) {
  const auto text = ReadText(path, stop);
  auto root = bounded_json::parse(text, {text.size(), 128, std::string_view::npos});
  Require(root.is_object(), "Expected an object containing asset metadata.");
  return root;
}

fs::path RelativeFile(std::string_view text) {
  Require(!text.empty() && text.find_first_of(":\\") == text.npos &&
          std::ranges::none_of(text, [](unsigned char ch) { return ch < 32 || ch == 127; }),
          "Expected a portable local file reference without a scheme, drive or backslash.");
  const auto path = pathFromUtf8(text).lexically_normal();
  Require(!path.has_root_path() && path.has_filename() && path != "." && path.filename() != "..",
          "A file reference is absolute or does not name a file.");
  return path;
}

fs::path DecodeUri(std::string_view uri, bool tinyGltf) {
  Require(uri.find_first_of("?#") == uri.npos, "Cannot package a URI with a query or fragment.");
  std::string result;
  result.reserve(uri.size());
  for (size_t i = 0; i < uri.size(); ++i) {
    if (uri[i] == '%') {
      Require(uri.size() - i >= 3, "Incomplete URI escape.");
      const auto* start = uri.data() + i + 1;
      unsigned char byte{};
      const auto decoded = std::from_chars(start, start + 2, byte, 16);
      Require(decoded.ec == std::errc{} && decoded.ptr == start + 2 && byte != '/', "Invalid URI escape.");
      result += static_cast<char>(byte);
      i += 2;
    } else {
      // TinyGLTF decodes '+' in buffer and image URIs. Linked files and
      // external IES profiles use the renderer's percent-only decoding.
      result += tinyGltf && uri[i] == '+' ? ' ' : uri[i];
    }
  }
  return RelativeFile(result);
}

const Json& Array(const Json& parent, const char* field) {
  static const Json empty = Json::array();
  const auto found = parent.find(field);
  if (found == parent.end()) return empty;
  Require(found->is_array(), "Expected a resource array.");
  return *found;
}

struct Scan {
  fs::path folder;
  std::stop_token stop;
  std::map<fs::path, uint64_t> recorded;
  Paths used, files, directories;
  std::vector<std::string> diagnostics;
  Paths ancestors;
  size_t placements{};

  bool requireRecorded(const fs::path& path) {
    checkModelImportCancellation(stop);
    if (!used.insert(path).second) return recorded.contains(path);
    if (recorded.contains(path)) return true;
    diagnostics.push_back("External file has no recorded revision: " + pathToUtf8(path));
    return false;
  }

  void gltf(const fs::path& path, const Aliases& aliases = {}) {
    checkModelImportCancellation(stop);
    Require(ancestors.size() <= 16 && ancestors.insert(path).second, "Cyclic or deeply nested linked glTF.");
    const auto doc = ReadJson(folder / path, stop);
    const auto base = path.parent_path();
    const bool linked = ancestors.size() > 1 || doc.contains("externalAssets");
    const auto resources = [&](const Json& rows, bool ordinary) {
      for (const auto& entry : rows) {
        checkModelImportCancellation(stop);
        const auto uri = entry.find("uri");
        if (uri == entry.end()) continue; // Buffer view or GLB BIN payload.
        const auto& text = uri->get_ref<const std::string&>();
        if (text.starts_with("data:")) continue;
        const auto decoded = DecodeUri(text, ordinary && !linked);
        const auto alias = aliases.find(decoded);
        requireRecorded(alias == aliases.end() ? (base / decoded).lexically_normal() : alias->second);
      }
    };
    resources(Array(doc, "buffers"), true);
    resources(Array(doc, "images"), true);
    if (doc.contains("extensions") && doc.at("extensions").contains("EXT_lights_ies"))
      resources(Array(doc.at("extensions").at("EXT_lights_ies"), "lights"), false);

    // In the linked-assets profile, each placed child can have a distinct
    // alias map. Its resources are still recorded relative to the root file.
    if (linked) {
      const auto& entries = Array(doc, "files");
      const auto& external = Array(doc, "externalAssets");
      const auto file = [&](const Json& entry) {
        return (base / DecodeUri(entry.at("uri").get_ref<const std::string&>(), false)).lexically_normal();
      };
      std::set<size_t> visited;
      for (const auto& node : Array(doc, "nodes")) {
        checkModelImportCancellation(stop);
        if (!node.contains("externalAsset")) continue;
        const auto id = external.at(node.at("externalAsset").get<size_t>()).at("file").get<size_t>();
        if (!visited.insert(id).second) continue;
        Require(++placements <= 4096, "Too many linked glTF placements.");
        const auto& entry = entries.at(id);
        const auto child = file(entry);
        if (!requireRecorded(child)) continue;
        Require(Extension(child) == ".gltf" || Extension(child) == ".glb", "Unsupported linked glTF file.");
        Aliases childAliases;
        for (const auto& alias : Array(entry, "aliases")) {
          const auto name = DecodeUri(alias.at("alias").get_ref<const std::string&>(), false);
          const auto target = file(entries.at(alias.at("file").get<size_t>()));
          Require(childAliases.emplace(name, target).second, "Duplicate linked glTF alias.");
        }
        gltf(child, childAliases);
      }
    }
    ancestors.erase(path);
  }

  void ifcx(const fs::path& path) {
    const auto doc = ReadJson(folder / path, stop);
    const auto base = path.parent_path();
    for (const auto& entry : Array(doc, "imports")) {
      checkModelImportCancellation(stop);
      if (!entry.contains("uri")) continue;
      const auto& raw = entry.at("uri").get_ref<const std::string&>();
      const auto uri = std::string_view(raw).substr(0, raw.find_first_of("?#"));
      if (Extension(pathFromUtf8(uri)) == ".ifcx")
        requireRecorded((base / RelativeFile(uri)).lexically_normal());
    }
    // SourceSnapshot fingerprints IFCX layers. The renderer resolves material
    // images against each layer before composing them, outside that inventory.
    static const Json::json_pointer textures[]{
        Json::json_pointer("/pbrMetallicRoughness/baseColorTexture"),
        Json::json_pointer("/pbrMetallicRoughness/metallicRoughnessTexture"),
        Json::json_pointer("/normalTexture/texture"), Json::json_pointer("/occlusionTexture/texture"),
        Json::json_pointer("/emissiveTexture")};
    for (const auto& item : Array(doc, "data")) {
      checkModelImportCancellation(stop);
      if (!item.contains("attributes") || !item.at("attributes").contains("gltf::material")) continue;
      const auto& material = item.at("attributes").at("gltf::material");
      for (const auto& key : textures) {
        if (!material.contains(key) || !material.at(key).is_string()) continue;
        const auto& name = material.at(key).get_ref<const std::string&>();
        if (!name.empty()) files.insert((base / RelativeFile(name)).lexically_normal());
      }
    }
  }

  void session(const fs::path& path);
  void annotation(const fs::path& path);
};

// CameraSessionReader enumerates committed receipts, not every file in an
// archive. A new receipt can change the effective inventory even if session.json
// is byte-identical. Check names before opening only the recorded receipts.
void Scan::session(const fs::path& path) {
  const auto doc = ReadJson(folder / path, stop);
  const auto& tracks = Array(doc, "tracks");
  Require(doc.at("schema") == "container.camera-session" && doc.at("version") == 1 &&
          (doc.at("state") == "complete" || doc.at("state") == "limited" || doc.at("state") == "failed") &&
          !tracks.empty() && tracks.size() <= 8, "Expected a finalized camera session.");
  for (const auto& link : Array(doc, "telemetry")) {
    Require(link.at("kind") == "telemetry" || link.at("kind") == "twinRecording", "Unknown telemetry reference.");
    files.insert(RelativeFile(link.at("path").get_ref<const std::string&>()));
  }

  for (size_t i = 0; i < tracks.size(); ++i) {
    checkModelImportCancellation(stop);
    const auto name = "track-00" + std::to_string(i);
    Require(tracks.at(i).at("directory") == name, "Camera track directory is not canonical.");
    const auto dir = folder / name;
    Require(IsLocalReviewPath(dir) && fs::is_directory(nativeFilePath(dir)), "Missing or nonlocal camera track directory.");
    directories.insert(name);
    Paths receipts;
    for (const auto& entry : fs::directory_iterator(nativeFilePath(dir))) {
      checkModelImportCancellation(stop);
      const auto filename = pathToUtf8(entry.path().filename());
      if (filename.starts_with("segment-") && filename.size() == 19 && filename.ends_with(".json") &&
          filename.find_first_not_of("0123456789", 8) == 14)
        receipts.insert(fs::path(name) / entry.path().filename());
    }
    size_t ordinal = 0;
    for (const auto& receipt : receipts) {
      ++ordinal;
      if (!requireRecorded(receipt)) continue;
      const auto segment = ReadJson(folder / receipt, stop);
      const auto stem = pathToUtf8(receipt.stem());
      const auto number = std::to_string(ordinal);
      Require(segment.at("schema") == "container.camera-segment" && segment.at("version") == 1 &&
              segment.at("ordinal") == ordinal && number.size() <= 6 &&
              stem == "segment-" + std::string(6 - number.size(), '0') + number,
              "Camera segment receipts must have contiguous ordinals.");
      const auto& codec = segment.at("codec");
      Require(codec == "h264" || codec == "ffv1", "Unsupported camera segment codec.");
      const auto media = stem + (codec == "h264" ? ".mp4" : ".mkv");
      Require(segment.at("media") == media, "Camera receipt references a noncanonical media file.");
      const auto relative = fs::path(name) / media;
      if (requireRecorded(relative))
        Require(segment.at("mediaBytes") == recorded.at(relative), "Camera media size disagrees with its receipt.");
    }
  }
}

std::string XmlPath(std::string_view text) {
  std::string result;
  while (!text.empty()) {
    const auto at = text.find('&');
    result.append(text.substr(0, at));
    if (at == text.npos) break;
    const auto end = text.find(';', at);
    Require(end != text.npos, "Malformed BCF filename entity.");
    const auto entity = text.substr(at, end + 1 - at);
    if (entity == "&amp;") result += '&';
    else if (entity == "&quot;") result += '"';
    else if (entity == "&apos;") result += '\'';
    else if (entity == "&lt;") result += '<';
    else if (entity == "&gt;") result += '>';
    else throw std::invalid_argument("Unsupported entity in BCF filename.");
    text.remove_prefix(end + 1);
  }
  return result;
}

constexpr std::string_view whitespace = " \t\r\n";

std::string_view Trim(std::string_view text) {
  const auto begin = text.find_first_not_of(whitespace);
  if (begin == text.npos) return {};
  return text.substr(begin, text.find_last_not_of(whitespace) + 1 - begin);
}

// This CPU component has no desktop BCF or XML dependency. Only collect the
// local file fields of a loose topic. Never expand DTDs or resolve XML entities
// outside the markup. Archives are opaque, self-contained files.
void Scan::annotation(const fs::path& path) {
  if (Extension(path) == ".bcfzip") return;
  Require(Extension(path) == ".bcf", "Expected a BCF topic or archive.");
  const auto sidecar = [&](fs::path file) {
    if (*file.begin() == "..") return; // Do not probe a neighboring directory.
    file += ".container.xml";
    const auto absolute = folder / file;
    Require(IsLocalReviewPath(absolute), "BCF sidecar is not a direct local path.");
    if (fs::exists(nativeFilePath(absolute))) files.insert(file);
  };
  const auto reference = [&](std::string_view tag, std::string_view text) {
    if (text.empty() || (tag != "Viewpoint" && tag != "Snapshot")) return;
    const auto file = RelativeFile(XmlPath(text));
    files.insert(file);
    if (tag == "Viewpoint") sidecar(file);
  };

  const auto bytes = ReadText(folder / path, stop);
  if (bytes.starts_with("PK\x03\x04")) return;
  sidecar(path);
  std::string_view xml(bytes);
  if (xml.starts_with("\xef\xbb\xbf")) xml.remove_prefix(3);
  Require(!xml.contains('\0'), "Unsupported BCF markup encoding.");
  bool root = false;
  std::vector<std::string_view> stack;
  while (!(xml = Trim(xml)).empty()) {
    checkModelImportCancellation(stop);
    const auto opening = xml.find('<');
    Require(opening != xml.npos && (!stack.empty() || opening == 0), "Malformed BCF markup.");
    if (opening && stack.size() >= 2) {
      const auto parent = stack[stack.size() - 2];
      if (parent == "Viewpoints" || parent == "ViewPoint" || parent == "Markup" || parent == "Topic")
        reference(stack.back(), Trim(xml.substr(0, opening)));
    }
    xml.remove_prefix(opening);
    if (xml.starts_with("<!--") || xml.starts_with("<?")) {
      const std::string_view terminator = xml.starts_with("<!--") ? "-->" : "?>";
      const auto end = xml.find(terminator);
      Require(end != xml.npos, "Unterminated XML comment or processing instruction.");
      xml.remove_prefix(end + terminator.size());
      continue;
    }
    Require(!xml.starts_with("<!"), "Unsupported XML declaration in BCF markup.");
    xml.remove_prefix(1);
    const bool closing = xml.starts_with('/');
    if (closing) xml.remove_prefix(1);
    const auto tag = xml.substr(0, xml.find_first_of(" \t\r\n/>"));
    Require(!tag.empty(), "Missing BCF tag name.");
    xml.remove_prefix(tag.size());
    if (closing) {
      Require(!stack.empty() && stack.back() == tag, "Unmatched BCF closing tag.");
      stack.pop_back();
    } else {
      if (stack.empty()) {
        Require(!root && tag == "Markup", "Expected one BCF markup document.");
        root = true;
      }
      stack.push_back(tag);
    }

    while (!(xml = Trim(xml)).empty() && !xml.starts_with('>') && !xml.starts_with("/>")) {
      const auto name = xml.substr(0, xml.find_first_of("= \t\r\n/>"));
      Require(!closing && !name.empty(), "Unexpected BCF tag content.");
      xml = Trim(xml.substr(name.size()));
      Require(xml.starts_with('='), "Malformed BCF attribute.");
      xml = Trim(xml.substr(1));
      Require(xml.starts_with('"') || xml.starts_with('\''), "Unquoted BCF attribute.");
      const auto end = xml.find(xml.front(), 1);
      Require(end != xml.npos, "Unterminated BCF attribute.");
      if (tag == "ViewPoint" || tag == "Viewpoints" || tag == "ContainerMarkup")
        reference(name, xml.substr(1, end - 1));
      xml.remove_prefix(end + 1);
    }
    Require(!xml.empty(), "Unterminated BCF tag.");
    if (xml.starts_with("/>")) {
      Require(!closing, "Unexpected BCF closing tag.");
      stack.pop_back();
      xml.remove_prefix(1);
    }
    xml.remove_prefix(1);
  }
  Require(root && stack.empty(), "Incomplete BCF markup.");
}

} // namespace

HandoffCompanions DiscoverHandoffCompanions(
    const fs::path& owner, std::string_view kind,
    std::span<const ReviewProjectDependency> dependencies, std::stop_token stop) {
  checkModelImportCancellation(stop);
  Scan scan{owner.parent_path(), stop};
  try {
    CheckLocalFile(owner);
    for (const auto& dependency : dependencies) {
      checkModelImportCancellation(stop);
      const auto& file = dependency.path;
      const auto spelling = file.generic_u8string();
      const auto relative = RelativeFile(std::string_view(reinterpret_cast<const char*>(spelling.data()), spelling.size()));
      Require(scan.recorded.emplace(relative, dependency.fingerprint.byteSize).second,
              "Duplicate recorded dependency.");
    }
    const auto filename = owner.filename();
    if (kind == "gltf") {
      Require(Extension(owner) == ".gltf" || Extension(owner) == ".glb", "Unsupported glTF source format.");
      scan.gltf(filename);
    } else if (kind == "bim") {
      if (Extension(owner) == ".ifcx") {
        scan.ifcx(filename);
        // Keep implicit base layers too. The importer may discover them by
        // filename even when no explicit imports array was authored.
        for (const auto& [path, size] : scan.recorded) {
          Require(Extension(path) == ".ifcx", "Unexpected non-IFCX layer.");
          scan.requireRecorded(path);
          scan.ifcx(path);
        }
      } else {
        Require(Extension(owner) == ".ifc" || Extension(owner) == ".bim", "Unsupported BIM source format.");
      }
    } else if (kind == "annotation") {
      scan.annotation(filename);
    } else if (kind == "session") {
      scan.session(filename);
    } else {
      throw std::invalid_argument("Unknown dependency owner kind.");
    }
    for (const auto& [file, size] : scan.recorded) {
      if (!scan.used.contains(file))
        scan.diagnostics.push_back("Recorded dependency is outside the active inventory: " + pathToUtf8(file));
    }
  } catch (const ModelImportCancelled&) {
    throw;
  } catch (const Json::exception&) {
    scan.diagnostics.emplace_back("Malformed asset dependency metadata.");
  } catch (const std::exception& error) {
    scan.diagnostics.emplace_back(error.what());
  }
  checkModelImportCancellation(stop);
  for (const auto& [file, size] : scan.recorded) scan.files.erase(file);
  return {{scan.files.begin(), scan.files.end()}, {scan.directories.begin(), scan.directories.end()},
          std::move(scan.diagnostics)};
}

} // namespace container::util::detail
