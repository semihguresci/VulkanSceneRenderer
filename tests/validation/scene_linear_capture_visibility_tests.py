"""CPU checks for attribution of native swapchain clipping evidence."""

import sys
import unittest

try:
    import numpy as np
except ImportError:
    np = None

from scene_linear_capture_visibility_runtime_regression import (
    HEIGHT, INTENSITIES, MONITOR_EDGE_STATE, STATES, WIDTH, capture_build_identity,
    native_clipping_pixels, renderer_identity, require_same_renderer,
)


DARK, BRIGHT = (f"radiance-{intensity}.exr" for intensity in INTENSITIES)
DEVICE_UUID = "37ba2c52-41f3-4870-8d55-8df35d9bd2cd"
OTHER_UUID = "a807942d-3d5d-4c62-9db3-4427eca890b9"
BUILD = {"revision": "a" * 40, "configuration": "Release", "compiler": "MSVC-19.51"}
WIN32_LOG = (
    '[Vulkan Loader] DRIVER: Using "NVIDIA GeForce RTX 2080 SUPER" with driver: "C:\\Drivers\\nvoglv64.dll"\n'
    "[Renderer] [info] Vulkan 1.4.341 on NVIDIA GeForce RTX 2080 SUPER: dynamic rendering, synchronization2\n"
)
X11_LOG = (
    'DRIVER | LAYER: Using "llvmpipe (LLVM 21.1.8, 256 bits)" with driver: "libvulkan_lvp.so"\n'
    "[Renderer] [info] Vulkan 1.4.335 on llvmpipe (LLVM 21.1.8, 256 bits): dynamic rendering, synchronization2\n"
)


def uuid_log(uuid):
    return f"Vulkan device UUID selected: {uuid}\n"


class RendererIdentityTests(unittest.TestCase):
    def test_requires_an_unambiguous_nonzero_device_uuid(self):
        invalid = ("", uuid_log("00000000-0000-0000-0000-000000000000"),
                   uuid_log(DEVICE_UUID) + uuid_log(OTHER_UUID))
        for records in invalid:
            with self.subTest(records=records):
                with self.assertRaisesRegex(RuntimeError, r"(?i)missing or ambiguous .*UUID"):
                    renderer_identity(WIN32_LOG + records, "Win32", required=True)

    def test_uses_the_selected_driver_on_both_window_systems(self):
        cases = (("Win32", WIN32_LOG, "C:\\Drivers\\nvoglv64.dll", "1.4.341"),
                 ("X11", X11_LOG, "libvulkan_lvp.so", "1.4.335"))
        for wsi, log, driver, version in cases:
            with self.subTest(wsi=wsi):
                decoy = 'DRIVER | LAYER: Using "Unselected device" with driver: "other.so"\n'
                identity = renderer_identity(decoy + log + uuid_log(DEVICE_UUID) * 2, wsi, required=True)
                self.assertEqual(identity["wsi"], wsi)
                self.assertEqual(identity["vulkanApiVersion"], version)
                self.assertEqual(identity["deviceUuid"], DEVICE_UUID)
                self.assertEqual(identity["driverLibrary"], driver)

    def test_rejects_two_drivers_with_the_selected_device_name(self):
        duplicate = '[Vulkan Loader] DRIVER: Using "NVIDIA GeForce RTX 2080 SUPER" with driver: "other.dll"\n'
        with self.assertRaisesRegex(RuntimeError, r"(?i)missing or ambiguous .*driver"):
            renderer_identity(WIN32_LOG + duplicate + uuid_log(DEVICE_UUID), "Win32", required=True)

    def test_capture_receipts_require_one_build_identity(self):
        first = {"metadata": {"build": BUILD}}
        self.assertEqual(capture_build_identity([first, {"metadata": {"build": BUILD.copy()}}]), BUILD)
        with self.assertRaises(RuntimeError):
            capture_build_identity([first, {"metadata": {}}])
        with self.assertRaises(RuntimeError):
            capture_build_identity([first, {"metadata": {"build": dict(BUILD, revision="b" * 40)}}])


