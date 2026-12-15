#include "Container/utility/BimCoordination.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <utility>

namespace container::util {
namespace {

using Check = BimCoordinationCheck;
using Definition = BimCoordinationDefinition;
using Group = BimCoordinationGroup;
using Run = BimCoordinationRun;
using Source = BimCoordinationSource;
using Occurrence = BimCoordinationOccurrence;
using Pair = BimCoordinationPair;
using Hit = BimCoordinationHit;
using Finding = BimCoordinationFinding;
using Evidence = BimCoordinationEvidence;
using Disposition = BimCoordinationDisposition;
using Lifecycle = BimCoordinationLifecycle;
using Key = std::pair<std::string_view, std::string_view>;
using PairKey = std::pair<Key, Key>;
using Sources = std::map<std::string_view, const Source*>;

Key Id(const Occurrence& ref) { return {ref.sourceKey, ref.guid}; }
PairKey Id(const Pair& pair) {
  const Key a = Id(pair.first), b = Id(pair.second);
  return a < b ? PairKey{a, b} : PairKey{b, a};
}

Hit Canonical(Hit hit) {
  if (Id(hit.pair.second) < Id(hit.pair.first)) {
    std::swap(hit.pair.first, hit.pair.second);
    std::swap(hit.firstPoint, hit.secondPoint);
  }
  return hit;
}

void Require(bool condition, const char* message) {
  if (!condition) throw std::invalid_argument(std::string("BIM coordination: ") + message);
}

bool Text(std::string_view value) {
  return value.find_first_not_of(' ') != std::string_view::npos &&
      std::ranges::none_of(value, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
}

void ValidateNote(std::string_view note) {
  Require(std::ranges::none_of(note, [](unsigned char ch) {
    return ch == 0x7f || (ch < 0x20 && ch != '\n' && ch != '\r' && ch != '\t');
  }), "invalid review note");
}

constexpr std::string_view kHex = "0123456789abcdef";

bool Digest(std::string_view value) {
  return value.size() == 64 && value.find_first_not_of(kHex) == std::string_view::npos;
}

bool TopicGuid(std::string_view value) {
  if (value.size() != 36) return false;
  for (size_t i = 0; i < value.size(); ++i) {
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? value[i] != '-' : kHex.find(value[i]) == std::string_view::npos) return false;
  }
  return true;
}

void ValidateSource(const Source& source) {
  Require(Text(source.sourceKey) && source.fingerprint.byteSize && Digest(source.fingerprint.digest) &&
          Digest(source.placementRevision), "invalid source fingerprint or placement revision");
}

Sources IndexSources(std::span<const Source> sources) {
  Sources index;
  for (const auto& source : sources) {
    ValidateSource(source);
    Require(index.emplace(source.sourceKey, &source).second, "duplicate source key");
  }
  return index;
}

bool Identified(const Occurrence& ref) {
  return Text(ref.sourceKey) && Text(ref.sourceId) && Text(ref.guid);
}

struct Scope {
  std::set<std::string_view> sources;
  std::set<Key> members;

