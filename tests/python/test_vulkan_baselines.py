"""Vulkan Profiles controls may only accept their own historical diagnostics."""

from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "validation"))
import msaa_attachment_capabilities_runtime_regression as msaa
import storage_buffer_range_runtime_regression as storage


def diagnostic(vuid):
    return (f"Validation Error: [ {vuid} ] | MessageID = 0xff\n"
            f"The Vulkan spec states: ... (https://docs.vulkan.org/spec/latest/#{vuid})\n")


class VulkanBaselineTests(unittest.TestCase):
    def test_resolve_count_across_runs_excludes_spec_links(self):
        error = diagnostic(msaa.RESOLVE_VUID)
        count = msaa.baseline_vuid_count(error, "resolve.log", msaa.RESOLVE_VUID)
        self.assertEqual(count, 1)
        same_line = error.replace("\n", " ")
        self.assertEqual(msaa.baseline_vuid_count(same_line, "resolve.log", msaa.RESOLVE_VUID), 1)
        for total in (14, 15, 16):
            with self.subTest(total=total):
                other = msaa.baseline_vuid_count(error * (total - 1), "other.log", msaa.RESOLVE_VUID)
                runs = [{"validationVuidCount": count, "log": "resolve.log"},
                        {"validationVuidCount": other, "log": "other.log"}]
                if total == 15:
                    msaa.verify_resolve_baseline(runs)
                else:
                    with self.assertRaisesRegex(RuntimeError, "Expected 15"):
                        msaa.verify_resolve_baseline(runs)
        with self.assertRaisesRegex(RuntimeError, "Missing baseline"):
            msaa.baseline_vuid_count(error.splitlines()[1], "resolve.log", msaa.RESOLVE_VUID)

    def test_storage_requires_one_diagnostic_per_write_and_both_sizes(self):
        error = diagnostic(storage.RANGE_VUID)
        cluster = ".range (265420800) is greater than maxStorageBufferRange (134217728)\n"
        oit = ".range (530841600) is greater than maxStorageBufferRange (134217728)\n"
        raw = (error + cluster) * 2 + error + oit

        def verify(text, baseline=True):
            return storage.check_descriptor_writes(text, "range.log", (3840, 2160), baseline=baseline)

        self.assertEqual(verify(raw), {265420800: 2, 530841600: 1})
        for invalid in (raw + error, raw + oit, error + cluster):
            with self.assertRaises(RuntimeError):
                verify(invalid)
        with self.assertRaises(RuntimeError):
            verify(raw, baseline=False)
        self.assertEqual(verify("Renderer initialized", baseline=False), {})

    def test_unrelated_errors_remain_visible_next_to_expected_vuid(self):
        for expected in (msaa.RESOLVE_VUID, storage.RANGE_VUID):
            for unexpected, category in (
                (expected + "-extra", "vuid"),
                ("VUID-vkCmdDraw-None-03278", "vuid"),
                ("Validation Error: invalid image", "validation-error"),
                ("Undefined-Value-StorageImage-FormatMismatch-ImageView", "undefined-storage-image"),
                ("write_after_read synchronization hazard", "synchronization"),
            ):
                with self.subTest(expected=expected, unexpected=unexpected):
                    prefix = f"\udcff Validation Error: [ {expected} ] "
                    raw = diagnostic(expected) + prefix + unexpected
                    location = f"{category} at line 3, byte {len(prefix) + 1}"
                    with self.assertRaisesRegex(RuntimeError, location):
                        msaa.baseline_vuid_count(raw, "mixed.log", expected)


if __name__ == "__main__":
    unittest.main()
