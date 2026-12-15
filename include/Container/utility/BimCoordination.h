#pragma once

#include "Container/utility/ContentFingerprint.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace container::util {

// sourceId is local to one revision (e.g. STEP #42). Only a GlobalId that
// identifies a single product within sourceKey can be matched across revisions.
struct BimCoordinationOccurrence {
  std::string sourceKey, sourceId, guid;
  bool operator==(const BimCoordinationOccurrence&) const = default;
};

struct BimCoordinationGroup {
  std::string category; // Exactly one of category or explicit members.
  std::vector<BimCoordinationOccurrence> members;
  std::vector<std::string> sourceKeys;
  bool operator==(const BimCoordinationGroup&) const = default;
};

struct BimCoordinationDefinition {
  BimCoordinationGroup first, second;
  std::optional<double> minimumClearanceMeters; // Absent for positive-volume hard clashes.
  double toleranceMeters{};
  bool operator==(const BimCoordinationDefinition&) const = default;
};

struct BimCoordinationProduct {
  BimCoordinationOccurrence occurrence;
  std::string category;
};

struct BimCoordinationSource {
  std::string sourceKey;
  ContentFingerprint fingerprint;
  std::string placementRevision;
  bool operator==(const BimCoordinationSource&) const = default;
};

struct BimCoordinationPair {
  BimCoordinationOccurrence first, second;
  bool operator==(const BimCoordinationPair&) const = default;
};

struct BimCoordinationHit {
  BimCoordinationPair pair;
  double volume{}; // Cubic metres
  std::optional<double> clearanceMeters;
  std::string relation;
  std::array<double, 3> position{}, firstPoint{}, secondPoint{}; // Renderer coordinates
  bool operator==(const BimCoordinationHit&) const = default;
};

struct BimCoordinationRun {
  uint64_t revision{};
  BimCoordinationDefinition definition;
  std::vector<BimCoordinationSource> sources;
  std::vector<BimCoordinationOccurrence> first, second; // Resolved members in this revision
  std::vector<BimCoordinationHit> hits;
  std::vector<BimCoordinationOccurrence> skipped;
  std::vector<BimCoordinationPair> failedPairs;
  std::vector<std::string> diagnostics;
  size_t checkedPairs{}; // Narrow phase. Successful broad-phase exclusions also count as coverage.
  bool cancelled{}, limited{}, failed{};
  bool operator==(const BimCoordinationRun&) const = default;
};

enum class BimCoordinationLifecycle { New, Persistent, Resolved, NotRechecked };
enum class BimCoordinationDisposition { Open, InReview, Accepted, Rejected };

struct BimCoordinationEvidence {
  uint64_t revision{};
  BimCoordinationHit hit;
  std::array<BimCoordinationSource, 2> sources; // Ordered as hit.pair
  bool operator==(const BimCoordinationEvidence&) const = default;
};

struct BimCoordinationReview {
  BimCoordinationDisposition disposition{};
  std::string note;
  BimCoordinationEvidence evidence;
  bool operator==(const BimCoordinationReview&) const = default;
};

struct BimCoordinationFinding {
  // Missing/cancelled runs retain the last positive observation in before.
  std::optional<BimCoordinationEvidence> before, current;
  BimCoordinationLifecycle lifecycle{};
  uint64_t lastResolvedRevision{};
  std::vector<BimCoordinationReview> reviews;
  bool needsReview{};
  std::string topicGuid;
  bool operator==(const BimCoordinationFinding&) const = default;
  [[nodiscard]] const BimCoordinationPair& pair() const;
  [[nodiscard]] BimCoordinationDisposition disposition() const;
};

struct BimCoordinationCheck {
  std::string id, name;
  BimCoordinationDefinition definition;
  std::optional<BimCoordinationRun> latest;
  // Retained separately only while latest is incomplete.
  std::optional<BimCoordinationRun> lastComplete;
  std::vector<BimCoordinationFinding> findings;
  bool operator==(const BimCoordinationCheck&) const = default;
};

[[nodiscard]] const char* BimCoordinationLifecycleName(BimCoordinationLifecycle);
[[nodiscard]] const char* BimCoordinationDispositionName(BimCoordinationDisposition);
[[nodiscard]] bool SameBimCoordinationPair(const BimCoordinationPair&, const BimCoordinationPair&);
[[nodiscard]] const BimCoordinationFinding* FindBimCoordinationFinding(
    const BimCoordinationCheck&, const BimCoordinationPair&);
[[nodiscard]] bool BimCoordinationRunComplete(const BimCoordinationRun&);
[[nodiscard]] const BimCoordinationRun* LastCompleteBimCoordinationRun(const BimCoordinationCheck&);
void ValidateBimCoordinationChecks(std::span<const BimCoordinationCheck>);

// The returned reference is invalidated by subsequent changes to the collection.
BimCoordinationCheck& CreateBimCoordinationCheck(std::vector<BimCoordinationCheck>&, std::string name,
                                                BimCoordinationDefinition definition);
void RenameBimCoordinationCheck(BimCoordinationCheck&, std::string name);
BimCoordinationCheck& DuplicateBimCoordinationCheck(std::vector<BimCoordinationCheck>&, std::string_view id,
                                                   std::string name);
void DeleteBimCoordinationCheck(std::vector<BimCoordinationCheck>&, std::string_view id);

// Supply one row per product, with all available source fingerprints already in run.sources.
// Both groups use the same source-wide uniqueness test, including products outside the category.
void ResolveBimCoordinationGroups(const BimCoordinationDefinition&, std::span<const BimCoordinationProduct>,
                                  BimCoordinationRun&);
// Assigns the next revision and atomically updates the comparison and last-complete baseline.
void RecordBimCoordinationRun(BimCoordinationCheck&, BimCoordinationRun);
void ReviewBimCoordinationFinding(BimCoordinationFinding&, BimCoordinationDisposition, std::string note);

} // namespace container::util
