#include "Container/renderer/lighting/LightLinking.h"
#include "Container/utility/SceneData.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace container::renderer {

std::vector<uint32_t> packLightReceiverLinks(
    std::vector<ResolvedLightReceiverCollection> collections) {
  if (collections.empty()) return {};

  constexpr size_t kCollectionWords = 3;
  constexpr size_t kMaxWords = std::numeric_limits<uint32_t>::max();
  if (collections.size() > (kMaxWords - 1) / kCollectionWords)
    throw std::length_error("The receiver collection table exceeds the GPU index range");
  std::ranges::sort(collections, {}, &ResolvedLightReceiverCollection::id);

  const size_t headerWords = 1 + kCollectionWords * collections.size();
  size_t totalWords = headerWords;
  LightReceiverCollectionId previous = kAllLightReceivers;
  for (auto& collection : collections) {
    if (collection.id == previous)
      throw std::invalid_argument("Receiver collection IDs must be unique and nonzero");
    previous = collection.id;
    auto& keys = collection.receiverKeys;
    if (std::ranges::any_of(keys, [](uint32_t key) {
          return (key & gpu::kPickIdObjectMask) == 0 || (key & gpu::kPickIdLightMask) != 0;
        })) {
      throw std::invalid_argument("A receiver key must identify a scene or BIM object");
    }
    std::ranges::sort(keys);
    const auto duplicates = std::ranges::unique(keys);
    keys.erase(duplicates.begin(), duplicates.end());
    if (keys.size() > kMaxWords - totalWords)
      throw std::length_error("The receiver collection members exceed the GPU index range");
    totalWords += keys.size();
  }

  std::vector<uint32_t> words(headerWords);
  words.reserve(totalWords);
  words[0] = static_cast<uint32_t>(collections.size());
  size_t entry = 1;
  for (const auto& collection : collections) {
    const auto& keys = collection.receiverKeys;
    words[entry++] = collection.id;
    words[entry++] = static_cast<uint32_t>(words.size());
    words[entry++] = static_cast<uint32_t>(keys.size());
    words.insert(words.end(), keys.begin(), keys.end());
  }
  return words;
}

} // namespace container::renderer
