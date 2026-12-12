#include <Container/geometry/DotBimLoader.h>
#include <Container/robotics/RoboticsSceneManifest.h>

int main() {
  using namespace container::robotics;
  container::geometry::dotbim::Model model;
  model.semanticProducts.push_back({.sourceId = "wall", .guid = "wall-guid", .type = "IfcWall"});
  const auto scene = buildRoboticsScene(model, {.sourceNamespace = "cpu", .metersPerRendererUnit = 1.0});
  const auto loaded = parseRoboticsScene(serializeRoboticsScene(scene));
  return loaded.entities.size() == 1 && loaded.entities.front().guid == "wall-guid" ? 0 : 1;
}
