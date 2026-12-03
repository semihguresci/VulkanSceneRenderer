"""Exercise MQTT field mapping independently of the optional broker client."""

import copy
from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest


sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from bim_twin_mqtt import Inbox
from bim_twin_mqtt_config import ConfigError, PayloadError, load_config, translate


def write_json(path, value):
    path.write_text(json.dumps(value), encoding="utf-8")


class ConfigTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.settings_path = self.root / "adapter.json"
        self.bindings_path = self.root / "bindings.json"
        binding = {"source": "plant", "channel": "pressure", "unit": "kPa", "type": "number",
                   "ifcGuid": "door-guid", "name": "Door pressure"}
        write_json(self.bindings_path, {"schema": "container.bim-twin-equipment-bindings", "version": 1,
                                       "sourceNamespace": "doorway", "bindings": [binding, {
                                           **binding, "channel": "contact", "unit": "", "type": "state"}]})
        self.settings = {"schema": "container.bim-twin-mqtt", "version": 1,
                         "broker": {"host": "127.0.0.1", "clientId": "door-fixture"},
                         "clock": {"id": "gateway", "receipt": "payload"}, "topics": [
                             {"topic": "plant/door/pressure", "source": "plant", "channel": "pressure", "unit": "kPa",
                              "timestampUnit": "ms", "fields": {"value": "/data~1row/0/value",
                                                                 "timestamp": "/sample~0time", "receivedTimestamp": "/arrival",
                                                                 "quality": "/quality", "unit": "/u"}}]}

    def load(self, settings=None):
        write_json(self.settings_path, self.settings if settings is None else settings)
        return load_config(self.settings_path, self.bindings_path)

    def test_exact_timestamp_units_and_json_pointer_escapes(self):
        config = self.load()
        raw = (b'{"data/row":[{"value":0}],"sample~time":18446744073709.551614,'
               b'"arrival":"18446744073709.551615","quality":"good","u":"kPa"}')
        row = translate(config, "plant/door/pressure", raw, 1)
        self.assertEqual(row, {"schema": "container.bim-twin-equipment-reading", "version": 1,
                               "source": "plant", "channel": "pressure", "clockId": "gateway", "quality": "good", "value": 0,
                               "timestampNanoseconds": (1 << 64) - 2, "receivedTimestampNanoseconds": (1 << 64) - 1})
        self.assertEqual(config.source_namespace, "doorway")
        self.assertEqual(config.binding_bytes, self.bindings_path.read_bytes())
        with self.assertRaises(TypeError):
            config.topics["unconfigured"] = None

    def test_fractional_overflow_and_numerical_underflow_fail(self):
        config = self.load()
        # A rounded decimal multiplication could incorrectly accept this fractional ns.
        template = b'{"data/row":[{"value":%s}],"sample~time":%s,"arrival":1,"quality":"good","u":"kPa"}'
        invalid = ((b"1", b"999999999999.00000100000000000001"),
                   (b"1", b"18446744073709.551616"),
                   (b"1", b"-1"), (b"1", b'"1e100000"'),
                   (b"1e-500", b"1"), (b"1e400", b"1"), (b"false", b"1"))
        for value, time in invalid:
            with self.subTest(value=value, time=time), self.assertRaises(PayloadError):
                translate(config, "plant/door/pressure", template % (value, time), 0)

    def test_unix_arrival_and_typed_quality(self):
        self.settings["clock"] = {"id": "unix-epoch", "receipt": "unix-epoch"}
        pressure = self.settings["topics"][0]
        del pressure["fields"]["receivedTimestamp"]
        self.settings["topics"].append({**pressure, "topic": "plant/door/contact", "channel": "contact", "unit": "",
                                        "timestampUnit": "s", "fields": {"value": "/value", "timestamp": "/t"}})
        config = self.load()
        state = translate(config, "plant/door/contact", b'{"value":"closed","t":"1.000000001"}', 1_000_000_005)
        self.assertEqual((state["value"], state["quality"], state["timestampNanoseconds"], state["receivedTimestampNanoseconds"]),
                         ("closed", "good", 1_000_000_001, 1_000_000_005))
        for quality, value in [("missing", None), ("bad", None), ("bad", -1.5)]:
            payload = {"data/row": [{"value": value}], "sample~time": 1, "quality": quality, "u": "kPa"}
            row = translate(config, "plant/door/pressure", json.dumps(payload).encode(), 2_000_000)
            self.assertEqual((row["quality"], row["value"]), (quality, value))
        for quality, value in [("missing", 0), ("good", None), ("good", "0"), ("invalid", 0)]:
            payload = {"data/row": [{"value": value}], "sample~time": 1, "quality": quality, "u": "kPa"}
            with self.subTest(quality=quality, value=value), self.assertRaises(PayloadError):
                translate(config, "plant/door/pressure", json.dumps(payload).encode(), 1)

    def test_config_uses_relative_tls_files_and_bounded_settings(self):
        self.settings["broker"].update({"tls": {"caFile": "local-ca.pem", "certFile": "client.pem", "keyFile": "client.key"},
                                       "usernameEnv": "MQTT_USER", "passwordEnv": "MQTT_PASSWORD", "reconnectMinSeconds": 12})
        config = self.load()
        self.assertEqual(config.broker.port, 8883)
        self.assertEqual((config.broker.reconnect_min_seconds, config.broker.reconnect_max_seconds), (12, 12))
        self.assertEqual((config.broker.tls.ca_file, config.broker.tls.cert_file, config.broker.tls.key_file),
                         tuple(self.root / name for name in ("local-ca.pem", "client.pem", "client.key")))
        self.assertEqual((config.queue_capacity, config.max_payload_bytes), (256, 65536))
        self.settings["limits"] = {"queueCapacity": 500, "maxPayloadBytes": 256 * 1024}
        with self.assertRaisesRegex(ConfigError, "queue exceeds"):
            self.load()
        self.settings["limits"] = {"queueCapacity": 65536, "maxPayloadBytes": 1}
        with self.assertRaisesRegex(ConfigError, "65535"):
            self.load()

    def test_bad_config_and_payload_errors_do_not_echo_input(self):
        for mutate in (
            lambda value: value["topics"][0].update(topic="plant/#"),
            lambda value: value["topics"][0].update(channel="wrong"),
            lambda value: value["topics"][0].update(unit="Pa"),
            lambda value: value["topics"][0]["fields"].update(timestamp="/secret~2"),
            lambda value: value["broker"].update(port=True),
            lambda value: value["clock"].update(receipt="unix-epoch"),
            lambda value: value["broker"].update(passwordEnv="DO_NOT_LEAK credentials"),
        ):
            settings = copy.deepcopy(self.settings)
            mutate(settings)
            with self.assertRaises(ConfigError) as error:
                self.load(settings)
            self.assertNotIn("DO_NOT_LEAK", str(error.exception))

        config = self.load()
        for payload in (b'{"DO_NOT_LEAK":1,"DO_NOT_LEAK":1}', b'{"DO_NOT_LEAK":NaN}', b'{"DO_NOT_LEAK":',
                        b'{"DO_NOT_LEAK":' + b"[" * 1000, b"\xff", b"[" * config.max_payload_bytes + b"]"):
            with self.subTest(payload=payload[:28]), self.assertRaises(PayloadError) as error:
                translate(config, "plant/door/pressure", payload, 0)
            self.assertNotIn("DO_NOT_LEAK", str(error.exception))
        raw = b'{"data/row":[{"value":20}],"sample~time":1,"arrival":1,"quality":"good","u":"DO_NOT_LEAK"}'
        with self.assertRaisesRegex(PayloadError, "unit differs") as error:
            translate(config, "plant/door/pressure", raw, 0)
        self.assertNotIn("DO_NOT_LEAK", str(error.exception))

    def test_duplicate_configuration_and_binding_keys(self):
        self.settings_path.write_text('{"broker":1,"broker":2}', encoding="utf-8")
        with self.assertRaisesRegex(ConfigError, "unique keys"):
            load_config(self.settings_path, self.bindings_path)
        self.settings["topics"].append(self.settings["topics"][0])
        with self.assertRaisesRegex(ConfigError, "repeats a topic"):
            self.load()
        self.settings["topics"].pop()
        bindings = json.loads(self.bindings_path.read_bytes())
        bindings["bindings"].append(bindings["bindings"][0])
        write_json(self.bindings_path, bindings)
        with self.assertRaisesRegex(ConfigError, "repeat a source and channel"):
            self.load()

    def test_inbox_drops_new_packets_at_capacity_without_losing_the_pending_reading(self):
        self.settings["limits"] = {"queueCapacity": 1, "maxPayloadBytes": 32}
        inbox = Inbox(self.load())
        message = SimpleNamespace(topic="plant/door/pressure", payload=b"one", qos=1, retain=True, dup=False)
        inbox.on_message(None, None, message)
        inbox.on_message(None, None, SimpleNamespace(**{**vars(message), "payload": b"two"}))
        inbox.on_message(None, None, SimpleNamespace(**{**vars(message), "payload": b"x" * 33}))
        packet = inbox.packets.get_nowait()
        self.assertEqual((packet.payload, packet.retained, packet.duplicate), (b"one", True, False))
        self.assertTrue(inbox.packets.empty())
        output = StringIO()
        with redirect_stdout(output):
            self.assertEqual(inbox.report(), 2)
            self.assertEqual(inbox.report(), 0)
        self.assertEqual({row["kind"]: row["dropped"] for row in map(json.loads, output.getvalue().splitlines())},
                         {"queue-overflow": 1, "oversized-packet": 1})


if __name__ == "__main__":
    unittest.main()
