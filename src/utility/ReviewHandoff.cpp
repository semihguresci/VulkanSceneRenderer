#include "Container/utility/ReviewHandoff.h"

#include "BoundedJson.h"
#include "ReviewHandoffDependencies.h"
#include "ReviewProjectLocalInspection.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <string_view>

namespace container::util {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Status = ReviewHandoffStatus;
using File = ReviewHandoffFile;
constexpr auto kProject = "review.vsrproject";
constexpr auto kReceipt = "handoff.json";

struct Prepared {
  ReviewHandoffPlan plan;
  std::string bytes;
  ContentFingerprint published;
  std::vector<fs::path> directories;
};

std::string Generic(const fs::path& path) {
  const auto text = path.generic_u8string();
  return {reinterpret_cast<const char*>(text.data()), text.size()};
}

std::string Fold(std::string text) {
  for (auto& ch : text)
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  return text;
}

bool Below(const fs::path& path, const fs::path& root) {
  const auto rel = path.lexically_relative(root);
  return !rel.empty() && !rel.has_root_path() && *rel.begin() != ".." && rel != ".";
}

// Keep the same relative links on hosts with different filename conventions.
bool Portable(const fs::path& path) {
  if (path.empty() || path.has_root_path() || path.filename().empty() ||
      path.filename() == "." || path.filename() == "..") return false;
  for (const auto& part : path) {
    if (part == "." || part == "..") continue;
    const auto name = Fold(Generic(part));
    if (name.empty() || name.ends_with('.') || name.ends_with(' ') ||
        name.find_first_of("\\:*?\"<>|") != std::string::npos ||
        std::ranges::any_of(name, [](unsigned char ch) { return ch < 32; })) return false;
    const auto base = name.substr(0, name.find('.'));
    if (base == "aux" || base == "nul" || base == "con" || base == "prn" ||
        (base.size() == 4 && (base.starts_with("com") || base.starts_with("lpt")) &&
         base.back() >= '0' && base.back() <= '9')) return false;
  }
  return true;
}

void Problem(File& file, Status status, std::string diagnostic) {
  file.status = status;
  file.diagnostic = std::move(diagnostic);
}

void CheckLocal(File& file, const fs::path& root, std::stop_token stop) {
  checkModelImportCancellation(stop);
  const auto& path = file.original;
  // A receipt can never grant access to paths outside the collected folder.
  if ((!root.empty() && !Below(path, root)) || !detail::IsLocalReviewPath(path)) {
    Problem(file, Status::Unsupported, "Expected a direct local path without links or redirection.");
    return;
  }
  std::error_code ec;
  const auto status = fs::symlink_status(nativeFilePath(path), ec);
  if (status.type() == fs::file_type::not_found || ec == std::errc::no_such_file_or_directory ||
      ec == std::errc::not_a_directory) {
    Problem(file, Status::Missing, "File is missing.");
    return;
  }
  if (ec || !fs::is_regular_file(status)) {
    Problem(file, Status::Unreadable, "Expected a readable regular file.");
    return;
  }
  try {
    file.fingerprint = FingerprintFileContent(nativeFilePath(path), stop);
    if (file.expected && file.expected != file.fingerprint)
      Problem(file, Status::Changed, "File differs from the saved project revision.");
  } catch (const ModelImportCancelled&) {
    throw;
  } catch (const std::exception& e) {
    Problem(file, Status::Unreadable, e.what());
  }
}

const char* AssetKind(ReviewSceneAssetKind kind) {
  using Kind = ReviewSceneAssetKind;
  switch (kind) {
    case Kind::Gltf: return "gltf";
    case Kind::Bim: return "bim";
    case Kind::Image: return "image";
    case Kind::VideoFile: return "video";
    case Kind::CameraSession: return "session";
  }
  throw std::invalid_argument("Unknown review asset kind.");
}

// The native loader permits stale references for subsequent repair. A complete
// handoff additionally needs resolvable owners and matching source revisions.
void CheckReferences(const ReviewProject& project, ReviewHandoffPlan& plan) {
  std::map<std::string, ContentFingerprint> sources, assets;
  for (const auto& source : project.sources) sources.emplace(source.key, ReviewProjectSourceRevision(source));
  for (const auto& asset : project.sceneObjects.assets) assets.emplace(asset.id, ReviewSceneAssetRevision(asset));
  const auto check = [&](const auto& table, const std::string& key, const ContentFingerprint& revision,
                         std::string_view kind) {
    const auto it = table.find(key);
    if (it == table.end() || it->second != revision)
      plan.diagnostics.push_back("Unresolved " + std::string(kind) + " revision for " + key + ".");
  };
  if (project.selection)
    check(sources, project.selection->sourceKey, project.selection->fingerprint, "selection");
  for (const auto& measurement : project.measurements) {
    for (const auto& anchor : measurement.anchors) {
      if (anchor.source) {
        const auto& ref = anchor.source->object;
        check(sources, ref.sourceKey, ref.fingerprint, "measurement anchor");
      }
    }
  }
  for (const auto& view : project.explosionViews)
    for (const auto& rule : view.rules)
      check(sources, rule.occurrence.sourceKey, rule.occurrence.fingerprint, "explosion rule");
  for (const auto& parts : project.assemblyParts) check(sources, parts.sourceKey, parts.revision, "assembly");
  if (const auto& s = project.constructionSchedule)
    check(sources, s->sourceKey, s->sourceRevision, "schedule");
  if (project.takeoff) {
    for (const auto& r : project.takeoff->revisions) check(sources, r.sourceKey, r.fingerprint, "takeoff");
    if (!project.takeoff->unresolved.empty()) plan.diagnostics.emplace_back("Unresolved takeoff occurrences.");
  }
  std::map<uint64_t, std::string> instances;
  for (const auto& node : project.sceneObjects.nodes)
    if (node.kind == ReviewSceneNodeKind::Model && node.asset) instances.emplace(node.id, *node.asset);
  for (const auto& node : project.sceneObjects.nodes) {
    if (const auto& ref = node.attachment) {
      if (ref->instance && (!instances.contains(*ref->instance) || instances.at(*ref->instance) != ref->sourceKey))
        plan.diagnostics.push_back("Unresolved attachment on object " + std::to_string(node.id) + ".");
      check(ref->instance ? assets : sources, ref->sourceKey, ref->revision, "attachment");
    }
  }
  for (const auto& evidence : project.inspectionEvidence)
    check(assets, evidence.sessionAsset, evidence.revision, "inspection evidence");
}

size_t ParentCount(const fs::path& path) {
  size_t depth = 0;
  for (const auto& part : path.lexically_normal()) {
    if (part != "..") break;
    ++depth;
  }
  return depth;
}

class Planner {
  Prepared result_;
  fs::path root_; // Empty during preview. Confine offline verification to this directory.
  std::stop_token stop_;
  std::set<std::string> files_, folders_;

