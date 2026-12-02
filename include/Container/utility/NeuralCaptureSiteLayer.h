#pragma once

#include "Container/utility/NeuralCaptureRegistration.h"

#include <span>
#include <stop_token>

namespace container::util {

// Sidecar paths refer to a local capture and revision-pinned dependencies.
[[nodiscard]] SiteLayer LoadNeuralCaptureSiteLayer(const std::filesystem::path& path,
    const SiteFrame& frame, std::stop_token stop = {});
void InspectSiteNeuralCaptureAssets(const SiteLayer& layer, std::stop_token stop = {});

[[nodiscard]] SitePoint CanonicalNeuralCapturePoint(NeuralCaptureSourceAxes axes, SitePoint point);
[[nodiscard]] NeuralCaptureTransform SiteNeuralCaptureTransform(const SiteLayer& layer);
[[nodiscard]] NeuralCaptureHeightStatus SiteNeuralCaptureHeightStatus(const SiteFrame& frame,
    const SiteLayer& layer);
[[nodiscard]] NeuralCaptureFit EvaluateSiteNeuralCapture(const SiteFrame& frame, const SiteLayer& layer);

[[nodiscard]] SiteMatrix BuildSiteNeuralCaptureTransform(const SiteFrame& frame, const SiteLayer& layer);
void RebuildSiteNeuralCaptureLayer(const SiteFrame& frame, SiteLayer& layer);
void ValidateSiteNeuralCapture(const SiteFrame& frame, const SiteLayer& layer);
[[nodiscard]] bool IsValidSiteNeuralCaptureExclusionRegion(const SiteNeuralCaptureExclusionRegion& region);
void ValidateSiteNeuralCaptureExclusionRegions(std::span<const SiteNeuralCaptureExclusionRegion> regions);

} // namespace container::util
