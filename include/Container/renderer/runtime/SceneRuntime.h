#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#if defined(_WIN32)
#  if defined(CONTAINER_BUILD_SCENE_RUNTIME)
#    define CONTAINER_RUNTIME_API __declspec(dllexport)
#  else
#    define CONTAINER_RUNTIME_API __declspec(dllimport)
#  endif
#else
#  define CONTAINER_RUNTIME_API __attribute__((visibility("default")))
#endif

namespace container::renderer {

using RuntimeMatrix = std::array<float, 16>;
inline constexpr RuntimeMatrix runtimeIdentity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

struct RuntimeMesh {
  std::span<const std::array<float, 3>> positions;
  std::span<const std::uint32_t> indices;
  RuntimeMatrix worldFromLocal{runtimeIdentity};
};

struct RuntimeFrame {
  std::uint32_t width{}, height{};
  std::uint64_t frame{}, sceneRevision{}, targetGeneration{};
  // Top-left origin, four bytes per pixel. Object colors are diagnostic.
  std::vector<std::uint8_t> rgba;
};

struct RuntimeDevice {
  std::string name;
  std::uint32_t driverVersion{};
  bool validation{}, surface{}, presentationQueue{}, swapchain{};
};

// One owning thread, including destruction. A submission copies all mesh data.
// render() returns after device completion. The returned pixels belong to the
// caller. Matrices are column-major with reverse-Z clip depth in [0, 1].
class CONTAINER_RUNTIME_API SceneRuntime final {
 public:
  SceneRuntime(const std::filesystem::path& shaderDirectory, std::uint32_t width,
               std::uint32_t height, bool validation = false);
  ~SceneRuntime();
  SceneRuntime(const SceneRuntime&) = delete;
  SceneRuntime& operator=(const SceneRuntime&) = delete;

  [[nodiscard]] RuntimeDevice device() const;
  void submit(std::span<const RuntimeMesh> meshes);
  void resize(std::uint32_t width, std::uint32_t height);
  [[nodiscard]] RuntimeFrame render(const RuntimeMatrix& viewProjection = runtimeIdentity);

 private:
  struct Impl;
  Impl* impl_;
};

} // namespace container::renderer
#undef CONTAINER_RUNTIME_API