  void add(File row) {
    auto& plan = result_.plan;
    const auto key = Fold(Generic(row.destination));
    if (!root_.empty() && !row.included && row.status != Status::Missing)
      plan.diagnostics.push_back(row.pointer + " was omitted but its target is not absent.");
    if (!root_.empty() && (root_ / row.destination) != row.original)
      plan.diagnostics.push_back(row.pointer + " does not use its assigned relative path.");
    if (!files_.insert(key).second || folders_.contains(key))
      Problem(row, Status::Unsupported, "Destination name collision.");
    for (auto path = row.destination.parent_path(); !path.empty(); path = path.parent_path()) {
      const auto parent = Fold(Generic(path));
      if (files_.contains(parent)) Problem(row, Status::Unsupported, "File and directory paths collide.");
      if (!folders_.insert(parent).second) break;
    }
    if (row.included && row.status == Status::Ready && row.fingerprint && row.kind != "project") {
      const auto size = row.fingerprint->byteSize;
      if (size > std::numeric_limits<uint64_t>::max() - plan.totalBytes)
        throw std::overflow_error("The handoff byte count exceeds the supported range.");
      plan.totalBytes += size;
    }
    if (row.included && row.status != Status::Ready)
      plan.diagnostics.push_back(row.pointer + " (" + Generic(row.original) + "): " + row.diagnostic);
    plan.files.push_back(std::move(row));
  }

