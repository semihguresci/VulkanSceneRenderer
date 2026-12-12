"""Common input and expected verdicts for the Vulkan validation runners."""

INSTANCE = 'Insert instance layer "VK_LAYER_KHRONOS_validation"\r\n'
DEVICE = 'Inserted device layer "VK_LAYER_KHRONOS_validation"\r\n'
LAYERS = INSTANCE + DEVICE

# Independent examples from the extended-material suite, plus split-record controls.
INVALID = {
    "VUID-vkCmdPipelineBarrier2-01234": "vuid",
    "SYNC-HAZARD-WRITE-AFTER-WRITE": "synchronization",
    "Validation Error: invalid image": "validation-error",
    "validation layer: vkCmdPipelineBarrier2(): WRITE_AFTER_WRITE hazard detected.": "synchronization",
    "READ_AFTER_WRITE synchronization hazard": "synchronization",
    "WRITE_AFTER_READ hazard": "synchronization",
    "READ_AFTER_READ hazard": "synchronization",
    "Image hazard detected": "synchronization",
    "vkCmdDispatch(): Any loads or stores will produce undefined values to the whole image.": "undefined-storage-image",
    "Undefined-Value-StorageImage-FormatMismatch-ImageView": "undefined-storage-image",
    "rEaD_After_wRiTe Synchronization HAZARD": "synchronization",
    "vUiD-vkCmdDraw-12345": "vuid",
}
BENIGN = (
    "Renderer initialized", "No synchronization hazards detected",
    "Image hazard detector initialized", "WRITE_AFTER_WRITE symbolic access enumerated",
    "READ_AFTER_WRITE\r\nhazard", "WRITE_AFTER_READx hazard", "xREAD_AFTER_READ hazard",
    "WRITE_AFTER_WRITE hazards", "VK_LAYER_KHRONOS_validation found",
)
