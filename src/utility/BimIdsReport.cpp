#include "Container/utility/BimIdsReport.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/BimIdsIfcModel.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <fstream>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

namespace container::util::ids {
namespace {

using Json = nlohmann::json;

std::string ReadIdsBytes(const std::filesystem::path& path, std::stop_token stop) {
  checkModelImportCancellation(stop);
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) throw std::runtime_error("Could not open the IDS file.");
  const auto size = input.tellg();
  if (size < 0) throw std::runtime_error("Could not read the IDS file size.");
  if (size > static_cast<std::streamoff>(kMaxIdsXmlBytes))
    throw std::runtime_error("The IDS file exceeds the 4 MiB input limit.");
  std::string xml(static_cast<size_t>(size), '\0');
  input.seekg(0);
  if (!input.read(xml.data(), static_cast<std::streamsize>(xml.size())) ||
      input.peek() != std::char_traits<char>::eof() || input.bad())
    throw std::runtime_error("The IDS file changed or became unreadable while loading.");
  return xml;
}

Json SourceJson(const std::filesystem::path& path, const ContentFingerprint& fingerprint) {
  return {{"path", pathToUtf8(path)}, {"sha256", fingerprint.digest}, {"bytes", fingerprint.byteSize}};
}

} // namespace

ValidationRun ValidateFiles(const std::filesystem::path& modelPath, const std::filesystem::path& idsPath,
                            std::optional<ContentFingerprint> expectedModel, std::stop_token stop) {
  const auto idsFile = std::filesystem::absolute(idsPath).lexically_normal();
  const auto xml = ReadIdsBytes(idsFile, stop);
  const auto* bytes = reinterpret_cast<const unsigned char*>(xml.data());
  auto idsFingerprint = FingerprintContent(std::span(bytes, xml.size()), stop);
  auto model = LoadIfcModel(std::filesystem::absolute(modelPath).lexically_normal(), std::move(expectedModel), stop);
  auto report = Validate(xml, model, stop);
  return {std::move(model.path), idsFile, std::move(model.fingerprint), std::move(idsFingerprint),
          std::move(model.ifcVersion), std::move(report)};
}

std::string_view OutcomeCode(Outcome outcome) noexcept {
  switch (outcome) {
  case Outcome::Pass: return "pass";
  case Outcome::Fail: return "fail";
  case Outcome::InvalidIds: return "invalid-ids";
  case Outcome::Unsupported: return "unsupported";
  }
  return "unsupported";
}

std::string RequirementIdentifier(const SpecificationResult& spec, size_t index) {
  return spec.id + "/requirement-" + std::to_string(index + 1u);
}

std::string SerializeReport(const ValidationRun& run) {
  Json model = SourceJson(run.modelPath, run.modelFingerprint);
  model["ifcVersion"] = run.ifcVersion;
  Json report{{"schema", "container.bim-ids-validation"},
              {"version", 1},
              {"outcome", OutcomeCode(run.report.outcome)},
              {"model", std::move(model)},
              {"ids", SourceJson(run.idsPath, run.idsFingerprint)},
              {"diagnostics", Json::array()},
              {"specifications", Json::array()}};
  for (const auto& diagnostic : run.report.diagnostics) {
    report["diagnostics"].push_back({
        {"outcome", OutcomeCode(diagnostic.outcome)}, {"reason", diagnostic.reason},
        {"message", diagnostic.message}, {"line", diagnostic.line > 0 ? Json(diagnostic.line) : Json(nullptr)}});
  }
  for (const auto& spec : run.report.specifications) {
    Json specification{{"index", spec.index + 1u}, {"id", spec.id}, {"name", spec.name},
                       {"outcome", OutcomeCode(spec.outcome)}, {"applicableCount", spec.applicableCount},
                       {"findings", Json::array()}};
    for (const auto& finding : spec.findings) {
      Json element = nullptr;
      if (!finding.guid.empty() || !finding.sourceId.empty())
        element = {{"guid", finding.guid}, {"sourceId", finding.sourceId}, {"name", finding.elementName}};
      Json row{
          {"outcome", OutcomeCode(finding.outcome)}, {"facet", finding.facet}, {"reason", finding.reason},
          {"message", finding.message}, {"expected", finding.expected}, {"observed", finding.observed},
          {"element", std::move(element)},
          {"requirementId", finding.requirementIndex
              ? Json(RequirementIdentifier(spec, *finding.requirementIndex)) : Json(nullptr)}};
      if (const auto& evidence = finding.numeric) {
        const auto& measure = evidence->measure;
        auto& numeric = row["numeric"];
        numeric = {{"rawValue", evidence->rawValue}, {"dataType", evidence->dataType},
                   {"rawUnit", measure.rawUnit}, {"unitSource", measure.unitSource},
                   {"canonicalUnit", measure.canonicalUnit}, {"diagnostic", measure.diagnostic},
                   {"factor", measure.factor ? Json(*measure.factor) : Json(nullptr)},
                   {"canonicalValue", measure.canonicalValue ? Json(*measure.canonicalValue) : Json(nullptr)}};
        const auto addBound = [&](const char* key, const std::optional<NumericBound>& bound) {
          if (bound) numeric[key] = {{"value", bound->value}, {"inclusive", bound->inclusive}};
        };
        addBound("lower", evidence->lower);
        addBound("upper", evidence->upper);
      }
      specification["findings"].push_back(std::move(row));
    }
    report["specifications"].push_back(std::move(specification));
  }
  return report.dump(2) + '\n';
}

void WriteReport(const std::filesystem::path& path, const ValidationRun& run) {
  const auto output = std::filesystem::absolute(path).lexically_normal();
  for (const auto* input : {&run.modelPath, &run.idsPath}) {
    std::error_code error;
    if (output == *input || std::filesystem::equivalent(output, *input, error))
      throw std::runtime_error("Choose a report destination separate from both source files.");
  }
  writeFileAtomically(output, SerializeReport(run));
}

} // namespace container::util::ids