  void owner(fs::path& path, std::string pointer, const fs::path& folder, std::string kind,
             std::optional<ContentFingerprint> expected = {},
             std::span<const ReviewProjectDependency> dependencies = {}) {
    const bool optional = kind == "video" || kind == "session";
    const bool included = !optional || result_.plan.includeMedia;
    const auto parent = path.parent_path();
    File main{pointer, kind, path, {}, included, !optional, {}, expected};
    CheckLocal(main, root_, stop_);
    if (!Portable(path.filename())) Problem(main, Status::Unsupported, "Filename is not portable.");
    const auto extension = Fold(Generic(path.extension()));
    if (kind == "image" && (extension != ".png" && extension != ".jpg" && extension != ".jpeg"))
      Problem(main, Status::Unsupported, "The editor requires a PNG or JPEG image.");
    if (kind == "bim" && pointer.starts_with("/sources/") && extension == ".ifcx")
      Problem(main, Status::Unsupported, "IFCX is supported as an authored model asset only.");
    size_t levels = 0;
    std::vector<File> members;
    const auto member = [&](const fs::path& relative, std::string type, size_t index,
                            std::optional<ContentFingerprint> recorded) {
      File row{pointer + "/" + (recorded ? "dependencies/" : "companions/") + std::to_string(index),
               std::move(type), (parent / relative).lexically_normal(), relative, included, !optional, {}, recorded};
      if (!Portable(relative)) {
        Problem(row, Status::Unsupported, "Absolute, external or nonportable reference would change the revision.");
        row.destination.clear();
      } else {
        CheckLocal(row, root_, stop_);
        levels = std::max(levels, ParentCount(relative));
      }
      members.push_back(std::move(row));
    };
    for (size_t i = 0; i < dependencies.size(); ++i)
      member(dependencies[i].path, "dependency", i, dependencies[i].fingerprint);

    detail::HandoffCompanions extra;
    if (included && kind != "image" && kind != "video" && main.status == Status::Ready &&
        std::ranges::all_of(members, [](const auto& f) { return f.status == Status::Ready; })) {
      try {
        extra = detail::DiscoverHandoffCompanions(path, kind, dependencies, stop_);
      } catch (const ModelImportCancelled&) {
        throw;
      } catch (const std::exception& e) {
        extra.diagnostics.emplace_back(e.what());
      }
      if (!extra.diagnostics.empty()) {
        Problem(main, Status::Unsupported, extra.diagnostics.front());
        for (size_t i = 1; i < extra.diagnostics.size(); ++i)
          result_.plan.diagnostics.push_back(pointer + ": " + extra.diagnostics[i]);
      } else {
        for (size_t i = 0; i < extra.files.size(); ++i) member(extra.files[i], "companion", i, {});
      }
    }

    // One deterministic subtree per logical source. Retain the minimum suffix
    // of its parent path needed for "../" links and never rewrite dependency IDs.
    fs::path suffix, ancestor = parent;
    for (size_t i = 0; i < levels; ++i) {
      if (!Portable(ancestor.filename())) {
        Problem(main, Status::Unsupported, "Relative dependency reaches beyond its portable parent folders.");
        break;
      }
      suffix = suffix.empty() ? ancestor.filename() : ancestor.filename() / suffix;
      ancestor = ancestor.parent_path();
    }
    const auto directory = suffix.empty() ? folder : folder / suffix;
    path = directory / path.filename();
    main.destination = path;
    add(std::move(main));
    for (auto& item : members) {
      const auto target = (directory / item.destination).lexically_normal();
      if (item.destination.empty() || !Below(target, folder)) {
        item.destination = folder / ("unavailable-" + std::to_string(result_.plan.files.size()));
        Problem(item, Status::Unsupported, "Cannot preserve an absolute or external dependency within its source folder.");
      } else item.destination = target;
      add(std::move(item));
    }
    for (const auto& dir : extra.directories) {
      const auto target = (directory / dir).lexically_normal();
      if (!Portable(dir) || !Below(target, folder) || files_.contains(Fold(Generic(target)))) {
        result_.plan.diagnostics.push_back(pointer + ": unsupported companion directory.");
        continue;
      }
      result_.directories.push_back(target);
      if (!root_.empty() && (!detail::IsLocalReviewPath(root_ / target) || !fs::is_directory(root_ / target)))
        result_.plan.diagnostics.push_back("Missing directory " + Generic(target));
    }
  }

public:
  Prepared prepare(const fs::path& projectFile, bool media, std::stop_token stop, bool offline,
                   std::optional<ContentFingerprint> expected = {}) {
    auto& plan = result_.plan;
    stop_ = stop;
    checkModelImportCancellation(stop);
    plan.includeMedia = media;
    plan.projectPath = fs::absolute(projectFile).lexically_normal();
    if (offline) root_ = plan.projectPath.parent_path();
    if (!detail::IsLocalReviewPath(plan.projectPath) || !fs::is_regular_file(nativeFilePath(plan.projectPath)))
      throw std::invalid_argument("Choose a saved local review project without links or redirection.");
    auto project = LoadReviewProject(plan.projectPath, &plan.projectFingerprint);
    if (expected && plan.projectFingerprint != *expected)
      throw std::runtime_error("The saved project changed on disk. Reopen it before collecting.");
    add({"/", "project", plan.projectPath, kProject, true, true, plan.projectFingerprint});
    CheckReferences(project, plan);

    for (size_t i = 0; i < project.sources.size(); ++i) {
      auto& source = project.sources[i];
      owner(source.path, "/sources/" + std::to_string(i), "sources/" + std::to_string(i),
            source.kind == ReviewProjectSourceKind::PrimaryGltf ? "gltf" : "bim",
            source.fingerprint, source.dependencies);
    }
    for (size_t i = 0; i < project.sceneObjects.assets.size(); ++i) {
      auto& asset = project.sceneObjects.assets[i];
      owner(asset.path, "/sceneObjects/assets/" + std::to_string(i), "assets/" + std::to_string(i),
            AssetKind(asset.kind), asset.fingerprint, asset.dependencies);
    }
    for (size_t i = 0; i < project.annotationPaths.size(); ++i)
      owner(project.annotationPaths[i], "/annotationPaths/" + std::to_string(i),
            "annotations/" + std::to_string(i), "annotation");

    if (plan.diagnostics.empty()) {
      result_.bytes = detail::EncodeCollectedProject(project, plan.projectVersion);
      result_.published = FingerprintContent(
          {reinterpret_cast<const unsigned char*>(result_.bytes.data()), result_.bytes.size()}, stop);
      if (result_.published.byteSize > std::numeric_limits<uint64_t>::max() - plan.totalBytes)
        throw std::overflow_error("The handoff byte count exceeds the supported range.");
      plan.totalBytes += result_.published.byteSize;
      if (offline && plan.projectFingerprint != result_.published)
        plan.diagnostics.emplace_back("Collected project differs from the canonical relative-path manifest.");
    }
    plan.ready = plan.diagnostics.empty();
    plan.complete = plan.ready && std::ranges::all_of(plan.files, &File::included);
    return std::move(result_);
  }
};

Json Digest(const ContentFingerprint& fp) {
  return {{"sha256", fp.digest}, {"byteSize", fp.byteSize}};
}

Json Receipt(const Prepared& prepared) {
  const auto& plan = prepared.plan;
  Json files = Json::array(), omissions = Json::array();
  for (const auto& file : plan.files) {
    // Omitted recordings retain their declared revision even when the
    // original is offline. No original machine paths enter the receipt.
    const auto& fingerprint = file.kind == "project" ? prepared.published :
        file.included ? file.fingerprint.value() : file.expected.value();
    files.push_back({{"pointer", file.pointer}, {"kind", file.kind},
                     {"destination", Generic(file.destination)}, {"included", file.included},
                     {"required", file.required}, {"fingerprint", Digest(fingerprint)}});
    if (!file.included)
      omissions.push_back({{"pointer", file.pointer}, {"reason", "Recorded media excluded by the reviewer."}});
  }
  return {{"schema", "container.review-handoff"}, {"version", 1}, {"project", kProject},
          {"projectVersion", plan.projectVersion}, {"includeMedia", plan.includeMedia},
          {"complete", plan.complete}, {"totalBytes", plan.totalBytes},
          {"files", std::move(files)}, {"omissions", std::move(omissions)}};
}

constexpr bounded_json::Limits kReceiptLimits{128 * 1024 * 1024, 12, 128 * 1024 * 1024};

class StagingDirectory {
public:
  explicit StagingDirectory(const fs::path& parent) {
    std::random_device random;
    for (int attempt = 0; attempt < 16; ++attempt) {
      auto candidate = parent / (".collecting-" + std::to_string(random()) + "-" + std::to_string(random()));
      if (fs::create_directory(nativeFilePath(candidate))) {
        path_.swap(candidate);
        return;
      }
    }
    throw std::runtime_error("Cannot reserve a private staging directory.");
  }
  StagingDirectory(const StagingDirectory&) = delete;
  StagingDirectory& operator=(const StagingDirectory&) = delete;
  ~StagingDirectory() {
    if (!path_.empty()) {
      std::error_code ec;
      fs::remove_all(nativeFilePath(path_), ec);
    }
  }
  const fs::path& path() const { return path_; }
  void publish(const fs::path& destination) {
    const auto result = publication::publish(path_, destination, publication::Kind::Directory,
        publication::Mode::CreateNew, publication::Staging::Consume, publication::Durability::Visible);
    if (!result.published()) throw std::system_error(result.error, "Cannot publish the handoff folder");
    path_.clear();
  }

private:
  fs::path path_;
};

void Copy(const File& file, const fs::path& staging, std::stop_token stop, uint64_t& copied,
          uint64_t total, const ReviewHandoffProgress& progress) {
  checkModelImportCancellation(stop);
  const auto target = staging / file.destination;
  if (!Below(target, staging) || !detail::IsLocalReviewPath(target) || !detail::IsLocalReviewPath(file.original))
    throw std::runtime_error("Cannot copy a redirected handoff file.");
  fs::create_directories(nativeFilePath(target.parent_path()));
  if (fs::exists(nativeFilePath(target))) throw std::runtime_error("Handoff filename collision.");
  std::ofstream out;
  out.exceptions(std::ios::badbit | std::ios::failbit);
  out.open(nativeFilePath(target), std::ios::binary);
  const auto fingerprint = FingerprintFileWhileReading(file.original, [&](std::istream& input) {
    std::array<char, 65536> block;
    while (input) {
      checkModelImportCancellation(stop);
      input.read(block.data(), block.size());
      const auto count = input.gcount();
      if (!count) break;
      if (static_cast<uint64_t>(count) > total - copied)
        throw std::runtime_error("Input grew during collection.");
      out.write(block.data(), count);
      copied += static_cast<uint64_t>(count);
      if (progress) progress(copied, total);
    }
  }, stop);
  out.close();
  if (fingerprint != file.fingerprint)
    throw std::runtime_error("Input changed during copy: " + Generic(file.original));
}

} // namespace

