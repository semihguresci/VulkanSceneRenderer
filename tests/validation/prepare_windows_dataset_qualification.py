#!/usr/bin/env python3
"""Prepare an offline Windows dataset release qualification ZIP."""

import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile

from ltc_package_smoke import require, sha256, verify_archive_checksum
from windows_dataset_package_smoke import (
    RELEASE_APP_ID,
    extract_archive,
    installer_descriptor,
    read_json,
    stage_installer,
    verify_installer_archive,
)


VALIDATION_FILES = (
    "windows_dataset_package_smoke.py",
    "ltc_package_smoke.py",
    "packaged_dataset_review_smoke.py",
    "packaged_equipment_review_smoke.py",
    "bim_sensor_camera_runtime_regression.py",
    "bop_sensor_dataset_windows_runtime_regression.py",
    "gltf_sensor_camera_runtime_regression.py",
    "display_capture_test_support.py",
)


def stage_release(installer, descriptor, destination, verification):
    destination.mkdir(parents=True)
    staged_installer = destination / installer.name
    stage_installer(installer, staged_installer, descriptor)
    shutil.copyfile(installer.with_suffix(".exe.json"), staged_installer.with_suffix(".exe.json"))
    staged_descriptor, _ = installer_descriptor(staged_installer, app_id=RELEASE_APP_ID)
    require(staged_descriptor == descriptor, f"Installer descriptor changed while staging: {installer}")

    archive = installer.with_name(descriptor["portableZip"])
    digest = verify_archive_checksum(archive)
    require(digest == descriptor["portableZipSha256"], f"Installer descriptor names a different ZIP: {installer}")
    staged_archive = destination / archive.name
    shutil.copyfile(archive, staged_archive)
    # Normalize legacy SHA256SUMS.txt into the same per-ZIP layout as new builds.
    staged_archive.with_suffix(".zip.sha256").write_text(f"{digest}  {archive.name}\n", encoding="ascii")
    verification.mkdir()
    runtime, receipt = extract_archive(staged_archive, verification)
    verify_installer_archive(descriptor, receipt, destination.name)
    return read_json(runtime / "build-info.json")


def qualification_guide(descriptors, manifests):
    initial, upgrade = descriptors
    system_loader = manifests[1].get("portable_vulkan_loader") is False
    loader_check = " --verify-system-loader-layout" if system_loader else ""
    retirement_check = (" --expect-vulkan-loader-retirement"
                        if system_loader and manifests[0].get("portable_vulkan_loader") is True else "")
    return f"""# Windows dataset release qualification

Run on a clean, offline Windows x64 machine with a supported Vulkan 1.4 GPU
and driver, the x64 Microsoft Visual C++ v14 Redistributable, and Python 3.10
or newer. Sign in with an ordinary user account and extract the ZIP to a
short local path so the test's nested shader and output paths fit the Windows
path limits. The smoke test uses the Python standard library.

Open PowerShell in the extracted directory and run the test.

```powershell
python -B -S tests/validation/windows_dataset_package_smoke.py --release-installers `
  --installer-v1 "releases/initial/{initial['installer']}" `
  --installer-v2 "releases/upgrade/{upgrade['installer']}" `
  --archive "releases/upgrade/{upgrade['portableZip']}" `
  --output "qualification-results"{loader_check}{retirement_check}
```

The test creates a scratch installation, records and exports a dataset,
reopens the sample and its annotations, upgrades the application, and
checks that uninstall preserves the test's user files. Keep the entire
`qualification-results` directory, including `results.json` and the installer
and renderer logs.

| Release | Version | Source commit |
| --- | --- | --- |
| Initial | {initial['packageVersion']} | `{initial['sourceCommit']}` |
| Upgrade | {upgrade['packageVersion']} | `{upgrade['sourceCommit']}` |
"""


def prepare(initial, upgrade, output):
    output = output.absolute()
    require(output.suffix.lower() == ".zip", "Qualification output must be a ZIP path")
    require(not output.exists() and not output.is_symlink(), f"Qualification output already exists: {output}")
    installers = (initial.resolve(strict=True), upgrade.resolve(strict=True))
    (first, initial_version), (second, upgrade_version) = (
        installer_descriptor(path, app_id=RELEASE_APP_ID) for path in installers
    )
    require(initial_version < upgrade_version, "The second installer must carry a newer version")
    descriptors = (first, second)
    require(all(not descriptor["portableZip"].endswith("-robotics-preview.zip") for descriptor in descriptors),
            "The dataset qualification handoff requires ordinary releases")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="dataset-qualification-", dir=output.parent) as temp:
        work = Path(temp)
        bundle = work / "handoff"
        manifests = [
            stage_release(installer, descriptor, bundle / "releases" / role, work / role)
            for role, installer, descriptor in zip(("initial", "upgrade"), installers, descriptors, strict=True)
        ]
        validation = bundle / "tests" / "validation"
        validation.mkdir(parents=True)
        for name in VALIDATION_FILES:
            shutil.copyfile(Path(__file__).with_name(name), validation / name)
        # The offline verifier imports this via display_capture_test_support before extracting either release.
        tools = bundle / "tools"
        tools.mkdir()
        shutil.copyfile(Path(__file__).resolve().parents[2] / "tools/vulkan_diagnostics.py", tools / "vulkan_diagnostics.py")
        (bundle / "README.md").write_text(qualification_guide(descriptors, manifests), encoding="utf-8")
        # Check that the copied validation entry point imports with no site packages or checkout.
        command = [sys.executable, "-B", "-E", "-S", str(validation / VALIDATION_FILES[0]), "--help"]
        result = subprocess.run(command, cwd=bundle, capture_output=True, text=True, timeout=30)
        require(result.returncode == 0, f"Could not load the staged offline verifier: {result.stderr.strip()}")
        candidate = work / "handoff.zip"
        with zipfile.ZipFile(candidate, "x") as archive:
            for path in sorted(bundle.rglob("*")):
                if path.is_file():
                    archive.write(path, path.relative_to(bundle).as_posix())
        # Reserve the destination exclusively and remove only this partial output on failure.
        with output.open("xb") as target:
            try:
                with candidate.open("rb") as source:
                    shutil.copyfileobj(source, target, 1024 * 1024)
            except BaseException:
                target.close()
                output.unlink()
                raise
    return sha256(output)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--installer-v1", type=Path, required=True, help="Older ordinary Windows setup executable")
    parser.add_argument("--installer-v2", type=Path, required=True, help="Newer ordinary Windows setup executable")
    parser.add_argument("--output", type=Path, required=True, help="New ZIP to transfer to the offline test machine")
    args = parser.parse_args(argv)
    try:
        digest = prepare(args.installer_v1, args.installer_v2, args.output)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.SubprocessError, zipfile.BadZipFile) as error:
        print(f"Could not prepare dataset qualification ZIP: {error}", file=sys.stderr)
        return 1
    print(f"{digest}  {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
