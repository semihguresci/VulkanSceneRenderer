#include <Container/ContainerCore.h>

namespace {

consteval bool supportsVersionApi() {
  const auto version = container::ContainerCore{}.version();
  return version.major == 1 && version.minor == container::kLibraryVersion.minor &&
         version.patch == container::kLibraryVersion.patch;
}

static_assert(supportsVersionApi());

} // namespace

container::Version runtimeVersion(const container::ContainerCore& core) noexcept {
  return core.version();
}
