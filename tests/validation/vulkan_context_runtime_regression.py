"""Verify repeatable, display-free Vulkan context creation, capture and teardown."""

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from display_capture_test_support import capture_environment, require_validation


def verify_lifecycle(log):
    expected = ["context-host rejected window extensions and propagated surface failure"]
    for cycle in (1, 2):
        expected.extend((
            "context-host missing-window=rejected minimized-resize=cancelled surface=none swapchain=none",
            "context-host readback 47x31 slot=0 color=green",
            "context-host readback 47x31 slot=0 color=magenta",
            "context-host readback 79x45 slot=1 color=green",
            f"context-host offscreen cycle={cycle} surface=none swapchain=none teardown=complete",
        ))
    with log.open(encoding="utf-8", errors="replace") as stream:
        observed = []
        for line in stream:
            if line.startswith("context-host device="):
                print(line.rstrip())
            elif line.startswith("context-host "):
                observed.append(line.rstrip())
    if observed != expected:
        raise RuntimeError(f"Unexpected Vulkan context lifecycle in {log}: {observed}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if os.environ.get("CONTAINER_RUN_GPU_VULKAN_CONTEXT") != "1":
        print("SKIP: set CONTAINER_RUN_GPU_VULKAN_CONTEXT=1 to run the Vulkan context host")
        return 77

    args.output.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="vulkan-context-", dir=args.output.resolve()))
    log = work / "host.log"
    print(f"Vulkan context host log: {log}", flush=True)
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    environment = capture_environment(work)
    for key in ("DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "XDG_RUNTIME_DIR", "MIR_SOCKET"):
        environment.pop(key, None)
    with log.open("wb") as stream:
        result = subprocess.run([args.host.resolve(strict=True)], cwd=work, env=environment,
                                stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0), timeout=120)
    if result.returncode:
        raise RuntimeError(f"Vulkan context host exited with status {result.returncode}, see {log}")
    require_validation(log)
    verify_lifecycle(log)
    return 0


if __name__ == "__main__":
    sys.exit(main())
