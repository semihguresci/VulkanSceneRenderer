#pragma once

#include <filesystem>

namespace container::app {

struct AppConfig;

// Test the same headless device selection and render-target setup as a sensor job.
int writeDatasetDiagnostics(const AppConfig& config, const std::filesystem::path& report);

} // namespace container::app
