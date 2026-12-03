#pragma once

#include "Container/utility/SiteReferenceFrame.h"

#include <memory>

namespace container::renderer {

struct IfcTerrainRaster;

struct IfcCameraCoverageLayer {
  util::SiteLayer layer;
  std::shared_ptr<const IfcTerrainRaster> raster;
};

} // namespace container::renderer
