"""CPU checks for installer qualification guards and artifact identity."""

import ctypes
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

import windows_dataset_package_smoke as smoke


ARCHIVE_SHA256 = "a" * 64
SOURCE_COMMIT = "b" * 40
REGISTRY = SimpleNamespace(HKEY_CURRENT_USER=1, HKEY_LOCAL_MACHINE=2,
                           KEY_WOW64_32KEY=0x200, KEY_WOW64_64KEY=0x100)
VIEWS = (REGISTRY.KEY_WOW64_32KEY, REGISTRY.KEY_WOW64_64KEY)


def write_descriptor(directory, version, app_id):
    is_smoke = app_id == smoke.SMOKE_APP_ID
    name = f"VulkanSceneRenderer-{version}-windows-x64"
    installer = directory / (name + ("-setup-smoke.exe" if is_smoke else "-setup.exe"))
    installer.write_bytes(b"Installer fixture bytes, never executed.\n")
    description = {"schema": "container.windows-offline-installer", "version": 1,
                   "packageVersion": version, "appId": app_id, "smokeIdentity": is_smoke,
                   "sourceCommit": SOURCE_COMMIT, "installer": installer.name,
                   "installerSha256": smoke.sha256(installer), "portableZip": f"{name}.zip",
                   "portableZipSha256": ARCHIVE_SHA256}
    smoke.write_json(installer.with_suffix(".exe.json"), description)
    return installer, description


class ArchiveChecksumTests(unittest.TestCase):
    def test_colocated_archives_use_their_own_checksums(self):
        with tempfile.TemporaryDirectory() as out:
            path = Path(out)
            archives = [path / f"VulkanSceneRenderer-{version}-windows-x64.zip"
                        for version in ("0.470.8", "0.470.9")]
            for archive in archives:
                archive.write_bytes(archive.name.encode("ascii"))
                row = f"{smoke.sha256(archive)}  {archive.name}\n"
                archive.with_suffix(".zip.sha256").write_text(row, encoding="ascii")
                (path / "SHA256SUMS.txt").write_text(row, encoding="ascii")

            for archive in archives:
                self.assertEqual(smoke.verify_archive_checksum(archive), smoke.sha256(archive))

    def test_legacy_checksum_is_used_when_no_sidecar_exists(self):
        with tempfile.TemporaryDirectory() as out:
            archive = Path(out) / "legacy-release.zip"
            archive.write_bytes(b"Legacy ZIP fixture")
            digest = smoke.sha256(archive)
            (archive.parent / "SHA256SUMS.txt").write_text(f"{digest}  {archive.name}\n", encoding="ascii")
            self.assertEqual(smoke.verify_archive_checksum(archive), digest)

            archive.with_suffix(".zip.sha256").write_text(f"{'0' * 64}  {archive.name}\n", encoding="ascii")
            with self.assertRaisesRegex(RuntimeError, r"ZIP checksum mismatch"):
                smoke.verify_archive_checksum(archive)


class InstallerDescriptorTests(unittest.TestCase):
    def test_artifacts_for_each_identity_qualify_only_for_that_identity(self):
        with tempfile.TemporaryDirectory() as out:
            path = Path(out)
            for own, other in ((smoke.RELEASE_APP_ID, smoke.SMOKE_APP_ID),
                               (smoke.SMOKE_APP_ID, smoke.RELEASE_APP_ID)):
                with self.subTest(app_id=own):
                    artifact, expected = write_descriptor(path, "0.470.5", own)
                    actual, _ = smoke.installer_descriptor(artifact, app_id=own)
                    self.assertEqual(actual, expected)
                    with self.assertRaises(RuntimeError):
                        smoke.installer_descriptor(artifact, app_id=other)

    def test_rejects_descriptor_that_does_not_bind_exe_content(self):
        with tempfile.TemporaryDirectory() as out:
            artifact, _ = write_descriptor(Path(out), "0.470.5", smoke.RELEASE_APP_ID)
            artifact.write_bytes(b"Changed installer bytes")
            with self.assertRaises(RuntimeError):
                smoke.installer_descriptor(artifact, app_id=smoke.RELEASE_APP_ID)

    def test_release_and_prerelease_versions_sort_in_upgrade_order(self):
        with tempfile.TemporaryDirectory() as out:
            ordered_versions = ("0.470.4", "0.470.5-rc.2", "0.470.5-rc.10", "0.470.5", "0.471.0")
            keys = []
            for version in ordered_versions:
                artifact, _ = write_descriptor(Path(out), version, smoke.RELEASE_APP_ID)
                _, key = smoke.installer_descriptor(artifact, app_id=smoke.RELEASE_APP_ID)
                keys.append(key)
            self.assertTrue(all(left < right for left, right in zip(keys, keys[1:])), keys)

    def test_setup_copy_is_bound_to_the_verified_descriptor(self):
        with tempfile.TemporaryDirectory() as out:
            root = Path(out)
            artifact, expected = write_descriptor(root, "0.470.5", smoke.RELEASE_APP_ID)
            staged = root / "staged.exe"
            receipt = smoke.stage_installer(artifact, staged, expected)
            self.assertEqual(receipt["sha256"], smoke.sha256(staged))
            artifact.write_bytes(b"Replacement installer")
            with self.assertRaisesRegex(RuntimeError, r"Staged installer checksum mismatch"):
                smoke.stage_installer(artifact, root / "replacement.exe", expected)
            self.assertEqual(receipt["sha256"], smoke.sha256(staged))


class InstallerOwnedUninstallerTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.install = self.root / "fresh application directory"
        self.install.mkdir()
        self.uninstaller = self.install / "unins000.exe"
        self.uninstaller.write_bytes(b"Uninstaller fixture bytes, never executed.\n")
        registry_mock = patch.dict(sys.modules, {"winreg": REGISTRY})
        registry_mock.start()
        self.addCleanup(registry_mock.stop)

    def row(self, *, command=None, location=None, hive=REGISTRY.HKEY_CURRENT_USER, view=VIEWS[0]):
        return (hive, view, "0.470.5", str(location if location is not None else self.install),
                command if command is not None else f'"{self.uninstaller}"')

    def test_multiple_current_user_views_of_same_uninstaller_are_allowed(self):
        rows = [self.row(view=view) for view in VIEWS]
        self.assertEqual(smoke.owned_uninstaller(rows, self.install), self.uninstaller)

    def test_foreign_registration_refuses_cleanup_even_with_an_owned_row(self):
        foreign = self.root / "other application"
        foreign.mkdir()
        foreign_uninstaller = foreign / "unins000.exe"
        foreign_uninstaller.write_bytes(b"Foreign fixture")
        for row in (self.row(location=foreign, command=f'"{foreign_uninstaller}"', view=VIEWS[1]),
                    self.row(command=f'"{foreign_uninstaller}"', view=VIEWS[1]),
                    self.row(hive=REGISTRY.HKEY_LOCAL_MACHINE, view=VIEWS[1])):
            with self.subTest(row=row), self.assertRaises(RuntimeError):
                smoke.owned_uninstaller([self.row(), row], self.install)

    def test_differing_local_commands_and_command_line_arguments_are_rejected(self):
        different = self.install / "unins001.exe"
        different.write_bytes(b"Different local uninstaller fixture")
        with self.assertRaises(RuntimeError):
            smoke.owned_uninstaller([self.row(), self.row(command=f'"{different}"', view=VIEWS[1])], self.install)
        for command in (f'"{self.uninstaller}" /VERYSILENT', f'"{self.uninstaller}',
                        f'"{self.install / "uninstaller.exe"}"'):
            with self.subTest(command=command), self.assertRaises(RuntimeError):
                smoke.owned_uninstaller([self.row(command=command)], self.install)

    def test_uninstaller_link_is_rejected_even_if_its_target_is_local(self):
        linked = self.install / "unins001.exe"
        try:
            linked.symlink_to(self.uninstaller)
        except (NotImplementedError, OSError) as exc:
            self.skipTest(f"Cannot create a test symlink: {exc}")
        with self.assertRaises(RuntimeError):
            smoke.owned_uninstaller([self.row(command=f'"{linked}"')], self.install)


class InstallerPayloadTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name).resolve()
        self.expected = root / "runtime from archive"
        self.expected.mkdir()
        self.notice = Path("THIRD_PARTY_LICENSES/Example notice.txt")
        self.manifest = {"version": "0.470.5", "platform": "windows-x64", "configuration": "Release",
                         "source_commit": SOURCE_COMMIT, "runtime_sha256": {}}
        indexed = smoke.REQUIRED_PAYLOAD | {"runtime.dll", "spv_shaders/payload.spv"}
        for name in sorted(indexed):
            file = self.expected / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(name.encode())
            self.manifest["runtime_sha256"][name] = smoke.sha256(file)
        self.manifest.update(runtime_dll_count=1, compiled_shader_count=1)
        (self.expected / self.notice).parent.mkdir()
        (self.expected / self.notice).write_bytes(b"Independent notice fixture.\n")
        smoke.write_json(self.expected / "build-info.json", self.manifest)
        self.install = root / "installed runtime"
        shutil.copytree(self.expected, self.install)
        self.payload_count = len(indexed) + 2

    def add_equipment_example(self):
        self.manifest["offline_equipment_example"] = True
        for name in smoke.EQUIPMENT_PAYLOAD:
            path = self.expected / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(name.encode())
            self.manifest["runtime_sha256"][name] = smoke.sha256(path)
        smoke.write_json(self.expected / "build-info.json", self.manifest)

    def write_help_page(self, name, markdown):
        path = self.expected / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(markdown, encoding="utf-8")
        self.manifest["runtime_sha256"][name] = smoke.sha256(path)
        smoke.write_json(self.expected / "build-info.json", self.manifest)

    def add_help_index(self):
        self.manifest["offline_help"] = sorted(smoke.REQUIRED_OFFLINE_HELP)
        for name in self.manifest["offline_help"]:
            self.write_help_page(name, "# Offline Help\n")

    def add_robotics_help(self):
        self.manifest["robotics_preview"] = True
        self.manifest["offline_help"].extend(("docs/bim-robotics-preview.md", "docs/bim-robotics-datasets.md"))
        self.write_help_page("docs/bim-robotics-datasets.md", "# Robotics dataset format\n")

    def test_equipment_manifest_accepts_legacy_and_complete_declared_payloads(self):
        self.assertEqual(smoke.verify_manifest(self.expected), self.manifest)
        self.add_equipment_example()
        self.assertEqual(smoke.verify_manifest(self.expected), self.manifest)

    def test_queue_requires_the_packaged_description_and_matching_version(self):
        hashes = self.manifest["runtime_sha256"]
        for name in ("tools/render_queue.py", "tools/vulkan_diagnostics.py"):
            path = self.expected / name
            path.write_text("# Fixture\n", encoding="utf-8")
            hashes[name] = smoke.sha256(path)
        info = self.expected / "build-info.json"
        smoke.write_json(info, self.manifest)
        self.assertEqual(smoke.verify_manifest(self.expected), self.manifest)  # Legacy package
        self.manifest["renderer_launch_options_version"] = 1
        smoke.write_json(info, self.manifest)
        with self.assertRaisesRegex(RuntimeError, r"Missing required queue manifest entries.*renderer_launch_options"):
            smoke.verify_manifest(self.expected)

        name = "tools/renderer_launch_options.json"
        for version in (2, 1):
            smoke.write_json(self.expected / name, {"schema": "container.renderer-launch-options",
                                                    "version": version, "options": [{"name": "--model"}]})
            hashes[name] = smoke.sha256(self.expected / name)
            smoke.write_json(info, self.manifest)
            if version == 2:
                with self.assertRaisesRegex(RuntimeError, r"Invalid renderer launch option description"):
                    smoke.verify_manifest(self.expected)
            else:
                self.assertEqual(smoke.verify_manifest(self.expected), self.manifest)

    def test_equipment_manifest_rejects_missing_hash_for_any_declared_file(self):
        self.add_equipment_example()
        expected = self.manifest["runtime_sha256"]
        for name in sorted(smoke.EQUIPMENT_PAYLOAD):
            incomplete = dict(self.manifest, runtime_sha256={k: v for k, v in expected.items() if k != name})
            smoke.write_json(self.expected / "build-info.json", incomplete)
            with self.subTest(name=name), self.assertRaisesRegex(RuntimeError, r"Missing required equipment manifest entries"):
                smoke.verify_manifest(self.expected)

    def test_equipment_manifest_rejects_wrong_declaration_and_changed_fixture(self):
        self.add_equipment_example()
        path = self.expected / "build-info.json"
        smoke.write_json(path, dict(self.manifest, offline_equipment_example="true"))
        with self.assertRaisesRegex(RuntimeError, r"Invalid offline equipment example declaration"):
            smoke.verify_manifest(self.expected)
        smoke.write_json(path, self.manifest)
        (self.expected / "examples/equipment/doorway.ifc").write_bytes(b"Replacement model")
        with self.assertRaisesRegex(RuntimeError, r"Payload hash mismatch"):
            smoke.verify_manifest(self.expected)

    def test_offline_help_resolves_local_links_in_zip_and_installed_layout(self):
        self.add_help_index()
        image = self.expected / "images/guide view.png"
        image.parent.mkdir()
        image.write_bytes(b"Illustration fixture")
        self.manifest["runtime_sha256"]["images/guide view.png"] = smoke.sha256(image)
        self.write_help_page("README.md", "[Capture guide](docs/sensor-camera-datasets.md#capture)\n")
        self.write_help_page("docs/sensor-camera-datasets.md",
                             "[`Capture`](../examples/dataset/capture.json) · [Examples](../examples)\n"
                             "[Export](sensor-annotation-export.md#apply) · [Start](../README.md)\n"
                             "![View](<../images/guide view.png> \"Example\") · "
                             "[Diagram](../images/guide%20view.png)\n"
                             "[External](https://example.test/guide) · [Transport](//example.test/guide)\n"
                             "[Contact](mailto:help@example.test) · [Section](#details)\n"
                             "`[Code example](absent.txt)`\n"
                             "````markdown\n[Inside fence](absent.txt)\n```\n"
                             "[Still inside fence](absent.txt)\n````\n"
                             "~~~markdown\n[Other fence](absent.txt)\n~~~\n")
        self.assertEqual(smoke.verify_manifest(self.expected), self.manifest)
        shutil.copytree(self.expected, self.install, dirs_exist_ok=True)
        (self.install / "unins000.exe").write_bytes(b"Uninstaller fixture")
        self.assertEqual(smoke.verify_manifest(self.install, installed=True), self.manifest)

    def stage_help(self, source):
        return subprocess.run(
            ["pwsh", "-NoProfile", "-NonInteractive", "-Command",
             "$ErrorActionPreference = 'Stop'; Set-StrictMode -Version Latest; "
             ". ./cmake/WindowsPackageHelp.ps1; "
             "Update-ContainerWindowsHelpLinks -SourceDirectory $env:HELP_SOURCE -StagingDirectory $env:HELP_STAGE "
             "-GuidePaths @{'docs/start.md'='README.md'; 'docs/sensor-camera-datasets.md'='docs/sensor-camera-datasets.md'} "
             "-SourceCommit ('b' * 40)"],
            cwd=Path(__file__).resolve().parents[2], capture_output=True, text=True, timeout=30,
            env=dict(os.environ, HELP_SOURCE=str(source), HELP_STAGE=str(self.expected)))

    @unittest.skipUnless(shutil.which("pwsh"), "Requires PowerShell 7")
    def test_help_stages_only_referenced_images_and_rewrites_moved_pages(self):
        self.add_help_index()
        source = self.expected.parent / "source tree"
        images = source / "docs/images/new gallery"
        images.mkdir(parents=True)
        for name in ("view.png", "photo.jpg", "unused.png", "capture.json"):
            (images / name).write_bytes(name.encode())
        (source / "other.png").write_bytes(b"Outside the image directory")
        start = ('![View](<images/new gallery/view.png> "Camera")\n'
                 '[Receipt](images/new%20gallery/capture.json) [Other](../other.png)\n'
                 '`![Inline](images/new%20gallery/unused.png)`\n')
        nested = ('![Same view](images/new%20gallery/view.png?size=full#camera)\n'
                  '[Full photo](images/new%20gallery/photo.jpg)\n'
                  '~~~markdown\n![Sample](images/absent.png)\n~~~\n')
        guide = "docs/sensor-camera-datasets.md"
        for src, dst, text in (("docs/start.md", "README.md", start), (guide, guide, nested)):
            (source / src).write_text(text, encoding="utf-8")
            self.write_help_page(dst, text)
        result = self.stage_help(source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((source / guide).read_text(encoding="utf-8"), nested)
        self.assertIn("![Same view](../images/new%20gallery/view.png?size=full#camera)",
                      (self.expected / guide).read_text(encoding="utf-8"))
        photos = {path.relative_to(self.expected).as_posix(): path.read_bytes()
                  for path in (self.expected / "images").rglob("*") if path.is_file()}
        self.assertEqual(photos, {"images/new gallery/view.png": b"view.png", "images/new gallery/photo.jpg": b"photo.jpg"})
        hashes = self.manifest["runtime_sha256"]
        for name in self.manifest["offline_help"]:
            hashes[name] = smoke.sha256(self.expected / name)
        smoke.write_json(self.expected / "build-info.json", self.manifest)
        with self.assertRaisesRegex(RuntimeError, "Offline image missing runtime hash"):
            smoke.verify_manifest(self.expected)
        for name in photos:
            hashes[name] = smoke.sha256(self.expected / name)
        smoke.write_json(self.expected / "build-info.json", self.manifest)
        self.assertEqual(smoke.verify_manifest(self.expected), self.manifest)

    @unittest.skipUnless(shutil.which("pwsh"), "Requires PowerShell 7")
    def test_help_rejects_linked_image_ancestors_before_copying(self):
        self.add_help_index()
        source = self.expected.parent / "source"
        outside = self.expected.parent / "outside"
        outside.mkdir()
        images = source / "docs/images"
        (images / "gallery/nested").mkdir(parents=True)
        (images / "gallery/nested/view.png").write_bytes(b"View")
        (self.expected / "images").mkdir()
        try:
            (images / "alias").symlink_to(images / "gallery", target_is_directory=True)
            (self.expected / "images/gallery").symlink_to(outside, target_is_directory=True)
        except (NotImplementedError, OSError) as exc:
            self.skipTest(f"Cannot create test symlinks: {exc}")
        (source / "docs/sensor-camera-datasets.md").write_text("# Guide", encoding="utf-8")
        for folder in ("alias", "gallery"):
            with self.subTest(folder=folder):
                content = f"![Image](images/{folder}/nested/view.png)"
                (source / "docs/start.md").write_text(content, encoding="utf-8")
                self.write_help_page("README.md", content)
                result = self.stage_help(source)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("linked file or directory", result.stderr)
                self.assertFalse(any(outside.iterdir()))

    def test_offline_help_index_requires_hashed_core_and_optional_pages(self):
        self.add_help_index()
        manifest_path = self.expected / "build-info.json"
        pages = self.manifest["offline_help"]
        for invalid in (None, {}, [17], [*pages, "readme.md"], [*pages, "not-a-guide.txt"]):
            with self.subTest(index=invalid):
                smoke.write_json(manifest_path, dict(self.manifest, offline_help=invalid))
                with self.assertRaisesRegex(RuntimeError, r"Invalid offline help guide index"):
                    smoke.verify_manifest(self.expected)
        smoke.write_json(manifest_path, dict(self.manifest, offline_help=pages[1:]))
        with self.assertRaisesRegex(RuntimeError, r"Offline help guide index omits required pages"):
            smoke.verify_manifest(self.expected)
        smoke.write_json(manifest_path, dict(self.manifest, robotics_preview=True))
        with self.assertRaisesRegex(RuntimeError, r"docs/bim-robotics-preview.md"):
            smoke.verify_manifest(self.expected)
        self.add_equipment_example()
        with self.assertRaisesRegex(RuntimeError, r"examples/equipment/README.md"):
            smoke.verify_manifest(self.expected)
        self.manifest["offline_equipment_example"] = False
        self.manifest["runtime_sha256"].pop("README.md")
        smoke.write_json(manifest_path, self.manifest)
        with self.assertRaisesRegex(RuntimeError, r"Offline help pages missing runtime hashes"):
            smoke.verify_manifest(self.expected)

    def test_offline_help_accepts_declared_equipment_and_robotics_help(self):
        self.add_help_index()
        self.add_equipment_example()
        self.add_robotics_help()
        self.manifest["offline_help"].append("examples/equipment/README.md")
        self.write_help_page("docs/bim-robotics-preview.md",
                             "[Equipment example](../examples/equipment/README.md)\n"
                             "[Dataset format](<bim-robotics-datasets.md#layout>)\n"
                             "[Project notices](../THIRD_PARTY_NOTICES.md)\n"
                             "[Other resource](https://example.test/guide)\n")
        self.assertEqual(smoke.verify_manifest(self.expected), self.manifest)

    def test_preview_help_requires_both_named_links_to_target_packaged_files(self):
        self.add_help_index()
        self.add_robotics_help()
        guide = "docs/bim-robotics-preview.md"
        links = {"Dataset format": "bim-robotics-datasets.md", "Project notices": "../THIRD_PARTY_NOTICES.md"}
        for label, destination in (("Dataset format", "https://example.test/bim-robotics-datasets.md"),
                                   ("Project notices", "//example.test/THIRD_PARTY_NOTICES.md"),
                                   ("Dataset format", "sensor-camera-datasets.md"),
                                   ("Project notices", "#notices")):
            with self.subTest(label=label, destination=destination):
                targets = {**links, label: destination}
                self.write_help_page(guide, "".join(f"[{title}]({target})\n" for title, target in targets.items()))
                with self.assertRaisesRegex(RuntimeError, rf"{label!r} must target packaged file"):
                    smoke.verify_manifest(self.expected)
        self.write_help_page(guide, "[Dataset format](bim-robotics-datasets.md)\n")
        with self.assertRaisesRegex(RuntimeError, r"Missing offline preview help links.*Project notices"):
            smoke.verify_manifest(self.expected)

    def test_historical_preview_inventory_can_verify_bytes_without_requiring_new_help_links(self):
        self.add_help_index()
        self.add_robotics_help()
        guide = "docs/bim-robotics-preview.md"
        self.write_help_page(guide, "[Dataset format](https://example.test/old-dataset-guide)\n")
        self.assertEqual(smoke.verify_manifest(self.expected, require_preview_local_links=False), self.manifest)
        self.write_help_page(guide, "[Dataset format](missing-local-file.md)\n")
        with self.assertRaisesRegex(RuntimeError, "Missing or invalid offline help link"):
            smoke.verify_manifest(self.expected, require_preview_local_links=False)
        (self.expected / guide).write_text("Modified preview help\n", encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "Payload hash mismatch"):
            smoke.verify_manifest(self.expected, require_preview_local_links=False)

    def test_offline_help_rejects_missing_and_escaping_targets(self):
        self.add_help_index()
        guide = "docs/sensor-camera-datasets.md"
        cases = (("[Guide](missing.md)", "Missing or invalid"),
                 ("![Image](../images/missing.png)", "Missing or invalid"),
                 ("[Escaped](/guide.md)", "escapes the package"),
                 ("[Escaped](../../outside.md)", "escapes the package"),
                 ("[Encoded escape](%2e%2e/%2e%2e/outside.md)", "escapes the package"),
                 ("[Native path](..\\README.md)", "Missing or invalid"),
                 ("[File URL](file:///C:/Windows/win.ini)", "Invalid external"))
        for markdown, diagnosis in cases:
            with self.subTest(markdown=markdown):
                self.write_help_page(guide, f"# Dataset\n{markdown}\n")
                with self.assertRaisesRegex(RuntimeError, diagnosis + r".*docs/sensor-camera-datasets\.md:2"):
                    smoke.verify_manifest(self.expected)

    def test_offline_help_rejects_a_link_resolving_outside_the_package(self):
        self.add_help_index()
        outside = self.expected.parent / "outside.png"
        outside.write_bytes(b"Outside fixture")
        try:
            (self.expected / "escape.png").symlink_to(outside)
        except (NotImplementedError, OSError) as exc:
            self.skipTest(f"Cannot create a test symlink: {exc}")
        self.write_help_page("README.md", "![Outside](escape.png)\n")
        with self.assertRaisesRegex(RuntimeError, r"Offline help link escapes the package"):
            smoke.verify_manifest(self.expected)

    def test_matches_every_shipped_file_while_allowing_user_output(self):
        user = self.install / "notes.txt"
        user.write_bytes(b"Keep this user file")
        self.assertEqual(smoke.verify_installed_payload(self.install, self.expected, self.manifest), self.payload_count)
        self.assertEqual(user.read_bytes(), b"Keep this user file")

    def test_same_version_manifest_for_a_different_build_is_rejected(self):
        wrong_revision = dict(self.manifest, source_commit="c" * 40)
        smoke.write_json(self.install / "build-info.json", wrong_revision)
        with self.assertRaises(RuntimeError):
            smoke.verify_installed_payload(self.install, self.expected, wrong_revision)

    def test_missing_or_changed_shipped_notice_is_rejected_even_if_absent_from_hash_table(self):
        notice = self.install / self.notice
        notice.write_bytes(b"Changed notice")
        with self.assertRaises(RuntimeError):
            smoke.verify_installed_payload(self.install, self.expected, self.manifest)
        notice.unlink()
        with self.assertRaises((OSError, RuntimeError)):
            smoke.verify_installed_payload(self.install, self.expected, self.manifest)


class DiagnosticReportTests(unittest.TestCase):
    def test_preserves_an_early_renderer_probe_error_without_executable_receipt(self):
        with tempfile.TemporaryDirectory() as out:
            root = Path(out)
            report = root / "diagnostics.json"
            smoke.write_json(report, {
                "schema": "container.capture-diagnostics", "version": 1, "ok": False,
                "renderer": {"status": "probe-failed", "error": {"message": "Source is not a readable file"}},
            })
            with self.assertRaisesRegex(RuntimeError, r"probe-failed.*Source is not a readable file"):
                smoke.diagnose(Mock(), root / "ContainerCapture.exe", root / "recipe.json", root / "dataset",
                               report, expected=1, renderer_status="unexpected-vulkan-loader")


class DiagnosticManifestTests(unittest.TestCase):
    def test_extracts_each_executable_manifest_from_its_own_directory(self):
        with tempfile.TemporaryDirectory() as temporary:
            runtime = Path(temporary)
            for name in ("capture", "renderer"):
                directory = runtime / name
                directory.mkdir()
                package = {"version": name}
                smoke.write_json(directory / "build-info.json", package)
                report = {"packageManifest": {"status": "loaded"}, "package": package}
                self.assertEqual(smoke.verify_diagnostic_manifest(report, directory / "peer.exe"), package)
            with self.assertRaisesRegex(RuntimeError, "wrong package manifest"):
                smoke.verify_diagnostic_manifest(report, runtime / "capture" / "peer.exe")

    def test_damaged_and_absent_manifests_are_distinct(self):
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "peer.exe"
            absent = {"packageManifest": {"status": "not-present"}, "executableInventory": {"status": "not-listed"}}
            self.assertEqual(smoke.verify_diagnostic_manifest(absent, executable), {})
            manifest = executable.with_name("build-info.json")
            manifest.write_bytes(b'{"runtime_sha256":')
            error = {"stage": "package-manifest", "message": "Truncated manifest", "action": "Restore the package"}
            invalid = {"packageManifest": {"status": "invalid", "reason": "invalid-json"}, "error": error}
            self.assertEqual(smoke.verify_diagnostic_manifest(invalid, executable, "invalid-json"), {})
            with self.assertRaisesRegex(RuntimeError, "Incorrect damaged manifest diagnostic"):
                smoke.verify_diagnostic_manifest(absent, executable, "invalid-json")


class RuntimeDllInventoryTests(unittest.TestCase):
    def test_selects_only_declared_top_level_dll_names(self):
        inventory = {
            "GLFW3.DLL": "a" * 64, "vulkan-1.dll": "b" * 64,
            "optional/other.dll": "c" * 64, "optional\\other.dll": "c" * 64,
            "payload.exe:stream.dll": "d" * 64, "unexpected\0.dll": "d" * 64,
            "ContainerCapture.exe": "e" * 64,
        }
        self.assertEqual(smoke.listed_runtime_dlls({"runtime_sha256": inventory}),
                         {"GLFW3.DLL": inventory["GLFW3.DLL"], "vulkan-1.dll": inventory["vulkan-1.dll"]})
        self.assertEqual(smoke.listed_runtime_dlls({}), {})

    def test_native_loader_probe_omits_the_root_entry_and_layout_only_in_its_copy(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            original = work / "build-info.json"
            detached = work / "detached"
            detached.mkdir()
            manifest = {"portable_vulkan_loader": True, "runtime_sha256": {
                "VULKAN-1.DLL": "a" * 64, "glfw3.dll": "b" * 64, "other/vulkan-1.dll": "c" * 64,
            }}
            smoke.write_json(original, manifest)
            copy = detached / original.name
            shutil.copyfile(original, copy)

            self.assertEqual(smoke.prepare_native_loader_probe(detached, "vulkan-1.dll"), "VULKAN-1.DLL")
            self.assertIsNone(smoke.prepare_native_loader_probe(detached, "vulkan-1.dll"))
            expected = {"runtime_sha256": {
                name: digest for name, digest in manifest["runtime_sha256"].items() if name != "VULKAN-1.DLL"
            }}
            self.assertEqual(smoke.read_json(copy), expected)
            self.assertEqual(smoke.read_json(original), manifest)

    def test_system_manifest_probe_omits_layout_when_no_loader_is_listed(self):
        with tempfile.TemporaryDirectory() as temporary:
            detached = Path(temporary)
            path = detached / "build-info.json"
            runtime = {"runtime_sha256": {"glfw3.dll": "b" * 64}}
            smoke.write_json(path, {**runtime, "portable_vulkan_loader": False})

            self.assertIsNone(smoke.prepare_native_loader_probe(detached, "vulkan-1.dll"))
            self.assertEqual(smoke.read_json(path), runtime)


class SystemVulkanLoaderTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.windows = Path(temporary.name).resolve() / "Windows"
        self.system32 = self.windows / "System32" / "vulkan-1.dll"
        self.sysnative = self.windows / "Sysnative" / "vulkan-1.dll"
        self.system32.parent.mkdir(parents=True)
        self.sysnative.parent.mkdir()

    @staticmethod
    def pe_header(machine):
        # File header only. These fixtures are inspected as bytes and never loaded.
        dos = bytearray(64)
        dos[:2] = b"MZ"
        struct.pack_into("<I", dos, 60, len(dos))
        return bytes(dos) + struct.pack("<4sHHIIIHH", b"PE\0\0", machine, 0, 0, 0, 0, 0, 0x2000)

    def find_loader(self, *, wow64=False):
        def system_directory(buffer, _length):
            buffer.value = str(self.system32.parent)
            return len(buffer.value)

        kernel = SimpleNamespace(GetSystemDirectoryW=Mock(side_effect=system_directory))
        with (patch.object(ctypes, "WinDLL", create=True, return_value=kernel),
              patch.object(ctypes, "sizeof", return_value=4 if wow64 else 8)):
            return smoke.system_vulkan_loader()

    def test_wow64_uses_native_loader_when_system32_is_redirected(self):
        self.system32.write_bytes(self.pe_header(0x014C))
        self.sysnative.write_bytes(self.pe_header(0x8664))
        self.assertEqual(self.find_loader(wow64=True), self.sysnative)

    def test_native_python_uses_the_amd64_system32_loader(self):
        self.system32.write_bytes(self.pe_header(0x8664))
        self.assertEqual(self.find_loader(), self.system32)

    def test_wow64_missing_native_loader_does_not_use_redirected_loader(self):
        self.system32.write_bytes(self.pe_header(0x014C))
        with self.assertRaisesRegex(RuntimeError, r"(?i)sysnative.*vulkan-1\.dll"):
            self.find_loader(wow64=True)

    def test_rejects_non_amd64_and_malformed_loader_images(self):
        for case, contents in (("x86", self.pe_header(0x014C)), ("arm64", self.pe_header(0xAA64)),
                               ("truncated PE", self.pe_header(0x8664)[:69]), ("not PE", b"not a PE file")):
            with self.subTest(case=case):
                self.system32.write_bytes(contents)
                with self.assertRaisesRegex(RuntimeError, r"Expected an x64 PE system Vulkan loader.*vulkan-1\.dll"):
                    self.find_loader()


class PreviewRetirementTests(unittest.TestCase):
    def setUp(self):
        self.previous = {"robotics_preview": True, "runtime_sha256": {
            **dict.fromkeys(smoke.ROBOTICS_PREVIEW_PAYLOAD, "a" * 64), "tools/another-script.py": "b" * 64,
        }}
        self.current = {"robotics_preview": False, "runtime_sha256": {"TOOLS/ROBOTICS_PREVIEW_DATASET.PY": "c" * 64}}

    def test_expected_retirement_only_includes_managed_paths_absent_from_current_inventory(self):
        result = smoke.preview_files_to_retire(self.previous, self.current)
        self.assertEqual(result, dict.fromkeys(smoke.ROBOTICS_PREVIEW_PAYLOAD - {"tools/robotics_preview_dataset.py"}, "a" * 64))

    def test_missing_old_preview_payload_cannot_satisfy_lifecycle(self):
        del self.previous["runtime_sha256"]["BimRoboticsSim.exe"]
        with self.assertRaisesRegex(RuntimeError, "prior preview inventory omits managed robotics files"):
            smoke.preview_files_to_retire(self.previous, self.current)


class FfmpegEvidenceRetirementTests(unittest.TestCase):
    def test_only_omitted_direct_evidence_is_retired(self):
        source = "THIRD_PARTY_LICENSES/ffmpeg/FFmpeg+fixture-src.tar.xz"
        descriptor = "THIRD_PARTY_LICENSES/ffmpeg/ffmpeg-redistribution.json"
        nested = "THIRD_PARTY_LICENSES/ffmpeg/notes/local.txt"
        previous = {"runtime_sha256": {source: "a" * 64, descriptor: "b" * 64, nested: "c" * 64}}
        current = {"runtime_sha256": {descriptor.lower(): "d" * 64}}
        self.assertEqual(smoke.ffmpeg_evidence_to_retire(previous, current), [source])


class OrdinaryInstallerPreflightTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.work = self.root / "isolated installer lifecycle"
        self.first, _ = write_descriptor(self.root, "0.470.4", smoke.RELEASE_APP_ID)
        self.second, upgraded = write_descriptor(self.root, "0.470.5", smoke.RELEASE_APP_ID)
        self.archived = self.root / "verified ZIP runtime"
        self.archived.mkdir()
        self.archive = {"version": "0.470.5", "sourceCommit": SOURCE_COMMIT,
                        "zip": str(self.root / upgraded["portableZip"]), "sha256": ARCHIVE_SHA256,
                        "relocatedRuntime": str(self.archived)}
        self.group = self.root / "Programs" / "VulkanSceneRenderer"
        self.runner = Mock()
        self.runner.run.side_effect = AssertionError("Installer launch bypassed preflight")

    def qualify(self, registrations):
        def fake_runner(work, _timeout):
            work.mkdir(parents=True, exist_ok=True)
            return self.runner

        with (patch.object(smoke, "registry_rows", side_effect=lambda app_id: registrations.get(app_id, [])),
              patch.object(smoke, "release_program_groups", return_value=(self.group,)),
              patch.object(smoke, "runner", side_effect=fake_runner)):
            return smoke.installer_lifecycle(self.work, 1, self.first, self.second, self.archive,
                                             app_id=smoke.RELEASE_APP_ID)

    def test_existing_registration_in_any_hive_view_prevents_spawn(self):
        for identity in (smoke.RELEASE_APP_ID, smoke.SMOKE_APP_ID):
            for hive in (REGISTRY.HKEY_CURRENT_USER, REGISTRY.HKEY_LOCAL_MACHINE):
                for view in VIEWS:
                    with self.subTest(identity=identity, hive=hive, view=view):
                        with self.assertRaisesRegex(RuntimeError, r"(?i)already registered|existing .*registration"):
                            self.qualify({identity: [(hive, view, "0.470.3", None, None)]})
                        self.runner.run.assert_not_called()

    def test_existing_start_menu_shortcut_without_registration_prevents_spawn(self):
        self.group.mkdir(parents=True)
        shortcut = self.group / "VulkanSceneRenderer.lnk"
        shortcut.write_bytes(b"User shortcut outside the application directory")
        with self.assertRaisesRegex(RuntimeError, r"Start [Mm]enu|program group|Programs"):
            self.qualify({})
        self.runner.run.assert_not_called()
        self.assertEqual(shortcut.read_bytes(), b"User shortcut outside the application directory")


if __name__ == "__main__":
    unittest.main()
