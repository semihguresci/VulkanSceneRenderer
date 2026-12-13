#pragma once

#include "RendererScenePublicationProof.h"
#include <Container/renderer/lighting/DdgiManager.h>
#include <Container/utility/SceneGraph.h>

#include <stdexcept>

namespace container::renderer::detail {

// Borrow the frontend's owners so replacements can be detected before reading
// the old manager or BIM pointer held by ScenePublicationExternalProof.
template<class Subsystems>
class RenderPublicationReaders final {
 public:
  RenderPublicationReaders(const container::scene::SceneGraph& graph, const Subsystems& subs, VkDevice device)
      : graph_(graph), subs_(subs), device_(device), scene_(subs.sceneManager.get()),
        registry_(subs.sceneProviderRegistry.get()), bim_(subs.bimManager.get()), ddgi_(subs.ddgiManager.get()),
        graphIdentity_(graph.identity()), graphRevision_(graph.revision()), epoch_(scene_->generationEpoch()),
        geometry_(scene_->geometryRevision()), materials_(scene_->materialRevision()), selected_(scene_->selectedScene()) {}

  void retire() const {
    if (!ownersCurrent()) throw std::runtime_error("Render edit readers changed before retirement");
    if (ddgi_) ddgi_->synchronizeAsync();
    if (vkDeviceWaitIdle(device_) != VK_SUCCESS)
      throw std::runtime_error("Cannot retire render edit readers");
  }

  [[nodiscard]] bool matches(const ScenePublicationExternalProof& external) const {
    return ownersCurrent() && graph_.identity() == graphIdentity_ && graph_.revision() == graphRevision_ &&
           scene_->generationEpoch() == epoch_ && scene_->geometryRevision() == geometry_ &&
           scene_->materialRevision() == materials_ && scene_->selectedScene() == selected_ &&
           external.bim == bim_ && external.matches(*registry_);
  }

 private:
  bool ownersCurrent() const noexcept {
    return scene_ == subs_.sceneManager.get() && registry_ == subs_.sceneProviderRegistry.get() &&
           bim_ == subs_.bimManager.get() && ddgi_ == subs_.ddgiManager.get();
  }

  const container::scene::SceneGraph& graph_;
  const Subsystems& subs_;
  VkDevice device_;
  const container::scene::SceneManager* scene_;
  const container::scene::SceneProviderRegistry* registry_;
  const BimManager* bim_;
  DdgiManager* ddgi_;
  uint64_t graphIdentity_, graphRevision_, epoch_, geometry_, materials_;
  size_t selected_;
};

} // namespace container::renderer::detail
