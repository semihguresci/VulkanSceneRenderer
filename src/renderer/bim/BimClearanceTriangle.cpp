#include "Container/renderer/bim/BimClearanceTriangle.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>

namespace container::renderer {
namespace {

using Triangle = std::array<glm::dvec3, 3>;

double MaxAbs(glm::dvec3 value) {
  return std::max({std::abs(value.x), std::abs(value.y), std::abs(value.z)});
}

double DifferenceOfProducts(double a, double b, double c, double d) {
  const double first = a * b;
  const double second = c * d;
  const double difference = first - second;
  if (first == 0.0 || second == 0.0 ||
      std::abs(difference) > 8.0 * std::numeric_limits<double>::epsilon() *
                              std::max(std::abs(first), std::abs(second))) return difference;
  // Recover cancellation in the determinant of almost parallel directions.
  return std::fma(a, b, -second) + std::fma(-c, d, second);
}

glm::dvec3 Cross(glm::dvec3 a, glm::dvec3 b) {
  return {DifferenceOfProducts(a.y, b.z, a.z, b.y), DifferenceOfProducts(a.z, b.x, a.x, b.z),
          DifferenceOfProducts(a.x, b.y, a.y, b.x)};
}

struct Edge {
  glm::dvec3 start;
  glm::dvec3 direction;

  [[nodiscard]] glm::dvec3 at(double parameter) const { return start + parameter * direction; }
  [[nodiscard]] glm::dvec3 closest(glm::dvec3 point) const {
    const double scale = MaxAbs(direction);
    if (scale == 0.0) return start;
    const auto scaled = direction / scale;
    const double fraction = glm::dot(point - start, scaled) / (scale * glm::dot(scaled, scaled));
    return at(std::clamp(fraction, 0.0, 1.0));
  }
};

struct Face {
  std::array<Edge, 3> edges;
  glm::dvec3 normal{0.0};
  int u{}, v{};
  double orientation{};

  [[nodiscard]] double planeDistance(glm::dvec3 point) const {
    return glm::dot(point - edges.front().start, normal);
  }

  [[nodiscard]] double side(const Edge& edge, glm::dvec3 point) const {
    const auto offset = point - edge.start;
    return orientation * DifferenceOfProducts(edge.direction[u], offset[v], edge.direction[v], offset[u]);
  }

