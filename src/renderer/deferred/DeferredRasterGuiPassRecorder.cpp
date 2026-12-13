#include "Container/renderer/deferred/DeferredRasterGuiPassRecorder.h"

namespace container::renderer {

bool recordDeferredRasterGuiPass(
    const DeferredRasterGuiPassRecordInputs &inputs) {
  if (inputs.commandBuffer == VK_NULL_HANDLE || inputs.overlay == nullptr) {
    return false;
  }
  inputs.overlay->render(inputs.commandBuffer);
  return true;
}

} // namespace container::renderer
