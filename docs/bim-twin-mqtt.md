# Subscribe to BIM equipment telemetry over MQTT

`tools/bim_twin_mqtt.py` subscribes to MQTT 5 topics and sends typed readings
to a local `BimRoboticsTwin ingest-stream` process. The twin ingest session
resolves the selected IFC occurrences and applies the same receipt ordering,
duplicate, quality, and freshness rules as JSONL ingestion. The adapter
publishes an atomic recording that **BIM Equipment** can open with **Follow
file** enabled. Python and the MQTT client are optional. The renderer and
the batch ingest CLI have their usual build and runtime dependencies.

## Run the doorway example

Use a local MQTT 5 broker such as [Eclipse Mosquitto](https://mosquitto.org/download/).
Install the optional [Paho Python client](https://eclipse.dev/paho/clients/python/)
in your Python environment and build the twin CLI.

```powershell
python -m pip install 'paho-mqtt>=2.1,<3'
cmake --build out/build/windows-release --target BimRoboticsTwin
```

In a first terminal, start the broker with the loopback configuration.

```powershell
mosquitto -c examples/twin-mqtt/loopback.conf
```

In a second terminal, start the subscriber with a new recording path.

```powershell
$fixture = 'tests/fixtures/robotics'
python -B tools/bim_twin_mqtt.py --config examples/twin-mqtt/doorway-mqtt.json `
  --model "$fixture/doorway.ifc" --bindings "$fixture/doorway-equipment-bindings.json" `
  --tool out/build/windows-release/BimRoboticsTwin.exe --output out/doorway-mqtt.json
```

After the subscriber reports `subscribed`, publish two readings from a third
terminal. Their timestamps are milliseconds in the example's gateway clock.

```powershell
'{"value":0,"quality":"good","sampleMs":1000,"receivedMs":1010,"unit":"kPa"}' |
  mosquitto_pub -V mqttv5 -h 127.0.0.1 -p 18883 -q 1 -t doorway/pressure -s
'{"value":"closed","quality":"good","sampleMs":1000,"receivedMs":1010}' |
  mosquitto_pub -V mqttv5 -h 127.0.0.1 -p 18883 -q 1 -t doorway/contact -s
```

Load the IFC and bindings in **BIM Equipment**, select the door, and open
`out/doorway-mqtt.json` with **Follow JSON snapshots** enabled. Publish later
readings using the same clock to see the values change. Stopping the broker lets the
readings age while the subscriber reconnects. Ctrl+C stops the subscriber,
drains its local queue, and publishes any remaining accepted readings.
[Equipment bindings and timeline replay](bim-twin-ingest.md#bind-equipment-channels)

## Configure a subscription

The `container.bim-twin-mqtt` version 1 document has the following sections.

| Section | Configuration |
| --- | --- |
| `broker` | `host`, `clientId`, optional `port`, `keepAliveSeconds`, `reconnectMinSeconds`, `reconnectMaxSeconds`, `cleanStart`, and `sessionExpirySeconds`. Set `tls` to an object to use TLS. Its optional `caFile` replaces system trust with the supplied CA file. `certFile` and `keyFile` support client identity. Paths are relative to the configuration file. Set `usernameEnv` and `passwordEnv` to environment variable names for broker authentication. |
| `clock` | Use `id: "unix-epoch"` and `receipt: "unix-epoch"` to timestamp arrival on the subscriber's system clock. Use `receipt: "payload"` with the gateway's clock ID when its payload already carries both timestamps. |
| `topics` | Each exact topic has a subscription `qos` and an equipment `source`, `channel`, and `unit` that agree with the binding file. `fields` maps JSON pointers for `value` and `timestamp`, with optional `quality` and `unit`. Payload receipt mode also requires `receivedTimestamp`. Use `timestampUnit` and optional `receivedTimestampUnit` of `ns`, `us`, `ms`, or `s`. |
| `limits` | `queueCapacity` and `maxPayloadBytes` bound the local queue. The client also advertises its packet size limit to the broker. |

Timestamps become exact integer nanoseconds. Both must be in the configured
clock domain. The subscriber checks the declared unit and the optional payload
unit against the binding, preserving the value in that unit. Use `good`,
`missing`, or `bad` for quality. An omitted quality field defaults to `good`.
Reload bindings by restarting the subscriber with a fresh recording path.

The subscriber resubscribes after reconnecting. `cleanStart` defaults to
true for the first connection. A positive `sessionExpirySeconds` requests a
persistent MQTT session. The adapter reports the broker's retained and DUP
flags on each delivery. The nested ingest disposition identifies a repeated
observation even when its packet has no DUP flag. Local queue overflow drops
incoming packets and reports their count. Configuration errors and malformed
payload receipts omit raw payloads and authentication values.

Use `--stale-after-ns` to change the freshness window and
`--checkpoint-interval` to change the minimum publication interval. Each run
starts a new in-memory ingest session. When it reaches the twin recorder's
stream limits, the last published checkpoint remains available. Use a new
output path to start another session.

## Replay the local broker test

The test starts Mosquitto on a throwaway loopback port, sends retained and
repeated readings, stops and restarts the broker, and checks the recording
while the subscriber is still running. It compares the final recording and
sampled values with an equivalent native JSONL ingest.

```powershell
python -B tests/validation/bim_twin_mqtt_broker_regression.py `
  --tool out/build/windows-release/BimRoboticsTwin.exe --broker mosquitto `
  --output out/mqtt-broker-regression
```
