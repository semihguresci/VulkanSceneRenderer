"""Subscribe to MQTT equipment measurements and publish a BIM twin recording."""

import argparse
from collections import Counter, deque
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
from queue import Empty, Full, Queue
import signal
import ssl
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Event, Lock, Thread
import time

from bim_twin_mqtt_config import ConfigError, PayloadError, load_config, translate


STREAM_SCHEMA = "container.bim-twin-ingest-stream"
CHECKPOINT = {"schema": "container.bim-twin-ingest-control", "version": 1, "action": "checkpoint"}
REPLY_LIMIT = 64 * 1024
START_TIMEOUT = 120
REPLY_TIMEOUT = 30


class AdapterError(RuntimeError):
    pass


def emit(kind, **fields):
    print(json.dumps({"schema": "container.bim-twin-mqtt-status", "version": 1, "kind": kind, **fields},
                     separators=(",", ":"), allow_nan=False), flush=True)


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


@dataclass(frozen=True)
class Packet:
    topic: str
    payload: bytes
    qos: int
    retained: bool
    duplicate: bool
    received_ns: int


class Inbox:
    """Keep the Paho network thread independent of IFC I/O and reporting."""

    def __init__(self, config):
        self.config = config
        self.packets = Queue(maxsize=config.queue_capacity)
        self.events = deque(maxlen=32)
        self.counts = Counter()
        self.lock = Lock()
        self.accepting = Event()
        self.accepting.set()
        self.subscription = None

    def record(self, kind, **fields):
        with self.lock:
            self.events.append((kind, fields))

    def increment(self, kind):
        with self.lock:
            self.counts[kind] += 1

    def on_connect(self, client, _userdata, flags, reason, _properties):
        self.subscription = None
        if reason.is_failure:
            self.record("connect-failed", reason=reason.value)
            return
        self.record("connected", sessionPresent=flags.session_present)
        result, mid = client.subscribe([(name, topic.qos) for name, topic in self.config.topics.items()])
        if result == 0:
            self.subscription = mid
        else:
            self.record("subscription-failed", reason=int(result))

    def on_subscribe(self, _client, _userdata, mid, reasons, _properties):
        if mid != self.subscription:
            return
        rejected = [reason.value for reason in reasons if reason.is_failure]
        if rejected:
            self.record("subscription-failed", reasons=rejected)
        else:
            self.record("subscribed", topics=len(reasons))

    def on_disconnect(self, _client, _userdata, _flags, reason, _properties):
        self.subscription = None
        self.record("disconnected", reason=reason.value)

    def on_connect_fail(self, _client, _userdata):
        self.record("connect-failed")

    def on_message(self, _client, _userdata, message):
        if not self.accepting.is_set():
            return
        if len(message.payload) > self.config.max_payload_bytes:
            self.increment("oversized-packet")
            return
        try:
            topic = message.topic
        except UnicodeDecodeError:
            self.increment("malformed-topic")
            return
        if topic not in self.config.topics:
            self.increment("unmapped-topic")
            return
        packet = Packet(topic, message.payload, message.qos, message.retain, message.dup, time.time_ns())
        try:
            self.packets.put_nowait(packet)
        except Full:
            self.increment("queue-overflow")

    def report(self):
        with self.lock:
            events, counts = list(self.events), self.counts.copy()
            self.events.clear()
            self.counts.clear()
        for kind, fields in events:
            emit(kind, **fields)
        for kind, count in counts.items():
            emit(kind, dropped=count)
        return sum(counts.values())


def credentials(broker):
    def environment_value(name):
        if name is None:
            return None
        if name not in os.environ:
            raise AdapterError(f"The configured MQTT environment variable {name} is missing.")
        return os.environ[name]

    return environment_value(broker.username_env), environment_value(broker.password_env)


def mqtt_client(config, inbox, username, password):
    try:
        from paho.mqtt import client as mqtt
        from paho.mqtt.packettypes import PacketTypes
        from paho.mqtt.properties import Properties
    except ImportError as error:
        raise AdapterError("The optional MQTT client is missing. Install paho-mqtt 2.1 or later in the 2.x series.") from error

    broker = config.broker
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=broker.client_id, protocol=mqtt.MQTTv5)
    if username is not None:
        client.username_pw_set(username, password=password)
    if broker.tls is not None:
        tls = broker.tls
        try:
            context = ssl.create_default_context(cafile=tls.ca_file)
            if tls.cert_file is not None:
                context.load_cert_chain(tls.cert_file, tls.key_file)
            client.tls_set_context(context)
        except (OSError, ValueError) as error:
            raise AdapterError("Could not load the configured MQTT TLS trust or client identity files.") from error
    client.reconnect_delay_set(broker.reconnect_min_seconds, broker.reconnect_max_seconds)
    client.on_connect = inbox.on_connect
    client.on_subscribe = inbox.on_subscribe
    client.on_disconnect = inbox.on_disconnect
    client.on_connect_fail = inbox.on_connect_fail
    client.on_message = inbox.on_message
    properties = Properties(PacketTypes.CONNECT)
    properties.SessionExpiryInterval = broker.session_expiry_seconds
    properties.ReceiveMaximum = config.queue_capacity
    properties.MaximumPacketSize = config.max_payload_bytes + 4096
    clean_start = mqtt.MQTT_CLEAN_START_FIRST_ONLY if broker.clean_start else False
    client.connect_async(broker.host, broker.port, broker.keepalive_seconds, clean_start=clean_start, properties=properties)
    return client


