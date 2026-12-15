#pragma once

#include "Container/utility/BimCoordination.h"

#include <filesystem>
#include <string>

namespace container::util {

// Exports the recorded comparison, including the input revisions and coverage
// of the last attempt. Does not require the original models to remain available.
[[nodiscard]] std::string ExportBimCoordinationJson(const BimCoordinationCheck& check);

// Publishes a new .json file without overwriting an earlier report.
void SaveBimCoordinationReport(const std::filesystem::path& path, const BimCoordinationCheck& check);

} // namespace container::util
