#include "Container/renderer/core/RendererFrontend.h"

#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/resources/FrameResourceManager.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/utility/Platform.h"

#include <unordered_map>

namespace container::renderer {

void RendererFrontend::onLightReceiverCollectionsChanged() noexcept {
  ++lightReceiverCollectionRevision_;
  // Receiver membership can change the light's effect without touching the
  // graph or the selected light's own property revision.
  if (assistantLightProposals_)
    assistantLightProposals_->revalidate(std::nullopt);
}

void RendererFrontend::prepareLightReceiverLinks(uint32_t imageIndex) {
  lightReceiverFrameAddress_ = 0;
  if (lightReceiverCollections_.empty()) {
    resolvedLightReceiverSources_.reset();
    lightReceiverWords_.clear();
    return;
  }
  const auto* scene = subs_.sceneController.get();
  const auto* bim = subs_.bimManager.get();
  const std::array key{lightReceiverCollectionRevision_, sceneGraph_.identity(),
      sceneGraph_.hierarchyRevision(), scene ? scene->rasterObjectDataRevision() : uint64_t{0},
      bim ? bim->geometryAssetId().value() : uint64_t{0},
      bim ? bim->metadataRevision() : uint64_t{0}};
  if (resolvedLightReceiverSources_ != key) {
    std::unordered_map<uint32_t, uint32_t> sourceNodes;
    for (uint32_t node = 0; node < sceneGraph_.nodeCount(); ++node) {
      const auto* entry = sceneGraph_.getNode(node);
      if (entry && !entry->retired && entry->sourceNodeIndex >= 0)
        sourceNodes.emplace(static_cast<uint32_t>(entry->sourceNodeIndex), node);
    }
    const auto* lod = scene ? scene->authoredLodSnapshot() : nullptr;
    const auto objectNodes = lod ? std::span<const uint32_t>(lod->pickNodes) :
        (scene ? scene->objectNodeIndices() : std::span<const uint32_t>{});
    const std::string bimDocument = bim && bim->hasScene()
        ? container::util::pathToUtf8(bim->loadedSourcePath().lexically_normal()) : std::string{};
    std::vector<ResolvedLightReceiverCollection> resolved;
    resolved.reserve(lightReceiverCollections_.size());
    for (const auto& collection : lightReceiverCollections_) {
      auto& result = resolved.emplace_back(ResolvedLightReceiverCollection{collection.id, {}});
      std::vector<bool> members(sceneGraph_.nodeCount());
      std::vector<uint32_t> pending;
      for (const auto& member : collection.members) {
        switch (member.kind) {
          case LightReceiverKind::SourceNode:
            if (const auto found = sourceNodes.find(member.nodeIndex); found != sourceNodes.end())
              pending.push_back(found->second);
            break;
          case LightReceiverKind::RuntimeNode:
            pending.push_back(member.nodeIndex);
            break;
          case LightReceiverKind::BimElement: {
            if (bimDocument.empty() || member.bimDocument != bimDocument) break;
            const std::string_view element = member.bimElement;
            std::span<const uint32_t> match;
            if (element.starts_with("guid:")) {
              match = bim->objectIndicesForGuid(element.substr(5));
            } else if (element.starts_with("source:")) {
              match = bim->objectIndicesForSourceId(element.substr(7));
              std::optional<uint32_t> identity;
              bool ambiguous = false;
              for (const auto slot : match) {
                const auto metadata = bim->metadataForObject(slot);
                if (!metadata) continue;
                if (identity && *identity != metadata->productIdentityId) {
                  ambiguous = true;
                  break;
                }
                identity = metadata->productIdentityId;
              }
              if (ambiguous) break;
            }
            for (const uint32_t slot : match)
              if (slot < gpu::kPickIdObjectMask)
                result.receiverKeys.push_back(gpu::kPickIdBimMask | (slot + 1));
            break;
          }
        }
      }
      while (!pending.empty()) {
        const uint32_t node = pending.back();
        pending.pop_back();
        if (node >= members.size() || members[node]) continue;
        const auto* entry = sceneGraph_.getNode(node);
        if (!entry || entry->retired) continue;
        members[node] = true;
        pending.insert(pending.end(), entry->children.begin(), entry->children.end());
      }
      for (uint32_t slot = 0; slot < objectNodes.size() && slot < gpu::kPickIdObjectMask; ++slot) {
        const uint32_t node = objectNodes[slot];
        if (node < members.size() && members[node])
          result.receiverKeys.push_back(slot + 1);
      }
    }
    auto words = packLightReceiverLinks(std::move(resolved));
    if (words != lightReceiverWords_) {
      lightReceiverWords_ = std::move(words);
      ++lightReceiverGpuGeneration_;
    }
    resolvedLightReceiverSources_ = key;
  }
  lightReceiverFrameAddress_ = subs_.frameResourceManager->publishLightReceiverLinks(
      imageIndex, lightReceiverGpuGeneration_, lightReceiverWords_);
}

} // namespace container::renderer
