"""Verify FFmpeg upgrade and uninstall ownership with scratch Inno Setup packages."""

import argparse
import os
from pathlib import Path
import subprocess
import time

from windows_dataset_package_smoke import (SMOKE_APP_ID, installer_lock, owned_uninstaller, registry_rows,
                                          release_program_groups, require, runner, sha256, write_json)


SCRIPT = Path(__file__).resolve().parents[2] / "cmake" / "windows_dataset_installer.iss"
EVIDENCE = Path("THIRD_PARTY_LICENSES/ffmpeg")
OLD_SOURCE = "FFmpeg+fixture-src.tar.xz"
DESCRIPTOR = "ffmpeg-redistribution.json"
NOTICE = "provider-notice.txt"
OLD_FILES = {OLD_SOURCE: b"fixture original source", DESCRIPTOR: b"{}\n", NOTICE: b"fixture notice\n"}
NEW_FILES = {"FFmpeg+New-src.zip": b"fixture newer source", DESCRIPTOR: b'{"new":true}\n'}
USER_FILES = {NOTICE: b"edited notice\n", "user-note.txt": b"local note\n", "notes/local.txt": b"nested note\n"}
FLAGS = ("/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", "/SP-", "/NOICONS")


def build(compiler, work, name, version, files):
    stage = work / f"stage-{name}"
    stage.mkdir()
    renderer = Path("VulkanSceneRenderer.exe")
    (stage / renderer).write_bytes(b"nonexecutable fixture for ownership tests\n")
    (stage / "README.md").write_bytes(b"fixture package\n")
    hashes = {renderer.as_posix(): sha256(stage / renderer)}
    for basename, contents in files.items():
        path = EVIDENCE / basename
        (stage / path).parent.mkdir(parents=True, exist_ok=True)
        (stage / path).write_bytes(contents)
        hashes[path.as_posix()] = sha256(stage / path)
    write_json(stage / "build-info.json", {"version": version, "runtime_sha256": hashes})
    with (work / f"compile-{name}.log").open("wb") as log:
        subprocess.run([compiler, "/Qp", f"/DStageDirectory={stage}", f"/DInstallerOutputDirectory={work}",
                        f"/DInstallerBaseName={name}", f"/DPackageVersion={version}", "/DInstallerSmokeIdentity=1", SCRIPT],
                       stdout=log, stderr=subprocess.STDOUT, timeout=90, check=True)
    return work / f"{name}.exe"


def verify_files(root, files):
    for name, contents in files.items():
        path = root / name
        require(path.is_file() and path.read_bytes() == contents, f"Missing or altered file: {path}")


def check_lifecycle(work, initial, upgrade, current_files, *, restore_manifest):
    work.mkdir()
    install = work / "app"
    evidence = install / EVIDENCE
    manifest = install / "build-info.json"
    run = runner(work / "logs", 75)
    groups = tuple(path.with_name("VulkanSceneRenderer Installer Smoke Test") for path in release_program_groups())
    require(not registry_rows(SMOKE_APP_ID) and not any(os.path.lexists(group) for group in groups)
            and not os.path.lexists(install), "A scratch registration, Start menu group, or installation already exists")
    try:
        run.run("install", initial, *FLAGS, f"/DIR={install}", f"/LOG={work / 'install.log'}")
        verify_files(evidence, OLD_FILES)
        old_manifest = manifest.read_bytes()
        for name, contents in USER_FILES.items():
            path = evidence / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(contents)
        run.run("upgrade", upgrade, *FLAGS, f"/DIR={install}", f"/LOG={work / 'upgrade.log'}")
        verify_files(evidence, USER_FILES | current_files)
        retired = OLD_FILES.keys() - USER_FILES.keys() - current_files.keys()
        for name in retired:
            require(not os.path.lexists(evidence / name), f"Obsolete package evidence survived upgrade: {name}")
        if restore_manifest:
            manifest.write_bytes(old_manifest)
        else:
            manifest.unlink()
    finally:
        registrations = registry_rows(SMOKE_APP_ID)
        if registrations:
            executable = owned_uninstaller(registrations, install)
            log = work / "uninstall.log"
            run.run("uninstall", executable, *FLAGS, f"/LOG={log}")
            # Inno's detached uninstaller can still be restoring staged files.
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and not (log.is_file() and log.read_bytes().rstrip().endswith(b"Log closed.")):
                time.sleep(0.1)
            require(log.is_file() and log.read_bytes().rstrip().endswith(b"Log closed."), f"Uninstall did not finish: {log}")
    verify_files(evidence, USER_FILES)
    remaining = {path.relative_to(evidence).as_posix() for path in evidence.rglob("*") if path.is_file()}
    require(remaining == USER_FILES.keys() and not registry_rows(SMOKE_APP_ID)
            and not any(os.path.lexists(group) for group in groups), f"Uninstall left unexpected evidence or registration: {remaining}")
    report = {"retiredOnUpgrade": sorted(retired), "removedOnUninstall": sorted(current_files),
              "retainedSha256": {name: sha256(evidence / name) for name in USER_FILES}}
    write_json(work / "results.json", report)
    print(f"Passed {work.name}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True, help="Path to Inno Setup's ISCC.exe")
    parser.add_argument("--output", type=Path, required=True, help="New scratch directory")
    args = parser.parse_args()
    if os.name != "nt":
        parser.error("The scratch installers require Windows")
    compiler = args.compiler.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True)
    initial = build(compiler, output, "old-media", "1.0.0", OLD_FILES)
    ordinary = build(compiler, output, "new-ordinary", "1.0.1", {})
    media = build(compiler, output, "new-media", "1.0.1", NEW_FILES)
    with installer_lock():
        check_lifecycle(output / "ordinary-restored-manifest", initial, ordinary, {}, restore_manifest=True)
        check_lifecycle(output / "media-restored-manifest", initial, media, NEW_FILES, restore_manifest=True)
        check_lifecycle(output / "media-missing-manifest", initial, media, NEW_FILES, restore_manifest=False)


if __name__ == "__main__":
    main()
