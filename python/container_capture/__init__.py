"""Python interface for an installed ContainerCapture v1 runtime."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


API_VERSION = 1


class CaptureError(RuntimeError):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code


def _find_cli(explicit):
    name = "ContainerCapture.exe" if os.name == "nt" else "ContainerCapture"
    candidate = explicit or os.environ.get("CONTAINER_CAPTURE_CLI")
    if not candidate:
        package = Path(__file__).resolve().parents[2]
        if package.name == "ContainerCapture" and package.parent.name == "share":
            installed = package.parents[1] / "bin" / name
            if installed.is_file():
                candidate = installed
        candidate = candidate or shutil.which(name)
    if not candidate or not Path(candidate).is_file():
        raise CaptureError("unavailable-runtime", "ContainerCapture executable not found. Set CONTAINER_CAPTURE_CLI.")
    return Path(candidate).resolve()


def _error(text, status):
    for line in reversed(text.splitlines()):
        try:
            value = json.loads(line)
            if isinstance(value, dict) and value.get("schema") == "container.capture-api-error":
                return CaptureError(value["code"], value["message"])
        except (ValueError, KeyError):
            continue
    return CaptureError("io", text.strip() or f"ContainerCapture exited with status {status}")


class Client:
    """Use the CLI shipped with the native API and its sibling headless renderer."""

    def __init__(self, executable=None, *, renderer=None, version=API_VERSION):
        self.executable = _find_cli(executable)
        self.renderer = Path(renderer).resolve() if renderer else None
        self.version = version
        response = self._invoke(["version"])
        if response != {"schema": "container.capture-api", "version": version} or version != API_VERSION:
            raise CaptureError("incompatible-version", f"expected capture API {version}, received {response}")

    def _invoke(self, arguments):
        try:
            result = subprocess.run([self.executable, *arguments], capture_output=True,
                                    text=True, encoding="utf-8", errors="replace", check=False)
        except OSError as error:
            raise CaptureError("unavailable-runtime", str(error)) from error
        if result.returncode:
            raise _error(result.stderr, result.returncode)
        try:
            return json.loads(result.stdout)
        except ValueError as error:
            raise CaptureError("invalid-result", "ContainerCapture did not return valid JSON") from error

    def _arguments(self, command, path):
        return [command, Path(path).absolute(), "--api-version", str(self.version)]

    def _renderer_options(self, arguments, headless):
        if self.renderer is not None:
            arguments.extend(("--renderer", self.renderer))
        if not headless:
            arguments.append("--windowed")

    def validate(self, recipe, *, headless=True):
        arguments = self._arguments("validate", recipe)
        self._renderer_options(arguments, headless)
        return self._invoke(arguments)

    def inspect(self, output, *, samples=False):
        arguments = self._arguments("inspect", output)
        if samples:
            arguments.append("--samples")
        return self._invoke(arguments)

    def sample(self, output, sample_id):
        """Reopen one committed sample and verify all native capture artifacts."""
        return self._invoke(["sample", Path(output).absolute(), sample_id, "--api-version", str(self.version)])

    def cancel(self, output):
        try:
            return self._invoke(self._arguments("cancel", output))["cancelRequested"]
        except CaptureError as error:
            if error.code == "conflict":
                return False
            raise

    def run(self, recipe, output, *, resume=False, headless=True, validation=False,
            on_progress=None, cancel_after=None):
        """Call on_progress with each checkpoint and return 130 after drained cancellation."""
        arguments = self._arguments("resume" if resume else "run", recipe)
        arguments.extend(("--output", Path(output).absolute()))
        self._renderer_options(arguments, headless)
        if validation:
            arguments.append("--validation")
        if cancel_after is not None:
            arguments.extend(("--cancel-after", str(cancel_after)))
        # Detach the CLI's console group so an interrupt goes through the normal cancel protocol.
        isolation = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP} if os.name == "nt" else {"start_new_session": True}
        with tempfile.TemporaryFile() as diagnostic:
            try:
                process = subprocess.Popen([self.executable, *arguments], stdout=subprocess.PIPE, stderr=diagnostic,
                                           text=True, encoding="utf-8", errors="replace", **isolation)
            except OSError as error:
                raise CaptureError("unavailable-runtime", str(error)) from error
            with process:
                try:
                    for line in process.stdout:
                        if on_progress is not None:
                            on_progress(json.loads(line))
                    status = process.wait()
                except BaseException:
                    # The child can still be in preflight before the checkpoint has been created.
                    # Signal its isolated group once and drain the pipe before leaving.
                    if process.poll() is None:
                        import signal
                        try:
                            requested = self.cancel(output)
                        except CaptureError:
                            requested = False
                        if not requested:
                            try:
                                process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
                            except OSError:
                                pass
                        for _ in process.stdout:
                            pass
                        process.wait()
                    raise
            if status not in (0, 130):
                diagnostic.seek(max(0, diagnostic.tell() - 65536))
                raise _error(diagnostic.read().decode("utf-8", "replace"), status)
            return status