  explicit Scope(const Group& group) {
    Require(group.members.empty() ? Text(group.category) && !group.sourceKeys.empty() : group.category.empty(),
            "select a category and its sources or a set of occurrences");
    for (const auto& key : group.sourceKeys)
      Require(Text(key) && sources.insert(key).second, "invalid or duplicate group source");
    for (const auto& ref : group.members) {
      Require(Identified(ref) && members.insert(Id(ref)).second, "invalid or ambiguous group member");
      if (group.sourceKeys.empty()) sources.insert(ref.sourceKey);
      else Require(sources.contains(ref.sourceKey), "group member outside source scope");
    }
  }
};

void ValidateDefinition(const Definition& definition) {
  (void)Scope(definition.first);
  (void)Scope(definition.second);
  const auto threshold = definition.minimumClearanceMeters;
  const double tolerance = definition.toleranceMeters;
  Require(threshold ? std::isfinite(*threshold) && *threshold > 0 && tolerance >= 0 && tolerance < *threshold
                    : tolerance == 0, "invalid clearance threshold or tolerance in metres");
}

bool Equivalent(const Group& a, const Group& b) {
  if (a.category != b.category) return false;
  const Scope first(a), second(b);
  return first.sources == second.sources && first.members == second.members;
}

bool Compatible(const Definition& a, const Definition& b) {
  return a == b || (a.minimumClearanceMeters == b.minimumClearanceMeters &&
      a.toleranceMeters == b.toleranceMeters &&
      ((Equivalent(a.first, b.first) && Equivalent(a.second, b.second)) ||
       (Equivalent(a.first, b.second) && Equivalent(a.second, b.first))));
}

void ValidateHit(const Hit& hit, const Definition& definition) {
  const auto finite = [](double value) { return std::isfinite(value); };
  Require(Identified(hit.pair.first) && Identified(hit.pair.second) && Id(hit.pair.first) != Id(hit.pair.second) &&
          finite(hit.volume) && hit.volume >= 0 && std::ranges::all_of(hit.position, finite) &&
          std::ranges::all_of(hit.firstPoint, finite) && std::ranges::all_of(hit.secondPoint, finite),
          "invalid finding identity, volume or position");
  if (!definition.minimumClearanceMeters) {
    Require(hit.volume > 0 && !hit.clearanceMeters && hit.relation.empty(), "invalid hard clash");
    return;
  }
  Require(hit.clearanceMeters && *hit.clearanceMeters >= 0 &&
          *hit.clearanceMeters < *definition.minimumClearanceMeters, "invalid clearance distance");
  const auto relation = hit.volume > 0 ? "Penetration" : *hit.clearanceMeters > 0 ? "Gap" : "Contact";
  Require(hit.relation == relation && (hit.volume == 0 || *hit.clearanceMeters == 0),
          "invalid clearance relation");
}

// The detector's checkedPairs counts narrow-phase calls only. Its complete
// sweep also proves non-overlap for pairs excluded by bounds. Reconstruct
// coverage from the two resolved scopes and exceptions, never an A x B table.
struct Coverage {
  struct Member { std::string_view local; unsigned groups; };
  Sources sources;
  std::map<Key, Member> members;
  std::set<Key> skipped;
  std::set<PairKey> failures;
  std::map<PairKey, const Hit*> hits;
  bool interrupted{};

  explicit Coverage(const Run& run) : sources(IndexSources(run.sources)),
      interrupted(run.cancelled || run.failed || run.limited) {
    Require(run.revision > 0 && run.checkedPairs >= run.hits.size(), "invalid revision or pair counts");
    Require((!run.cancelled && !run.failed) || run.hits.empty(), "aborted run contains findings");
    for (const auto& text : run.diagnostics) Require(Text(text), "invalid diagnostic");
    std::set<Key> localIds;
    const auto add = [&](const Group& group, const auto& refs, unsigned bit) {
      const Scope scope(group);
      if (!interrupted && run.diagnostics.empty()) {
        Require(!refs.empty() && (scope.members.empty() || scope.members.size() == refs.size()),
                "missing group members without a diagnostic");
        for (const auto& key : scope.sources)
          Require(sources.contains(key), "missing group source without a diagnostic");
      }
      for (const auto& ref : refs) {
        Require(Identified(ref) && sources.contains(ref.sourceKey) && scope.sources.contains(ref.sourceKey) &&
            (scope.members.empty() || scope.members.contains(Id(ref))), "unverified or out-of-scope occurrence");
        auto& member = members[Id(ref)];
        Require(!(member.groups & bit) && (!member.groups || member.local == ref.sourceId),
                "duplicate or ambiguous resolved occurrence");
        Require(member.groups || localIds.emplace(ref.sourceKey, ref.sourceId).second,
                "multiple products share one local occurrence");
        member.local = ref.sourceId;
        member.groups |= bit;
      }
    };
    add(run.definition.first, run.first, 1);
    add(run.definition.second, run.second, 2);
    for (const auto& ref : run.skipped)
      Require(exact(ref) && skipped.insert(Id(ref)).second, "invalid skipped occurrence");
    for (const auto& pair : run.failedPairs)
      Require(exact(pair.first) && exact(pair.second) && eligible(Id(pair)) &&
              failures.insert(Id(pair)).second, "invalid failed pair");
    for (const auto& hit : run.hits) {
      ValidateHit(hit, run.definition);
      const PairKey pair = Id(hit.pair);
      Require(exact(hit.pair.first) && exact(hit.pair.second) && eligible(pair) && !failures.contains(pair) &&
              hits.emplace(pair, &hit).second, "duplicate or uncovered finding");
    }
  }

  bool exact(const Occurrence& ref) const {
    const auto found = members.find(Id(ref));
    return found != members.end() && found->second.local == ref.sourceId;
  }

  bool eligible(const PairKey& key) const {
    const auto a = members.find(key.first), b = members.find(key.second);
    return key.first != key.second && a != members.end() && b != members.end() &&
        (a->second.groups | b->second.groups) == 3 && !skipped.contains(key.first) && !skipped.contains(key.second);
  }