@unittest.skipIf(np is None, "NumPy required")
class NativeClippingQualificationTests(unittest.TestCase):
    def setUp(self):
        viewport = np.full((HEIGHT, WIDTH, 4), 20, dtype=np.uint8)
        window = viewport.copy()
        window[12:80, 5:85, 1] = 100
        self.production = {"viewport.png": viewport, "window.png": window,
                           DARK: np.full((HEIGHT, WIDTH, 3), [4, 2, 1], dtype=np.float32),
                           BRIGHT: np.full((HEIGHT, WIDTH, 3), [7, 4, 3], dtype=np.float32)}
        self.states = (*STATES, MONITOR_EDGE_STATE)
        self.images = {state: {kind: data.copy() for kind, data in self.production.items()}
                       for state in self.states}
        self.offset = WIDTH * 3 // 4
        self.captures = {}
        for state in self.states:
            desktop = {"clientRect": [80, 50, WIDTH, HEIGHT], "windowVisible": state != "hidden"}
            if state == "covered":
                desktop["coverRect"] = [80 + self.offset, 50, 80 + WIDTH, 50 + HEIGHT]
            if state == "cropped":
                desktop["visibleClientWidth"] = self.offset
            if state == MONITOR_EDGE_STATE:
                desktop["screenRight"] = 80 + self.offset
            for kind in self.production:
                self.captures[state, kind] = desktop.copy()

    def evaluate(self):
        row = {"captures": [{"state": state, "kind": kind, "desktop": desktop}
                             for (state, kind), desktop in self.captures.items()]}
        native_clipping_pixels(self.images, self.production, row, self.states)
        return row["nativeClippingObserved"], {(r["state"], r["kind"]): r for r in row["pixelComparisons"]}

    def test_hidden_window_only_difference_is_reported_without_qualification(self):
        self.images["hidden"]["window.png"][20, 20, 1] += 12
        observed, rows = self.evaluate()
        self.assertFalse(observed)
        self.assertEqual(rows["hidden", "window.png"]["changedAffectedPixels"], 1)
        self.assertEqual(rows["hidden", "window.png"]["qualifyingAffectedPixels"], 0)
        self.assertTrue(all(r["changedAffectedPixels"] == 0 for (state, kind), r in rows.items()
                            if (state, kind) != ("hidden", "window.png")))

    def test_quantization_and_alpha_only_changes_are_reported_without_qualification(self):
        viewport = self.images["covered"]["viewport.png"]
        viewport[20, self.offset, 0] += 1
        viewport[20, self.offset + 1, 1] -= 1
        viewport[20, self.offset + 2, 3] = 0
        exr = self.images["covered"][DARK]
        exr[20, self.offset, 0] = np.nextafter(np.float32(4), np.float32(np.inf))
        exr[20, self.offset + 1, 0] = np.nextafter(np.float32(4), np.float32(-np.inf))
        observed, rows = self.evaluate()
        self.assertFalse(observed)
        self.assertEqual(rows["covered", "viewport.png"]["changedAffectedPixels"], 3)
        self.assertEqual(rows["covered", DARK]["changedAffectedPixels"], 2)

    def test_viewport_damage_at_the_native_cover_boundary_qualifies(self):
        self.images["covered"]["viewport.png"][20, self.offset, 0] = 0
        observed, rows = self.evaluate()
        self.assertTrue(observed)
        match = rows["covered", "viewport.png"]
        self.assertEqual(match["affectedRect"], [self.offset, 0, WIDTH - self.offset, HEIGHT])
        self.assertEqual(match["qualifyingAffectedPixels"], 1)
        self.assertEqual(match["changedExposedPixels"], 0)

    def test_visible_pixel_parity_requires_matched_device_driver_wsi_and_build(self):
        self.images["covered"]["viewport.png"][20, self.offset, 0] = 0
        production = {"technique": "deferred-raster", "build": BUILD,
                      "renderer": renderer_identity(WIN32_LOG + uuid_log(DEVICE_UUID), "Win32", required=True)}
        control = dict(production, build=BUILD.copy(), renderer=production["renderer"].copy())
        require_same_renderer(production, control)
        observed, _ = self.evaluate()
        self.assertTrue(observed)

        for field, value in (("deviceUuid", OTHER_UUID), ("driverLibrary", "other.dll"), ("wsi", "X11")):
            with self.subTest(field=field):
                changed_control = dict(control, renderer=dict(control["renderer"], **{field: value}))
                with self.assertRaisesRegex(RuntimeError, "Incompatible production and clipping control renderer identity"):
                    require_same_renderer(production, changed_control)
        with self.assertRaisesRegex(RuntimeError, "Incompatible production and clipping control renderer identity"):
            require_same_renderer(production, dict(control, build=dict(BUILD, revision="b" * 40)))

    def test_native_cover_evidence_keeps_exposed_pixels_strict(self):
        self.images["covered"]["viewport.png"][20, self.offset - 1, 0] = 0
        with self.assertRaisesRegex(RuntimeError, r"changed 1 exposed pixels in covered viewport\.png"):
            self.evaluate()

    def test_monitor_edge_stale_exr_qualifies_on_either_wsi(self):
        for key in ("screenRight", "monitorRight"):
            with self.subTest(key=key):
                capture = self.captures[MONITOR_EDGE_STATE, BRIGHT]
                capture.pop("screenRight", None)
                capture[key] = 80 + self.offset
                self.images[MONITOR_EDGE_STATE][BRIGHT][20, self.offset] = self.production[DARK][20, self.offset]
                observed, rows = self.evaluate()
                self.assertTrue(observed)
                match = rows[MONITOR_EDGE_STATE, BRIGHT]
                self.assertEqual(match["affectedPixelsMatchingOtherIntensity"], 1)
                self.assertEqual(match["qualifyingAffectedPixels"], 1)
                self.assertEqual(match["exposedRect"], [0, 0, self.offset, HEIGHT])

    def test_crop_nonfinite_exr_qualifies_at_the_observed_boundary(self):
        self.images["cropped"][DARK][20, self.offset, 0] = np.nan
        observed, rows = self.evaluate()
        self.assertTrue(observed)
        self.assertEqual(rows["cropped", DARK]["nonfiniteAffectedPixels"], 1)
        self.assertEqual(rows["cropped", DARK]["qualifyingAffectedPixels"], 1)

    def test_finite_exr_damage_without_stale_match_qualifies(self):
        self.images["hidden"][DARK][20, 20] = [0, 0, 0]
        observed, rows = self.evaluate()
        self.assertTrue(observed)
        self.assertEqual(rows["hidden", DARK]["affectedPixelsMatchingOtherIntensity"], 0)
        self.assertEqual(rows["hidden", DARK]["qualifyingAffectedPixels"], 1)

    def test_observed_region_and_unchanged_control_are_required(self):
        self.images["visible"]["viewport.png"][20, self.offset, 0] = 0
        with self.assertRaisesRegex(AssertionError, r"VK_TRUE visible control viewport\.png"):
            self.evaluate()
        self.images["visible"]["viewport.png"] = self.production["viewport.png"].copy()
        self.images["restored"]["viewport.png"][20, self.offset, 0] = 0
        with self.assertRaisesRegex(RuntimeError, r"changed 1 exposed pixels in restored viewport\.png"):
            self.evaluate()
        self.images["restored"]["viewport.png"] = self.production["viewport.png"].copy()
        self.captures["covered", "viewport.png"]["coverRect"][3] -= 1
        with self.assertRaisesRegex(RuntimeError, "native cover does not span"):
            self.evaluate()
        del self.captures["covered", "viewport.png"]
        with self.assertRaisesRegex(RuntimeError, "Missing or duplicate native capture geometry"):
            self.evaluate()


if __name__ == "__main__":
    if np is None:
        print("SKIP: NumPy is required for native image qualification checks")
        sys.exit(77)
    unittest.main()
