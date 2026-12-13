#pragma once

#include <Container/renderer/resources/FrameResourceRegistry.h>

#include <exception>
#include <optional>
#include <stdexcept>
#include <utility>

namespace container::renderer::detail {

inline std::optional<RenderTechniqueId> publicationTechnique(const RenderTechnique* active) {
  if (active) return active->id();
  return std::nullopt;
}

// Keep the exact pre-edit bindings separate from the candidate. A live swap
// transfers the retired handles into staged_ without moving the registry.
class PreparedFrameBindings final {
 public:
  PreparedFrameBindings(FrameResourceRegistry& live, uint32_t images,
                        std::optional<RenderTechniqueId> active)
      : live_(&live), images_(images), active_(active), before_(live), staged_(before_) {}
  PreparedFrameBindings(const PreparedFrameBindings&) = delete;
  PreparedFrameBindings& operator=(const PreparedFrameBindings&) = delete;

  template<class Bind>
  void stage(Bind&& bind) {
    if (phase_ != Phase::Initial) throw std::logic_error("Frame bindings already staged");
    phase_ = Phase::Consumed;
    for (uint32_t image = 0; image < images_; ++image) {
      bind(staged_, RenderTechniqueId::DeferredRaster, image);
      bind(staged_, RenderTechniqueId::ForwardRaster, image);
      if (active_ && *active_ != RenderTechniqueId::DeferredRaster &&
          *active_ != RenderTechniqueId::ForwardRaster)
        bind(staged_, *active_, image);
    }
    phase_ = Phase::Ready;
  }

  [[nodiscard]] bool matches(const FrameResourceRegistry& live, size_t images,
                             std::optional<RenderTechniqueId> active) const noexcept {
    return phase_ == Phase::Ready && live_ == &live && images_ == images &&
           active_ == active && before_.sameState(live);
  }

  void exchange() noexcept {
    if (std::exchange(phase_, Phase::Consumed) != Phase::Ready) std::terminate();
    live_->swapState(staged_);
  }

 private:
  enum class Phase { Initial, Ready, Consumed };
  Phase phase_{Phase::Initial};
  FrameResourceRegistry* live_;
  uint32_t images_;
  std::optional<RenderTechniqueId> active_;
  FrameResourceRegistry before_, staged_;
};

} // namespace container::renderer::detail