def process_packet(packet, config, engine):
    try:
        row = translate(config, packet.topic, packet.payload, packet.received_ns)
    except PayloadError as error:
        receipt = {"disposition": "malformed-payload", "detail": str(error)}
    else:
        response = engine.request(row, "receipt")
        receipt = response.get("receipt")
        if not isinstance(receipt, dict) or not isinstance(receipt.get("disposition"), str):
            raise AdapterError("Twin ingest returned an invalid observation receipt.")
    emit("receipt", topic=packet.topic, qos=packet.qos, retained=packet.retained,
         duplicate=packet.duplicate, receipt=receipt)
    return receipt["disposition"] in {"accepted", "accepted-out-of-order"}


def run(args, stopped):
    config = load_config(args.config, args.bindings)
    with TemporaryDirectory(prefix="bim-twin-mqtt-") as temporary:
        # Use the same binding bytes for translation and native ingestion,
        # even if a separate editor saves the original map during startup.
        bindings = Path(temporary) / "bindings.json"
        bindings.write_bytes(config.binding_bytes)
        run_session(args, config, bindings, stopped)


def run_session(args, config, bindings, stopped):
    broker = config.broker
    username, password = credentials(broker)
    inbox = Inbox(config)
    client = mqtt_client(config, inbox, username, password)
    arguments = [args.tool, "ingest-stream", args.model, args.output, config.source_namespace, config.clock_id,
                 "--equipment-bindings", bindings, "--stale-after-ns", args.stale_after_ns]
    if args.metres_per_renderer_unit is not None:
        arguments.extend(("--metres-per-renderer-unit", args.metres_per_renderer_unit))
    engine = IngestStream(arguments, (broker.username_env, broker.password_env))
    try:
        engine.receive("ready", START_TIMEOUT)
        if client.loop_start() != 0:
            raise AdapterError("Could not start the MQTT network loop.")
        start = time.monotonic()
        deadline = start + args.duration if args.duration is not None else math.inf
        next_checkpoint = start + args.checkpoint_interval
        dropped = 0
        changed = False
        try:
            while not stopped.is_set() and time.monotonic() < deadline:
                dropped += inbox.report()
                try:
                    packet = inbox.packets.get(timeout=0.10)
                except Empty:
                    pass
                else:
                    changed |= process_packet(packet, config, engine)
                if changed and time.monotonic() >= next_checkpoint:
                    reply = engine.request(CHECKPOINT, "checkpoint")
                    emit("checkpoint", eventCount=reply["eventCount"], published=reply["published"])
                    changed = False
                    next_checkpoint = time.monotonic() + args.checkpoint_interval
        finally:
            inbox.accepting.clear()
            client.disconnect()
            client.loop_stop()
        dropped += inbox.report()
        while True:
            try:
                packet = inbox.packets.get_nowait()
            except Empty:
                break
            process_packet(packet, config, engine)
        result = engine.finish()
        emit("closed", eventCount=result["eventCount"], published=result["published"], droppedPackets=dropped)
    finally:
        engine.close()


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


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", required=True, type=Path, help="version 1 MQTT subscription configuration")
    parser.add_argument("--model", required=True, type=Path, help="IFC or IFCX model")
    parser.add_argument("--bindings", required=True, type=Path, help="equipment bindings for the model")
    parser.add_argument("--output", required=True, type=Path, help="new recording path to publish atomically")
    parser.add_argument("--tool", required=True, type=Path, help="BimRoboticsTwin executable")
    parser.add_argument("--stale-after-ns", type=uint64, default=2_000_000_000)
    parser.add_argument("--metres-per-renderer-unit", type=positive_number)
    parser.add_argument("--checkpoint-interval", type=positive_number, default=1.0, metavar="SECONDS")
    parser.add_argument("--duration", type=positive_number, metavar="SECONDS", help="stop and flush after this duration")
    args = parser.parse_args(argv)
    args.tool = args.tool.resolve()

    stopped = Event()
    def stop(_signal, _frame):
        stopped.set()

    previous = {sig: signal.signal(sig, stop) for sig in (signal.SIGINT, signal.SIGTERM)}
    if hasattr(signal, "SIGBREAK"):
        previous[signal.SIGBREAK] = signal.signal(signal.SIGBREAK, stop)
    try:
        run(args, stopped)
    except BrokenPipeError:
        return 1
    except (AdapterError, ConfigError, OSError, subprocess.SubprocessError) as error:
        emit("error", detail=str(error))
        return 1
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)
    return 0


if __name__ == "__main__":
    sys.exit(main())
