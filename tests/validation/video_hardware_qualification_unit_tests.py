"""CPU-only checks of independent Vulkan Video adapter and export qualification."""

import unittest

from video_hardware_runtime_regression import (
    MASKED_VULKAN_EXTENSIONS,
    MISSING_VULKAN_ENCODE_QUEUE,
    VULKAN_H264_DECODE_EXTENSIONS,
    VULKAN_H264_ENCODE_EXTENSIONS,
    ZERO_VULKAN_UUID,
    compare_independent_api_exports,
    physical_vulkan_device,
    verify_vulkan_decode_device,
    verify_vulkan_decode_only,
    verify_vulkan_encode_device,
    verify_vulkan_extension_mask,
    vulkan_decode_only_reasons,
)


NAME = "Same Model GPU"
UUID = "00000000-0000-0000-0000-0000000000ab"
OTHER_UUID = "00000000-0000-0000-0000-0000000000cd"
ENCODE_EXTENSION = "VK_KHR_video_encode_h264"
MISSING_ENCODE_EXTENSION = f"Missing Vulkan device extension {ENCODE_EXTENSION}."
ALL_EXTENSIONS = VULKAN_H264_DECODE_EXTENSIONS | VULKAN_H264_ENCODE_EXTENSIONS


def queue(index, direction, codecs):
    lines = [f"\tqueueProperties[{index}]:", "\t\tqueueCount = 1",
             f"\t\tqueueFlags = QUEUE_TRANSFER_BIT | QUEUE_VIDEO_{direction}_BIT_KHR"]
    if codecs is not None:
        lines += ["\t\tVkQueueFamilyVideoPropertiesKHR:", f"\t\t\tvideoCodecOperations: count = {len(codecs)}"]
        lines.extend(f"\t\t\t\tVIDEO_CODEC_OPERATION_{direction}_{codec}_BIT_KHR" for codec in codecs)
    return "\n".join(lines)


def inventory(*, index=0, uuid=UUID, extensions=ALL_EXTENSIONS, decode=("H264",), encode=("H265",)):
    extension_rows = "\n".join(f"\t{name} : extension revision 1" for name in sorted(extensions))
    return (f"GPU{index}:\n\tdeviceName = {NAME}\n\tdeviceUUID = {uuid}\n\tvendorID = 0x1234\n\tdeviceID = 0x5678\n"
            "\tdeviceType = PHYSICAL_DEVICE_TYPE_DISCRETE_GPU\n\tdriverVersion = 1\n"
            f"Device Extensions: count = {len(extensions)}\n{extension_rows}\n\n"
            "VkQueueFamilyProperties:\n========================\n"
            f"{queue(0, 'DECODE', decode)}\n\n{queue(1, 'ENCODE', encode)}\n\nVkPhysicalDeviceMemoryProperties:\n")


def evidence(*, decode_uuid=UUID, frame_uuid=UUID, encode_uuid=UUID, reason=MISSING_VULKAN_ENCODE_QUEUE):
    encoder = {"backend": "software", "device": "", "vulkanDeviceUuid": encode_uuid,
               "reason": f"vulkan on {NAME}. {reason}"}
    return {"tracks": [{"decodeHardware": {"backend": "vulkan", "device": NAME, "vulkanDeviceUuid": decode_uuid},
                        "encodeHardware": encoder, "frames": [
                            {"hardware": {"backend": "vulkan", "device": NAME, "vulkanDeviceUuid": frame_uuid}}]}]}


def independent_exports(label, *deltas):
    return {"independentOutputs": [
        {"path": f"{label}-{track}.mp4", "visibleIds": [track, track + 2],
         "presentationTimestamps": ["0", "1/30"],
         "rgbPatches": [[(32, 64, 96), (128, 160, 192)], [(48, 80, 112), (64, 96, 128 + delta)]]}
        for track, delta in enumerate(deltas, 1)
    ]}


class IndependentExportComparisonTests(unittest.TestCase):
    def test_matching_order_and_timestamps_report_maximum_rgb_delta_per_track(self):
        software = independent_exports("software", 0, 0)
        candidate = independent_exports("candidate", 6, -28)
        self.assertEqual(compare_independent_api_exports(software, candidate), [6, 28])

    def test_rejects_reordered_frame_ids_or_presentation_timestamps(self):
        software = independent_exports("software", 0, 0)
        for field in ("visibleIds", "presentationTimestamps"):
            candidate = independent_exports("candidate", 0, 0)
            candidate["independentOutputs"][1][field].reverse()
            with self.subTest(field=field), self.assertRaisesRegex(
                AssertionError, r"frame order or presentation times differ for candidate-2\.mp4"
            ):
                compare_independent_api_exports(software, candidate)

    def test_rejects_opposite_color_drifts_over_the_pairwise_limit(self):
        palette = independent_exports("palette", 0)
        software = independent_exports("software", -15)
        candidate = independent_exports("candidate", 14)
        self.assertEqual(compare_independent_api_exports(palette, software), [15])
        self.assertEqual(compare_independent_api_exports(palette, candidate), [14])
        with self.assertRaisesRegex(AssertionError, r"candidate-1\.mp4 differs from software-1\.mp4 by 29 RGB levels"):
            compare_independent_api_exports(software, candidate)