  [[nodiscard]] bool containsProjection(glm::dvec3 point) const {
    return orientation != 0.0 && std::ranges::all_of(edges, [&](const Edge& edge) { return side(edge, point) >= 0.0; });
  }
};

Face PrepareFace(const Triangle& points) {
  Face face{.edges = {Edge{points[0], points[1] - points[0]}, Edge{points[1], points[2] - points[1]},
                      Edge{points[2], points[0] - points[2]}}};
  const auto cross = Cross(face.edges[0].direction, points[2] - points[0]);
  const double scale = MaxAbs(cross);
  if (scale == 0.0) return face;
  face.normal = glm::normalize(cross / scale);
  const int xy = std::abs(cross.x) >= std::abs(cross.y) ? 0 : 1;
  const int drop = std::abs(cross[xy]) >= std::abs(cross.z) ? xy : 2;
  face.u = (drop + 1) % 3;
  face.v = (drop + 2) % 3;
  face.orientation = std::copysign(1.0, cross[drop]);
  return face;
}

std::optional<glm::dvec3> ClipCoplanarEdge(const Edge& edge, const Face& face) {
  double enter = 0.0;
  double exit = 1.0;
  for (const Edge& side : face.edges) {
    const double first = face.side(side, edge.start);
    const double last = face.side(side, edge.at(1.0));
    if (first < 0.0 && last < 0.0) return std::nullopt;
    if (first < 0.0) enter = std::max(enter, first / (first - last));
    if (last < 0.0) exit = std::min(exit, first / (first - last));
    if (enter > exit) return std::nullopt;
  }
  return edge.at(enter);
}

std::optional<glm::dvec3> FindContact(const Face& source, const Face& target) {
  if (target.orientation == 0.0) return std::nullopt;
  std::array<double, 3> distances{};
  for (size_t i = 0; i < distances.size(); ++i) distances[i] = target.planeDistance(source.edges[i].start);
  const auto [minimum, maximum] = std::minmax_element(distances.begin(), distances.end());
  if (*minimum > 0.0 || *maximum < 0.0) return std::nullopt;
  for (size_t i = 0; i < distances.size(); ++i) {
    const double first = distances[i];
    const double second = distances[(i + 1) % distances.size()];
    const auto& edge = source.edges[i];
    if (first == 0.0 && second == 0.0) {
      if (const auto contact = ClipCoplanarEdge(edge, target)) return contact;
    } else if ((first <= 0.0 && second >= 0.0) || (first >= 0.0 && second <= 0.0)) {
      const auto point = edge.at(first / (first - second));
      if (target.containsProjection(point)) return point;
    }
  }
  return std::nullopt;
}

std::optional<std::pair<double, double>> ClosestEdgeInteriors(const Edge& first, const Edge& second) {
  const auto cross = Cross(first.direction, second.direction);
  const double scale = MaxAbs(cross);
  // Parallel segments are covered by their endpoint-to-edge candidates.
  if (scale == 0.0) return std::nullopt;
  const auto axis = cross / scale;
  const double denominator = scale * glm::dot(axis, axis);
  const auto offset = second.start - first.start;
  const double a = glm::dot(Cross(offset, second.direction), axis);
  const double b = glm::dot(Cross(offset, first.direction), axis);
  if (!(a >= 0.0 && a <= denominator && b >= 0.0 && b <= denominator)) return std::nullopt;
  return std::pair{a / denominator, b / denominator};
}

} // namespace

BimClearanceTriangleWitness ClosestBimClearanceTrianglePair(const Triangle& first, const Triangle& second) {
  const glm::dvec3 origin = first[0];
  Triangle localFirst, localSecond;
  double extent = 0.0;
  for (size_t i = 0; i < first.size(); ++i) {
    localFirst[i] = first[i] - origin;
    localSecond[i] = second[i] - origin;
    extent = std::max({extent, MaxAbs(localFirst[i]), MaxAbs(localSecond[i])});
  }
  int exponent = 0;
  if (extent > 0x1p200 || extent < 0x1p-200) {
    // The usual renderer range needs no rescaling. At extreme scales keep the
    // products finite with an exact binary scale factor.
    if (!std::isfinite(extent)) return {first[0], second[0], std::numeric_limits<double>::infinity()};
    std::frexp(extent, &exponent);
    for (auto* triangle : {&localFirst, &localSecond})
      for (auto& point : *triangle)
        point = {std::scalbn(point.x, -exponent), std::scalbn(point.y, -exponent), std::scalbn(point.z, -exponent)};
  }
  const auto world = [&](glm::dvec3 point) {
    if (exponent == 0) return origin + point;
    return origin + glm::dvec3(std::scalbn(point.x, exponent), std::scalbn(point.y, exponent),
                               std::scalbn(point.z, exponent));
  };

  const auto a = PrepareFace(localFirst);
  const auto b = PrepareFace(localSecond);
  auto contact = FindContact(a, b);
  if (!contact) contact = FindContact(b, a);
  if (contact) {
    const auto point = world(*contact);
    return {point, point, 0.0};
  }

  BimClearanceTriangleWitness best{localFirst[0], localSecond[0], std::numeric_limits<double>::infinity()};
  const auto consider = [&](glm::dvec3 x, glm::dvec3 y) {
    const auto delta = x - y;
    const double squared = glm::dot(delta, delta);
    if (squared < best.squaredDistance) best = {x, y, squared};
  };
  // Non-intersecting triangles attain their minimum on a vertex-face or edge-edge
  // pair. For parallel face interiors an edge or vertex also attains the minimum.
  for (size_t i = 0; i < first.size(); ++i) {
    const auto& x = a.edges[i];
    const auto& y = b.edges[i];
    const auto onB = x.start - b.normal * b.planeDistance(x.start);
    if (b.containsProjection(onB)) consider(x.start, onB);
    const auto onA = y.start - a.normal * a.planeDistance(y.start);
    if (a.containsProjection(onA)) consider(onA, y.start);
    for (const Edge& opposite : b.edges) {
      // Cyclic edge starts visit all endpoints, so neither endpoint needs a
      // second segment candidate from the neighboring edge.
      consider(x.start, opposite.closest(x.start));
      consider(x.closest(opposite.start), opposite.start);
      if (const auto parameters = ClosestEdgeInteriors(x, opposite))
        consider(x.at(parameters->first), opposite.at(parameters->second));
    }
  }
  return {world(best.first), world(best.second), std::scalbn(best.squaredDistance, 2 * exponent)};
}

} // namespace container::renderer
