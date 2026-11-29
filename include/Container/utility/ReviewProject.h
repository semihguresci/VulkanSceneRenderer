#pragma once

#include "Container/utility/ContentFingerprint.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace container::util {

enum class ReviewProjectSourceKind { PrimaryGltf, BimModel };

struct ReviewProjectDependency {
  // A relative dependency path is resolved against the source file's directory.
  std::filesystem::path path;
  ContentFingerprint fingerprint;
};

struct ReviewProjectSource {
  std::string key;
  ReviewProjectSourceKind kind{ReviewProjectSourceKind::PrimaryGltf};
  // Load returns a resolved path. On save, a relative path is relative to the project folder.
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  double importScale{1.0};
  std::optional<double> metresPerSourceUnit;
  std::array<double, 3> placementTranslation{};
  // Optional active source scene and column-major root transform for glTF.
  std::optional<uint32_t> gltfScene;
  std::optional<std::array<double, 16>> placementMatrix;
  std::vector<ReviewProjectDependency> dependencies;
};

struct ReviewProjectSelection {
  std::string sourceKey;
  // Snapshot of ReviewProjectSourceRevision at the time of selection.
  ContentFingerprint fingerprint;
  std::string ifcGuid;
  std::string ifcSourceId;
  std::optional<uint32_t> gltfSourceNode;
  std::optional<uint32_t> gltfPrimitive;
  std::optional<uint32_t> gltfInstance;
  std::optional<uint32_t> gltfScene;
};

struct ReviewProject {
  std::vector<ReviewProjectSource> sources;
  std::string viewpointXml;
  std::string viewpointStateXml;
  std::optional<ReviewProjectSelection> selection;
  std::vector<std::filesystem::path> annotationPaths;
};

enum class ReviewProjectSourceStatus { Identical, Missing, Changed, Unreadable };

struct ReviewProjectSourceInspection {
  ReviewProjectSourceStatus status{ReviewProjectSourceStatus::Unreadable};
  std::filesystem::path path;
  std::optional<ContentFingerprint> fingerprint;
  std::filesystem::path problemPath;
  std::string message;
};

// Includes recorded dependencies in the selection revision, irrespective of their list order.
[[nodiscard]] ContentFingerprint ReviewProjectSourceRevision(const ReviewProjectSource &source);

// Probe the stored source or a proposed replacement without changing the project.
// The main file fingerprint is returned even when a recorded dependency fails verification.
[[nodiscard]] ReviewProjectSourceInspection InspectReviewProjectSource(
    const ReviewProjectSource &source, const std::filesystem::path &proposedPath = {},
    std::stop_token stop = {});

[[nodiscard]] ReviewProject LoadReviewProject(const std::filesystem::path &path);
void SaveReviewProject(const std::filesystem::path &path, const ReviewProject &project);

}  // namespace container::util