class VulkanVideoQualificationTests(unittest.TestCase):
    def test_same_name_requires_uuid_for_decoder_and_frames(self):
        device = physical_vulkan_device(inventory(uuid=OTHER_UUID) + inventory(index=1, uuid=UUID.upper()), 1)
        self.assertEqual(device["deviceUUID"], UUID)
        verify_vulkan_decode_device(evidence(), 1, device)
        for field in ("decode_uuid", "frame_uuid"):
            with self.subTest(field=field), self.assertRaisesRegex(AssertionError, "decoder selected UUID"):
                verify_vulkan_decode_device(evidence(**{field: OTHER_UUID}), 1, device)

    def test_encoder_uses_inventory_uuid_even_after_fallback(self):
        device = physical_vulkan_device(inventory(), 0)
        report = evidence(encode_uuid=OTHER_UUID)
        reasons = vulkan_decode_only_reasons(device)
        with self.assertRaisesRegex(AssertionError, "encode fallback selected UUID"):
            verify_vulkan_decode_only(report, 0, device, reasons)
        report["tracks"][0]["encodeHardware"].update(backend="vulkan", device=NAME, reason="")
        with self.assertRaisesRegex(AssertionError, "encoder selected UUID"):
            verify_vulkan_encode_device(report, 0, device)

    def test_duplicate_nonzero_uuid_makes_inventory_ambiguous(self):
        with self.assertRaisesRegex(AssertionError, "Duplicate nonzero Vulkan device UUIDs"):
            physical_vulkan_device(inventory() + inventory(index=1, uuid=UUID.upper()), 0)

    def test_actual_h264_encode_queue_overrides_ffmpeg_error_claim(self):
        device = physical_vulkan_device(inventory(encode=("H264", "H265")), 0)
        report = evidence()
        with self.assertRaisesRegex(AssertionError, "both H.264 encode extensions and an encode queue"):
            verify_vulkan_decode_only(report, 0, device, vulkan_decode_only_reasons(device))

    def test_unknown_or_incomplete_queue_evidence_cannot_qualify(self):
        for direction, contents in (("decode", inventory(decode=None)), ("encode", inventory(encode=None))):
            with self.subTest(direction=direction), self.assertRaisesRegex(AssertionError, f"{direction} codec operation evidence"):
                vulkan_decode_only_reasons(physical_vulkan_device(contents, 0))
        truncated = inventory().replace("videoCodecOperations: count = 1", "videoCodecOperations: count = 2")
        with self.assertRaisesRegex(AssertionError, "Incomplete Vulkan video codec operation list"):
            physical_vulkan_device(truncated, 0)
        before_encode = inventory().split("\tqueueProperties[1]:")[0]
        with self.assertRaisesRegex(AssertionError, "queue family inventory"):
            physical_vulkan_device(before_encode, 0)
        with self.assertRaisesRegex(AssertionError, "Incomplete Vulkan device extension inventory"):
            physical_vulkan_device(inventory().replace(f"\t{ENCODE_EXTENSION} : extension revision 1\n", ""), 0)

    def test_valid_decode_only_by_queue_or_extensions(self):
        absent_queue = physical_vulkan_device(inventory(), 0)
        verify_vulkan_decode_only(evidence(), 0, absent_queue, vulkan_decode_only_reasons(absent_queue))
        missing_extension = physical_vulkan_device(inventory(extensions=ALL_EXTENSIONS - {ENCODE_EXTENSION}, encode=("H264",)), 0)
        verify_vulkan_decode_only(evidence(reason=MISSING_ENCODE_EXTENSION), 0, missing_extension,
                                  vulkan_decode_only_reasons(missing_extension))

    def test_masked_zero_uuid_requires_explicit_mode_and_unique_name(self):
        masked_report = inventory(uuid=ZERO_VULKAN_UUID, extensions=ALL_EXTENSIONS - MASKED_VULKAN_EXTENSIONS, encode=("H264",))
        with self.assertRaisesRegex(AssertionError, "canonical nonzero device UUID"):
            physical_vulkan_device(masked_report, 0)
        with self.assertRaisesRegex(AssertionError, "device name is ambiguous"):
            physical_vulkan_device(masked_report + inventory(index=1), 0, allow_masked_uuid=True)
        masked = physical_vulkan_device(masked_report, 0, allow_masked_uuid=True)
        baseline = physical_vulkan_device(inventory(encode=("H264",)), 0)
        reasons = verify_vulkan_extension_mask(baseline, masked)
        for observed_uuid in (None, ZERO_VULKAN_UUID, UUID):
            report = evidence(decode_uuid=observed_uuid, frame_uuid=observed_uuid, encode_uuid=observed_uuid,
                              reason=MISSING_ENCODE_EXTENSION)
            verify_vulkan_decode_only(report, 0, masked, reasons, masked_reference_uuid=UUID)
        wrong_device = evidence(encode_uuid=OTHER_UUID, reason=MISSING_ENCODE_EXTENSION)
        with self.assertRaisesRegex(AssertionError, "encode fallback selected UUID"):
            verify_vulkan_decode_only(wrong_device, 0, masked, reasons, masked_reference_uuid=UUID)


if __name__ == "__main__":
    unittest.main()