const char* ReviewHandoffStatusName(Status status) {
  switch (status) {
    case Status::Ready: return "ready";
    case Status::Missing: return "missing";
    case Status::Changed: return "changed";
    case Status::Unreadable: return "unreadable";
    case Status::Unsupported: return "unsupported";
    case Status::Unresolved: return "unresolved";
  }
  throw std::invalid_argument("Unknown review dependency state.");
}

ReviewHandoffPlan PreviewReviewHandoff(const fs::path& project, bool includeMedia, std::stop_token stop,
                                      std::optional<ContentFingerprint> expected) {
  return Planner{}.prepare(project, includeMedia, stop, false, expected).plan;
}

ReviewHandoffVerification VerifyReviewHandoff(const fs::path& directory, std::stop_token stop) {
  ReviewHandoffVerification report;
  try {
    checkModelImportCancellation(stop);
    const auto root = fs::absolute(directory).lexically_normal();
    const auto manifest = root / kReceipt;
    if (!detail::IsLocalReviewPath(manifest) || !fs::is_regular_file(nativeFilePath(manifest)))
      throw std::invalid_argument("Missing or redirected handoff.json.");
    const auto limits = bounded_json::forLaunch(kReceiptLimits);
    const auto actual = bounded_json::parse(bounded_json::readFile(nativeFilePath(manifest), limits), limits);
    if (actual.at("schema") != "container.review-handoff" || actual.at("version") != 1 ||
        actual.at("project") != kProject || !actual.at("files").is_array())
      throw std::invalid_argument("Unsupported handoff receipt.");

    // Reconstruct the dependency closure from the relocated document. Never
    // open receipt-provided paths or trust a self-reported list of hashes.
    auto prepared = Planner{}.prepare(root / kProject, actual.at("includeMedia").get<bool>(), stop, true);
    report.diagnostics = std::move(prepared.plan.diagnostics);
    if (!prepared.plan.ready) return report;
    const auto expected = Receipt(prepared);
    const auto& rows = actual.at("files");
    const auto& rebuilt = expected.at("files");
    if (rows.size() != rebuilt.size())
      report.diagnostics.emplace_back("The receipt has a different number of files from the review.");
    for (size_t i = 0; i < std::min(rows.size(), rebuilt.size()); ++i) {
      if (rows[i] != rebuilt[i])
        report.diagnostics.push_back("Changed file or receipt entry: " + Generic(prepared.plan.files[i].destination));
    }
    if (report.diagnostics.empty() && actual != expected)
      report.diagnostics.emplace_back("Handoff metadata, byte count or omissions do not match.");
    report.totalBytes = prepared.plan.totalBytes;
    report.valid = report.diagnostics.empty();
    report.complete = report.valid && prepared.plan.complete;
  } catch (const ModelImportCancelled&) {
    throw;
  } catch (const std::exception& e) {
    report.diagnostics.emplace_back(e.what());
  }
  return report;
}

