"""Exercise OPC UA config and DataValue handling without the optional UA client."""

import copy
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from uuid import UUID


sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from bim_twin_opcua_config import ConfigError, DataValueError, load_config, translate


SOURCE_TIME = datetime(2026, 12, 3, 0, 0, 0, 123456, tzinfo=timezone.utc)
SERVER_TIME = SOURCE_TIME + timedelta(microseconds=10)
SOURCE_NS = 1_796_256_000_123_456_000
SERVER_NS = SOURCE_NS + 10_000
ARRIVAL_NS = SERVER_NS + 123


def write_json(path, value):
    path.write_text(json.dumps(value), encoding="utf-8")


def variant(kind, value, *, is_array=False, dimensions=None):
    return SimpleNamespace(Value=value, VariantType=SimpleNamespace(name=kind), is_array=is_array, Dimensions=dimensions)


def data_value(value, *, status=0, source=SOURCE_TIME, server=SERVER_TIME):
    return SimpleNamespace(Value=value, SourceTimestamp=source, ServerTimestamp=server,
                           StatusCode=SimpleNamespace(value=status) if status is not None else None)


class ConfigTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.settings_path = self.root / "adapter.json"
        self.bindings_path = self.root / "bindings.json"
        pressure = {"source": "plant", "channel": "pressure", "unit": "kPa", "type": "number",
                    "ifcGuid": "door-guid", "name": "Door pressure"}
        contact = {**pressure, "channel": "contact", "unit": "", "type": "state"}
        write_json(self.bindings_path, {"schema": "container.bim-twin-equipment-bindings", "version": 1,
                                       "sourceNamespace": "doorway", "bindings": [pressure, contact]})
        pressure_node = {"namespaceUri": "urn:fixture:factory", "identifierType": "numeric", "identifier": 1966,
                         "source": "plant", "channel": "pressure", "unit": "kPa"}
        contact_node = {**pressure_node, "identifierType": "string", "identifier": "Door Contact",
                        "channel": "contact", "unit": "", "trueValue": "closed", "falseValue": "open"}
        self.settings = {"schema": "container.bim-twin-opcua", "version": 1,
                         "endpoint": {"url": "opc.tcp://127.0.0.1:4840/fixture"},
                         "clock": {"observation": "source-or-server", "receipt": "client-arrival"},
                         "nodes": [pressure_node, contact_node]}

    def load(self, settings=None):
        write_json(self.settings_path, self.settings if settings is None else settings)
        return load_config(self.settings_path, self.bindings_path)

    def test_reads_versioned_settings_and_resolves_certificate_paths(self):
        self.settings["endpoint"] = {"url": "opc.tcp://[::1]/fixture", "applicationUri": "urn:fixture:client",
                                     "usernameEnv": "UA_USER", "passwordEnv": "UA_PASSWORD", "reconnectMinSeconds": 12,
                                     "security": {"mode": "sign-and-encrypt", "certificate": "certs/client.pem",
                                                  "privateKey": "certs/client.key", "serverCertificate": "certs/server.der",
                                                  "privateKeyPasswordEnv": "UA_KEY_PASSWORD"}}
        self.settings["subscription"] = {"publishingIntervalMs": 800, "queueCapacity": 1}
        self.settings["nodes"][1].update(samplingIntervalMs=0, monitorQueueSize=1)
        config = self.load()
        self.assertEqual(config.source_namespace, "doorway")
        self.assertEqual(config.binding_bytes, self.bindings_path.read_bytes())
        self.assertEqual(config.clock_id, "unix-epoch")
        endpoint = config.endpoint
        self.assertEqual((endpoint.url, endpoint.application_uri), ("opc.tcp://[::1]:4840/fixture", "urn:fixture:client"))
        self.assertEqual((endpoint.timeout_seconds, endpoint.reconnect_min_seconds, endpoint.reconnect_max_seconds),
                         (4, 12, 12))
        self.assertEqual((endpoint.username_env, endpoint.password_env), ("UA_USER", "UA_PASSWORD"))
        security = endpoint.security
        self.assertEqual((security.mode, security.policy), ("sign-and-encrypt", "Basic256Sha256"))
        self.assertEqual(security.private_key_password_env, "UA_KEY_PASSWORD")
        self.assertEqual((security.certificate, security.private_key, security.server_certificate),
                         tuple(self.root / "certs" / file for file in ("client.pem", "client.key", "server.der")))
        self.assertEqual((config.publishing_interval_ms, config.queue_capacity), (800, 1))
        self.assertEqual([(node.sampling_interval_ms, node.monitor_queue_size) for node in config.nodes], [(800, 8), (0, 1)])
        self.assertEqual([node.identifier for node in config.nodes], [1966, "Door Contact"])

    def test_loads_guid_and_opaque_node_ids(self):
        guid = "00CB18C7-41A1-45C6-9480-DF74ED76728F"
        self.settings["nodes"][0].update(identifierType="guid", identifier=guid)
        self.settings["nodes"][1].update(identifierType="opaque", identifier="AP9B")
        config = self.load()
        self.assertEqual([node.identifier for node in config.nodes], [UUID(guid), b"\x00\xffA"])

    def test_invalid_settings_cannot_leak_input(self):
        cases = (
            (lambda value: value.update(version=True), "version"),
            (lambda value: value["endpoint"].update(url="opc.tcp://user:DO_NOT_LEAK@localhost:4840/"), "credentials"),
            (lambda value: value["endpoint"].update(url="opc.tcp://localhost:DO_NOT_LEAK"), "opc.tcp"),
            (lambda value: value["endpoint"].update(url="https://localhost:4840"), "opc.tcp"),
            (lambda value: value["endpoint"].update(url="opc.tcp://localhost?DO_NOT_LEAK"), "query"),
            (lambda value: value["endpoint"].update(passwordEnv="UA_PASSWORD"), "requires"),
            (lambda value: value["endpoint"].update(usernameEnv="UA_USER"), "sign-and-encrypt"),
            (lambda value: value["endpoint"].update(usernameEnv="UA_USER", security={"mode": "sign",
                "certificate": "client.pem", "privateKey": "client.key", "serverCertificate": "server.der"}),
             "sign-and-encrypt"),
            (lambda value: value["endpoint"].update(password="DO_NOT_LEAK"), "unknown field"),
            (lambda value: value["endpoint"].update(security={"mode": "sign", "certificate": "client.pem",
                                                               "privateKey": "client.key"}), "serverCertificate"),
            (lambda value: value["endpoint"].update(security={"mode": "sign", "certificate": "client.pem",
                                                               "privateKey": "client.key",
                                                               "serverCertificate": r"\\remote\DO_NOT_LEAK"}), "local path"),
            (lambda value: value["endpoint"].update(reconnectMinSeconds=9, reconnectMaxSeconds=8), "reconnectMaxSeconds"),
            (lambda value: value.update(subscription={"queueCapacity": 4097}), "queueCapacity"),
            (lambda value: value["clock"].update(receipt="source"), "clock.receipt"),
            (lambda value: value["nodes"][0].update(unit="Pa"), "unit differs"),
            (lambda value: value["nodes"][0].update(channel="DO_NOT_LEAK"), "no matching"),
            (lambda value: value["nodes"][0].update(identifier=True), "must be an integer"),
            (lambda value: value["nodes"][0].update(identifierType="opaque", identifier="DO_NOT_LEAK"), "base64"),
            (lambda value: value["nodes"][0].update(identifierType="guid", identifier="DO_NOT_LEAK"), "UUID"),
            (lambda value: value["nodes"][0].update(namespaceUri="DO_NOT_LEAK"), "absolute URI"),
            (lambda value: value["nodes"][0].update(trueValue="DO_NOT_LEAK"), "state binding"),
        )
        for mutate, message in cases:
            with self.subTest(message=message):
                settings = copy.deepcopy(self.settings)
                mutate(settings)
                with self.assertRaisesRegex(ConfigError, message) as error:
                    self.load(settings)
                self.assertNotIn("DO_NOT_LEAK", str(error.exception))

    def test_rejects_duplicate_configuration_keys_and_subscriptions(self):
        self.settings_path.write_text('{"endpoint":1,"endpoint":2}', encoding="utf-8")
        with self.assertRaisesRegex(ConfigError, "unique keys"):
            load_config(self.settings_path, self.bindings_path)
        pressure, contact = self.settings["nodes"]
        contact.update(identifierType=pressure["identifierType"], identifier=pressure["identifier"])
        with self.assertRaisesRegex(ConfigError, "repeats a NodeId"):
            self.load()
        self.settings["nodes"][1] = {**pressure, "identifier": 1967}
        with self.assertRaisesRegex(ConfigError, "repeats a source and channel"):
            self.load()

    def test_source_server_and_arrival_timestamps_have_distinct_roles(self):
        config = self.load()
        decoded = data_value(variant("Double", 25.75), source=SOURCE_TIME.astimezone(timezone(timedelta(hours=2))))
        row, debug = translate(config, config.nodes[0], decoded, ARRIVAL_NS)
        self.assertEqual(row, {"schema": "container.bim-twin-equipment-reading", "version": 1,
                               "source": "plant", "channel": "pressure", "clockId": "unix-epoch",
                               "quality": "good", "value": 25.75, "timestampNanoseconds": SOURCE_NS,
                               "receivedTimestampNanoseconds": ARRIVAL_NS})
        self.assertEqual(debug, {"statusCode": 0, "sourceTimestampNanoseconds": SOURCE_NS,
                                 "serverTimestampNanoseconds": SERVER_NS, "observationTimestampSource": "source"})

        for source in (None, datetime(1601, 1, 1, tzinfo=timezone.utc)):
            decoded.SourceTimestamp = source
            row, debug = translate(config, config.nodes[0], decoded, ARRIVAL_NS)
            self.assertEqual((row["timestampNanoseconds"], debug["observationTimestampSource"]), (SERVER_NS, "server"))
            self.assertIsNone(debug["sourceTimestampNanoseconds"])

        self.settings["clock"].update(observation="server", receipt="server")
        config = self.load()
        decoded.SourceTimestamp = SOURCE_TIME
        row, debug = translate(config, config.nodes[0], decoded, ARRIVAL_NS)
        self.assertEqual((row["timestampNanoseconds"], row["receivedTimestampNanoseconds"]), (SERVER_NS, SERVER_NS))
        self.assertEqual(debug["sourceTimestampNanoseconds"], SOURCE_NS)

    def test_missing_and_invalid_clocks_return_safe_diagnostics(self):
        config = self.load()
        for invalid in (SOURCE_TIME.replace(tzinfo=None), datetime(1969, 1, 1, tzinfo=timezone.utc),
                        datetime(2900, 1, 1, tzinfo=timezone.utc)):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(DataValueError, "source timestamp") as error:
                translate(config, config.nodes[0], data_value(None, source=invalid, status=0x80320000), ARRIVAL_NS)
            self.assertEqual(error.exception.diagnostics["statusCode"], 0x80320000)
            self.assertEqual(error.exception.diagnostics["serverTimestampNanoseconds"], SERVER_NS)

        self.settings["clock"].update(observation="source", receipt="server")
        config = self.load()
        for source, server, message in [(None, SERVER_TIME, "source.*observation"),
                                        (SOURCE_TIME, None, "server.*receipt")]:
            with self.subTest(message=message), self.assertRaisesRegex(DataValueError, message):
                translate(config, config.nodes[0], data_value(None, source=source, server=server), ARRIVAL_NS)

    def test_status_code_controls_bad_uncertain_and_missing_measurements(self):
        config = self.load()
        for code, value, quality, expected in (
            (0x00300000, variant("Int16", -9), "good", -9),
            (0x40000000, variant("Double", 13.25), "bad", 13.25),
            (0x40000000, None, "bad", None),
            (0x80000000, object(), "bad", None),
            (0xC0000000, object(), "bad", None),
            (0x80320000, object(), "missing", None),
            (0x809B0480, object(), "missing", None),
            (0, variant("Null", None), "missing", None),
            (None, None, "missing", None),
        ):
            with self.subTest(code=code):
                row, debug = translate(config, config.nodes[0], data_value(value, status=code), ARRIVAL_NS)
                self.assertEqual((row["quality"], row["value"], debug["statusCode"]), (quality, expected, code or 0))

    def test_numeric_value_requires_a_supported_finite_scalar_and_exact_integer(self):
        config = self.load()
        for kind, value in (("Float", 6.25), ("UInt64", 2**63), ("SByte", -128), ("Int32", 0)):
            with self.subTest(kind=kind, value=value):
                row, _ = translate(config, config.nodes[0], data_value(variant(kind, value)), ARRIVAL_NS)
                self.assertEqual(row["value"], value)

        invalid = (variant("UInt64", 2**53 + 1), variant("Double", float("inf")), variant("Float", float("nan")),
                   variant("Boolean", False), variant("String", "DO_NOT_LEAK"), variant("ExtensionObject", object()),
                   variant("Double", [1.0], is_array=True), variant("Double", 1.0, dimensions=[1]),
                   variant("Double", None, is_array=True), variant("Double", (1.0,)))
        for value in invalid:
            with self.subTest(variant=value.VariantType.name), self.assertRaises(DataValueError) as error:
                translate(config, config.nodes[0], data_value(value, status=0x00300000), ARRIVAL_NS)
            self.assertEqual(error.exception.diagnostics["statusCode"], 0x00300000)
            self.assertNotIn("DO_NOT_LEAK", str(error.exception))

    def test_state_supports_boolean_mapping_and_strings(self):
        config = self.load()
        for kind, value, expected in (("Boolean", True, "closed"), ("Boolean", False, "open"),
                                      ("String", "verrouillé", "verrouillé"), ("String", None, None)):
            row, _ = translate(config, config.nodes[1], data_value(variant(kind, value)), ARRIVAL_NS)
            self.assertEqual(row["value"], expected)
        for value in (variant("Boolean", 1), variant("Int16", 1), variant("String", "DO_NOT_LEAK\x00")):
            with self.assertRaises(DataValueError) as error:
                translate(config, config.nodes[1], data_value(value), ARRIVAL_NS)
            self.assertNotIn("DO_NOT_LEAK", str(error.exception))


if __name__ == "__main__":
    unittest.main()
