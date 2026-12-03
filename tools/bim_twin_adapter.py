"""Run a native BIM twin ingest stream for a live equipment adapter."""

import argparse
import json
import math
import os
from queue import Empty, Full, Queue
import subprocess
from threading import Thread


STREAM_SCHEMA = "container.bim-twin-ingest-stream"
CHECKPOINT = {"schema": "container.bim-twin-ingest-control", "version": 1, "action": "checkpoint"}
REPLY_LIMIT = 64 * 1024
START_TIMEOUT = 120
REPLY_TIMEOUT = 30


class AdapterError(RuntimeError):
    pass


class IngestStream:
    """One observation at a time through the same ingest session as the JSONL CLI."""

    def __init__(self, arguments, credentials):
        environment = os.environ.copy()
        for name in credentials:
            if name:
                environment.pop(name.upper() if os.name == "nt" else name, None)
        platform = {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {"start_new_session": True}
        try:
            self.process = subprocess.Popen([str(arg) for arg in arguments], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                            stderr=subprocess.PIPE, env=environment, **platform)
        except OSError as error:
            raise AdapterError("Could not start BimRoboticsTwin. Check the --tool path and its runtime files.") from error
        self.replies = Queue(maxsize=2)
        self.diagnostic = b""
        self.reader = Thread(target=self._read_replies, daemon=True)
        self.error_reader = Thread(target=self._read_errors, daemon=True)
        self.reader.start()
        self.error_reader.start()

    def _read_replies(self):
        pipe = self.process.stdout
        while True:
            line = pipe.readline(REPLY_LIMIT + 1)
            try:
                self.replies.put_nowait(line)
            except Full:
                return
            if not line or len(line) > REPLY_LIMIT:
                return

    def _read_errors(self):
        for chunk in iter(lambda: self.process.stderr.read(4096), b""):
            self.diagnostic = (self.diagnostic + chunk)[-2048:]

    def receive(self, kind, timeout=REPLY_TIMEOUT):
        try:
            line = self.replies.get(timeout=timeout)
        except Empty as error:
            raise AdapterError(f"Timed out waiting for the twin ingest {kind} response.") from error
        if not line:
            self.error_reader.join(timeout=0.25)
            detail = self.diagnostic.decode("utf-8", errors="replace").strip()
            raise AdapterError(f"Twin ingest exited while waiting for {kind}. {detail}".rstrip())
        try:
            message = json.loads(line)
        except (ValueError, RecursionError) as error:
            raise AdapterError(f"Twin ingest returned an invalid {kind} response.") from error
        if (len(line) > REPLY_LIMIT or not isinstance(message, dict) or message.get("schema") != STREAM_SCHEMA or
                message.get("version") != 1 or message.get("kind") != kind):
            raise AdapterError(f"Twin ingest returned an unexpected {kind} response.")
        return message

    def request(self, row, kind):
        try:
            self.process.stdin.write((json.dumps(row, separators=(",", ":"), allow_nan=False) + "\n").encode("utf-8"))
            self.process.stdin.flush()
        except OSError as error:
            self.error_reader.join(timeout=0.25)
            detail = self.diagnostic.decode("utf-8", errors="replace").strip()
            raise AdapterError(f"Could not send an observation or checkpoint to twin ingest. {detail}".rstrip()) from error
        return self.receive(kind)

    def finish(self):
        self.process.stdin.close()
        result = self.receive("closed")
        if self.process.wait(timeout=REPLY_TIMEOUT) != 0:
            raise AdapterError("Twin ingest exited with an error after its final checkpoint.")
        return result

    def close(self):
        if self.process.poll() is None:
            # EOF lets the native process finish its current atomic write.
            try:
                self.process.stdin.close()
                self.process.wait(timeout=2)
            except BrokenPipeError:
                pass
            except subprocess.TimeoutExpired:
                self.process.terminate()
            if self.process.poll() is None:
                try:
                    self.process.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait()
        self.reader.join(timeout=0.25)
        self.error_reader.join(timeout=0.25)
        for endpoint in (self.process.stdin, self.process.stdout, self.process.stderr):
            endpoint.close()


def positive_number(argument):
    try:
        value = float(argument)
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected a positive finite number") from error
    if not math.isfinite(value) or value <= 0:
        raise argparse.ArgumentTypeError("expected a positive finite number")
    return value


def uint64(argument):
    try:
        value = int(argument)
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected an unsigned 64-bit integer") from error
    if not 0 <= value < 2**64:
        raise argparse.ArgumentTypeError("expected an unsigned 64-bit integer")
    return value