fs::path CollectReviewHandoff(const ReviewHandoffPlan& preview, const fs::path& destination,
                             std::stop_token stop, const ReviewHandoffProgress& progress) {
  checkModelImportCancellation(stop);
  if (!preview.ready) throw std::invalid_argument("Resolve the preview diagnostics before collecting.");
  auto target = fs::absolute(destination).lexically_normal();
  if (!target.has_filename()) target = target.parent_path();
  if (!Portable(target.filename())) throw std::invalid_argument("Choose a new folder name.");
  const auto parent = target.parent_path();
  if (!detail::IsLocalReviewPath(target) || !fs::is_directory(nativeFilePath(parent)) ||
      fs::exists(fs::symlink_status(nativeFilePath(target))))
    throw std::invalid_argument("Choose a new folder under an existing local directory.");

  // Derive every destination again. A caller cannot turn a mutable preview
  // into permission to copy arbitrary paths or change the media policy.
  const auto prepared = Planner{}.prepare(preview.projectPath, preview.includeMedia, stop, false,
                                          preview.projectFingerprint);
  if (prepared.plan != preview)
    throw std::runtime_error("The saved project or its dependencies changed. Preview the files again.");
  const auto receipt = Receipt(prepared).dump() + '\n';
  bounded_json::checkSize(receipt.size(), bounded_json::forLaunch(kReceiptLimits).bytes);
  const auto space = fs::space(nativeFilePath(parent));
  if (space.available < preview.totalBytes || space.available - preview.totalBytes < receipt.size())
    throw std::runtime_error("Insufficient free space for the handoff.");

  StagingDirectory staging(parent);
  for (const auto& dir : prepared.directories) fs::create_directories(nativeFilePath(staging.path() / dir));
  uint64_t copied{};
  if (progress) progress(0, preview.totalBytes);
  for (const auto& file : prepared.plan.files)
    if (file.included && file.kind != "project")
      Copy(file, staging.path(), stop, copied, preview.totalBytes, progress);
  checkModelImportCancellation(stop);
  writeFileAtomically(staging.path() / kProject, prepared.bytes, AtomicFilePublication::CreateNew);
  if (progress) progress(copied + prepared.published.byteSize, preview.totalBytes);
  checkModelImportCancellation(stop);
  writeFileAtomically(staging.path() / kReceipt, receipt, AtomicFilePublication::CreateNew);
  const auto verification = VerifyReviewHandoff(staging.path(), stop);
  if (!verification.valid)
    throw std::runtime_error("Verification failed: " + verification.diagnostics.front());
  // Also catch a source replaced after it was already copied, including an
  // attached BCF file for which the project itself has no stored digest.
  if (PreviewReviewHandoff(preview.projectPath, preview.includeMedia, stop, preview.projectFingerprint) != preview)
    throw std::runtime_error("An input changed during collection. Preview the files again.");
  const auto output = target / kProject;
  checkModelImportCancellation(stop);
  staging.publish(target);
  return output;
}

} // namespace container::util
