#include <Container/ContainerCore.h>

#include <iostream>

namespace {

constexpr bool matchesLibraryVersion(container::Version version) {
  return version.major == container::kLibraryVersion.major &&
         version.minor == container::kLibraryVersion.minor &&
         version.patch == container::kLibraryVersion.patch;
}

static_assert(matchesLibraryVersion(container::ContainerCore{}.version()));

}  // namespace

int main() {
  container::ContainerCore core;
  const auto version = core.version();
  std::cout << version.major << '.' << version.minor << '.' << version.patch << '\n';
  return matchesLibraryVersion(version) ? 0 : 1;
}