  bool tested(const PairKey& key) const {
    return !interrupted && eligible(key) && !failures.contains(key);
  }

  Evidence evidence(const Hit& hit, uint64_t revision) const {
    const auto key = Id(hit.pair);
    return {revision, Canonical(hit), {*sources.at(key.first.first), *sources.at(key.second.first)}};
  }
};

// Category scopes are evaluated anew on each revision. Report dropped members
// even if no clash had previously been found for them. A group reversal and a
// different local STEP number do not constitute a deletion.
void CompareScope(Run& run, const Coverage& coverage, const Run& prior) {
  const bool reversed = !Equivalent(run.definition.first, prior.definition.first);
  const auto compare = [&](const Group& group, const auto& refs, unsigned bit) {
    if (group.category.empty()) return; // Explicit sets are checked during resolution.
    for (const auto& ref : refs) {
      if (!coverage.sources.contains(ref.sourceKey)) continue;
      const auto match = coverage.members.find(Id(ref));
      if (match == coverage.members.end() || !(match->second.groups & bit))
        run.diagnostics.push_back("No longer in " + group.category + ": " + ref.sourceKey + " / " + ref.guid);
    }
  };
  compare(prior.definition.first, prior.first, reversed ? 2 : 1);
  compare(prior.definition.second, prior.second, reversed ? 1 : 2);
}

Lifecycle Classification(const Finding& finding, const Coverage& coverage) {
  if (!finding.current)
    return coverage.tested(Id(finding.pair())) ? Lifecycle::Resolved : Lifecycle::NotRechecked;
  return finding.before && finding.before->revision > finding.lastResolvedRevision
      ? Lifecycle::Persistent : Lifecycle::New;
}

bool NeedsReview(const Finding& finding) {
  if (finding.reviews.empty()) return false;
  const auto& checked = finding.reviews.back().evidence;
  const auto& observed = finding.current ? *finding.current : finding.before.value();
  return (checked.revision < finding.lastResolvedRevision && finding.lastResolvedRevision < observed.revision) ||
      checked.sources != observed.sources || checked.hit != observed.hit;
}

void ValidateFinding(const Finding& finding, const Coverage& coverage, const Run& run) {
  Require(finding.before || finding.current, "finding without evidence");
  const auto key = Id(finding.pair());
  const auto validate = [&](const Evidence& evidence) {
    const auto& pair = evidence.hit.pair;
    ValidateHit(evidence.hit, run.definition);
    Require(evidence.revision && evidence.revision <= run.revision &&
            Id(pair.first) == key.first && Id(pair.second) == key.second &&
            evidence.sources[0].sourceKey == pair.first.sourceKey &&
            evidence.sources[1].sourceKey == pair.second.sourceKey, "invalid evidence revision or source");
    for (const auto& source : evidence.sources) ValidateSource(source);
    if (pair.first.sourceKey == pair.second.sourceKey)
      Require(evidence.sources[0] == evidence.sources[1], "conflicting revisions for one source");
  };
  if (finding.before) {
    validate(*finding.before);
    Require(finding.before->revision < run.revision, "invalid previous observation");
  }
  if (finding.current) {
    const auto hit = coverage.hits.find(key);
    Require(hit != coverage.hits.end() && *finding.current == coverage.evidence(*hit->second, run.revision),
            "current finding does not match detector output");
  } else {
    Require(!coverage.hits.contains(key), "missing current observation");
  }
  Require(finding.lifecycle == Classification(finding, coverage), "inconsistent finding classification");
  if (finding.lifecycle == Lifecycle::Resolved)
    Require(finding.lastResolvedRevision == run.revision, "missing resolution revision");
  else Require(finding.lastResolvedRevision < run.revision, "invalid resolution revision");
  Require(!finding.lastResolvedRevision || (finding.before && finding.lastResolvedRevision != finding.before->revision),
          "contradictory resolution and observation");
  uint64_t previous{};
  for (const auto& review : finding.reviews) {
    (void)BimCoordinationDispositionName(review.disposition);
    ValidateNote(review.note);
    validate(review.evidence);
    const auto revision = review.evidence.revision;
    Require(previous <= revision && revision != finding.lastResolvedRevision &&
            (revision == run.revision ? finding.current && review.evidence == *finding.current :
              finding.before && (revision < finding.before->revision || review.evidence == *finding.before)),
            "review refers to invalid evidence");
    previous = revision;
  }
  Require(finding.needsReview == NeedsReview(finding), "inconsistent review flag");
}

} // namespace

const char* BimCoordinationLifecycleName(Lifecycle lifecycle) {
  switch (lifecycle) {
    case Lifecycle::New: return "New";
    case Lifecycle::Persistent: return "Persistent";
    case Lifecycle::Resolved: return "Resolved";
    case Lifecycle::NotRechecked: return "Not rechecked";
  }
  throw std::invalid_argument("Unknown coordination lifecycle.");
}

const char* BimCoordinationDispositionName(Disposition disposition) {
  switch (disposition) {
    case Disposition::Open: return "Open";
    case Disposition::InReview: return "In review";
    case Disposition::Accepted: return "Accepted";
    case Disposition::Rejected: return "Rejected";
  }
  throw std::invalid_argument("Unknown coordination disposition.");
}

const Pair& Finding::pair() const {
  return current ? current->hit.pair : before.value().hit.pair;
}

Disposition Finding::disposition() const {
  return reviews.empty() ? Disposition::Open : reviews.back().disposition;
}

bool SameBimCoordinationPair(const Pair& a, const Pair& b) { return Id(a) == Id(b); }

const Finding* FindBimCoordinationFinding(const Check& check, const Pair& pair) {
  const auto found = std::ranges::find(check.findings, Id(pair), [](const auto& row) { return Id(row.pair()); });
  return found == check.findings.end() ? nullptr : &*found;
}

bool BimCoordinationRunComplete(const Run& run) {
  return !run.cancelled && !run.failed && !run.limited && !run.first.empty() && !run.second.empty() &&
      run.skipped.empty() && run.failedPairs.empty() && run.diagnostics.empty();
}

const Run* LastCompleteBimCoordinationRun(const Check& check) {
  if (check.latest && BimCoordinationRunComplete(*check.latest)) return &*check.latest;
  return check.lastComplete ? &*check.lastComplete : nullptr;
}

void ValidateBimCoordinationChecks(std::span<const Check> checks) {
  std::set<std::string_view> ids, topics;
  for (const auto& check : checks) {
    Require(Text(check.id) && ids.insert(check.id).second && Text(check.name), "invalid check or duplicate ID");
    ValidateDefinition(check.definition);
    if (!check.latest) {
      Require(!check.lastComplete && check.findings.empty(), "missing latest check run");
      continue;
    }
    const auto& run = *check.latest;
    Require(Compatible(run.definition, check.definition), "latest run uses a different check definition");
    const Coverage coverage(run);
    if (check.lastComplete) {
      const auto& baseline = *check.lastComplete;
      Require(!BimCoordinationRunComplete(run) && BimCoordinationRunComplete(baseline) &&
              baseline.revision < run.revision && Compatible(baseline.definition, check.definition),
              "inconsistent previous complete run");
      (void)Coverage(baseline);
    }
    std::set<PairKey> pairs;
    size_t current{};
    for (const auto& finding : check.findings) {
      ValidateFinding(finding, coverage, run);
      Require(pairs.insert(Id(finding.pair())).second, "duplicate finding");
      if (!finding.topicGuid.empty())
        Require(TopicGuid(finding.topicGuid) && topics.insert(finding.topicGuid).second,
                "invalid or duplicate BCF topic link");
      if (finding.current) ++current;
    }
    Require(current == run.hits.size(), "missing findings for this run");
  }
}

Check& CreateBimCoordinationCheck(std::vector<Check>& checks, std::string name, Definition definition) {
  Require(Text(name), "enter a check name");
  ValidateDefinition(definition);
  // IDs survive rename and deletion. Reusing an old number could inadvertently
  // reconnect a brand new finding to a topic in an external BCF archive.
  std::random_device random;
  std::uniform_int_distribution<unsigned> nibble(0, 15);
  std::string id(32, '0');
  for (char& ch : id) ch = kHex[nibble(random)];
  Require(std::ranges::find(checks, id, &Check::id) == checks.end(), "duplicate generated ID");
  return checks.emplace_back(Check{std::move(id), std::move(name), std::move(definition), {}, {}, {}});
}

void RenameBimCoordinationCheck(Check& check, std::string name) {
  Require(Text(name), "enter a check name");
  check.name = std::move(name);
}

Check& DuplicateBimCoordinationCheck(std::vector<Check>& checks, std::string_view id, std::string name) {
  const auto found = std::ranges::find(checks, id, &Check::id);
  Require(found != checks.end(), "unknown check");
  return CreateBimCoordinationCheck(checks, std::move(name), found->definition);
}

void DeleteBimCoordinationCheck(std::vector<Check>& checks, std::string_view id) {
  const auto found = std::ranges::find(checks, id, &Check::id);
  Require(found != checks.end(), "unknown check");
  checks.erase(found);
}

void ResolveBimCoordinationGroups(const Definition& definition, std::span<const BimCoordinationProduct> products,
                                  Run& run) {
  ValidateDefinition(definition);
  const auto available = IndexSources(run.sources);
  std::map<Key, size_t> counts, localCounts;
  for (const auto& product : products) {
    const auto& ref = product.occurrence;
    ++counts[Id(ref)];
    ++localCounts[{ref.sourceKey, ref.sourceId}];
  }
  run.definition = definition;
  const auto resolve = [&](const Group& group, auto& resolved) {
    const Scope scope(group);
    for (const auto& source : scope.sources) {
      if (!available.contains(source))
        run.diagnostics.push_back("Source unavailable: " + std::string(source));
    }
    std::set<Key> matched;
    for (const auto& product : products) {
      const auto& ref = product.occurrence;
      if (!scope.sources.contains(ref.sourceKey) || !available.contains(ref.sourceKey)) continue;
      if (scope.members.empty() ? product.category != group.category : !scope.members.contains(Id(ref))) continue;
      if (!matched.insert(Id(ref)).second) continue;
      if (!Identified(ref) || counts.at(Id(ref)) != 1 || localCounts.at({ref.sourceKey, ref.sourceId}) != 1) {
        run.diagnostics.push_back("Missing or ambiguous GlobalId or local occurrence in " + ref.sourceKey + " for " +
                                  ref.sourceId + " " + ref.guid);
        continue;
      }
      resolved.push_back(ref);
    }
    for (const auto& ref : group.members)
      if (available.contains(ref.sourceKey) && !matched.contains(Id(ref)))
        run.diagnostics.push_back("Missing occurrence in " + ref.sourceKey + " for " + ref.guid);
    if (resolved.empty()) run.diagnostics.push_back("No verified members for " +
        (group.category.empty() ? std::string("the occurrence set") : group.category));
  };
  resolve(definition.first, run.first);
  resolve(definition.second, run.second);
}

void RecordBimCoordinationRun(Check& check, Run run) {
  Require(!check.latest || check.latest->revision < std::numeric_limits<uint64_t>::max(),
          "run revision exhausted");
  ValidateBimCoordinationChecks({&check, 1});
  if (run.definition == Definition{}) run.definition = check.definition;
  Require(Compatible(run.definition, check.definition), "use a new check for different settings");
  run.revision = check.latest ? check.latest->revision + 1 : 1;
  const Coverage coverage(run);
  if (!coverage.interrupted && check.latest)
    CompareScope(run, coverage, check.lastComplete ? *check.lastComplete : *check.latest);
  std::map<PairKey, const Finding*> pairs;
  for (const auto& prior : check.findings) pairs.emplace(Id(prior.pair()), &prior);
  for (const auto& [key, hit] : coverage.hits) pairs.try_emplace(key, nullptr);
  std::vector<Finding> findings;
  findings.reserve(pairs.size());
  for (const auto& [key, prior] : pairs) {
    auto& row = findings.emplace_back();
    if (prior) {
      row.before = prior->current ? prior->current : prior->before;
      row.reviews = prior->reviews;
      row.lastResolvedRevision = prior->lastResolvedRevision;
      row.topicGuid = prior->topicGuid;
    }
    if (const auto hit = coverage.hits.find(key); hit != coverage.hits.end())
      row.current = coverage.evidence(*hit->second, run.revision);
    row.lifecycle = Classification(row, coverage);
    if (row.lifecycle == Lifecycle::Resolved) row.lastResolvedRevision = run.revision;
    if (row.lifecycle == Lifecycle::NotRechecked && BimCoordinationRunComplete(run))
      run.diagnostics.emplace_back("One or more previous pairs are outside the current scope.");
    row.needsReview = NeedsReview(row);
  }
  if (BimCoordinationRunComplete(run)) check.lastComplete.reset();
  else if (check.latest && BimCoordinationRunComplete(*check.latest)) check.lastComplete = std::move(check.latest);
  check.latest = std::move(run);
  check.findings = std::move(findings);
}

void ReviewBimCoordinationFinding(Finding& finding, Disposition disposition, std::string note) {
  Require(finding.current.has_value(), "rerun this check before reviewing the finding");
  (void)BimCoordinationDispositionName(disposition);
  ValidateNote(note);
  finding.reviews.push_back({disposition, std::move(note), *finding.current});
  finding.needsReview = false;
}

} // namespace container::util
