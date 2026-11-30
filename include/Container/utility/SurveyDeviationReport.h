#pragma once

#include "Container/utility/SurveyDeviation.h"

#include <string_view>

namespace container::util {

void SaveSurveyDeviationReport(const std::filesystem::path& path, const SurveyCloud& cloud,
    const SurveyRegistration& registration, std::string_view targetSourceKey,
    const SurveyDeviationResult& result, std::optional<uint32_t> inspectedSample = std::nullopt,
    std::stop_token stop = {});

} // namespace container::util
