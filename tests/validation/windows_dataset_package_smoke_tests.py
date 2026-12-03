"""CPU checks for installer qualification guards and artifact identity."""

from pathlib import Path
import shutil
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

    def test_equipment_manifest_accepts_legacy_and_complete_declared_payloads(self):
        self.assertEqual(smoke.verify_manifest(self.expected), self.manifest)
        self.add_equipment_example()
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
