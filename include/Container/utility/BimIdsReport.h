#pragma once

#include "Container/utility/BimIdsValidation.h"

namespace container::util::ids {

struct ValidationRun {
  std::filesystem::path modelPath;
  std::filesystem::path idsPath;
  ContentFingerprint modelFingerprint;
  ContentFingerprint idsFingerprint;
  std::string ifcVersion;
  Report report;
};

[[nodiscard]] ValidationRun ValidateFiles(
    const std::filesystem::path& modelPath, const std::filesystem::path& idsPath,
    std::optional<ContentFingerprint> expectedModel = {}, std::stop_token stop = {});

[[nodiscard]] std::string_view OutcomeCode(Outcome outcome) noexcept;
[[nodiscard]] std::string RequirementIdentifier(const SpecificationResult&, size_t index);
[[nodiscard]] std::string SerializeReport(const ValidationRun&);
void WriteReport(const std::filesystem::path& path, const ValidationRun&);

} // namespace container::util::ids
