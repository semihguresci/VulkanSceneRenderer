# Monitor BIM equipment over OPC UA

`tools/bim_twin_opcua.py` monitors OPC UA Value attributes and sends typed
equipment observations through `BimRoboticsTwin ingest-stream`. The same
native session applies binding, duplicate, ordering and freshness rules to
live measurements and JSONL feeds. Open the recording in **BIM Equipment**
and enable **Follow JSON snapshots** to see it update. The client uses read
and subscription services. The renderer and native CLI can build and run without
Python or the OPC UA client library.

## Run the doorway example

Install the optional [asyncua client](https://pypi.org/project/asyncua/) in
your Python environment and build the twin CLI.

```powershell
python -m pip install 'asyncua>=2.1,<3'
cmake --build out/build/windows-release --target BimRoboticsTwin
```

Start the simulated door controller in a terminal. It serves read-only
pressure and contact nodes on loopback at port 4841.

```powershell
python -B examples/twin-opcua/doorway_server.py
```

Run the adapter from a second terminal with a new recording path.

```powershell
$fixture = 'tests/fixtures/robotics'
python -B tools/bim_twin_opcua.py --config examples/twin-opcua/doorway-opcua.json `
  --model "$fixture/doorway.ifc" --bindings "$fixture/doorway-equipment-bindings.json" `
  --tool out/build/windows-release/BimRoboticsTwin.exe --output out/doorway-opcua.json `
  --stale-after-ns 5000000000
```

Load the IFC and bindings in **BIM Equipment**, select the door and open
`out/doorway-opcua.json`. With **Follow JSON snapshots** enabled, the pressure
reading changes every half second and the contact changes every three seconds. Stop
the server to see readings age. Restarting it triggers a new subscription.
Ctrl+C stops monitoring, drains the adapter's local ingest queue and
publishes the accepted observations. [Equipment bindings and timeline replay](bim-twin-ingest.md#bind-equipment-channels)

## Configure a subscription

The `container.bim-twin-opcua` version 1 document has the following sections.

| Section | Configuration |
| --- | --- |
| `endpoint` | `url` is an `opc.tcp` address. Optional `timeoutSeconds` defaults to 4. `reconnectMinSeconds` and `reconnectMaxSeconds` bound exponential reconnect delays and default to 1 and 8. `applicationUri` can match the application certificate's URI. |
| `clock` | `observation` is `source`, `server` or `source-or-server`. `receipt` is `client-arrival` or `server`. |
| `subscription` | Optional `publishingIntervalMs` defaults to 250, and `queueCapacity` defaults to 256. The server may revise the publishing interval. |
| `nodes` | Each entry identifies a Value attribute by `namespaceUri`, `identifierType` and `identifier`. Use `numeric`, `string`, `guid` or `opaque` (base64 bytes). `source`, `channel` and `unit` must match one equipment binding. `samplingIntervalMs` defaults to the requested publishing interval. `monitorQueueSize` defaults to 8. The server may revise these requests. A Boolean state can use `trueValue` and `falseValue`, which default to `true` and `false` strings. |

Use the namespace URI advertised by the server, for example
`urn:container:doorway`. On every new session the client reads the server's
namespace array and builds new monitored NodeIds. Missing or ambiguous URIs
and rejected node subscriptions are reported with the affected node and
equipment channel. A rejected node can be investigated while the remaining
subscribed nodes continue to deliver data.

### Endpoint trust

Use the example's anonymous unsecured endpoint on loopback. For a deployed
endpoint, select `endpoint.security.mode` of `sign-and-encrypt` and verify
the server application certificate through a trusted channel before saving
it as `serverCertificate`. The client checks that exact certificate during
each connection. Configure `certificate` and `privateKey` for the client
application and authorize that client on the server. Certificate and key
paths are relative to the adapter configuration. The optional `policy`
defaults to `Basic256Sha256` and also accepts `Aes128Sha256RsaOaep` and
`Aes256Sha256RsaPss`. `sign` provides integrity for anonymous sessions.
Replace the configured pin when rotating the server certificate.

For username authentication set `usernameEnv` and optional `passwordEnv` to
environment variable names and use `sign-and-encrypt`. An encrypted private
key can use `privateKeyPasswordEnv`. The variables are read by the adapter
and omitted from the native child process environment. Grant the account
permission to read the namespace array and monitor the configured Value
attributes. A read-only server account is sufficient.

### Time, quality and recording

Every forwarded reading uses the `unix-epoch` clock. `source-or-server`
falls back to the server time when the source timestamp is absent.
`client-arrival` records UTC at adapter delivery. `server` uses the DataValue
server timestamp as receipt time and is useful for deterministic replay.
Both decoded DataValue timestamps, the status name and the full code are included in
the adapter receipt. Timestamps are represented as integer nanoseconds with
the microsecond resolution of the client's decoded UTC datetime. Keep the
participating clocks synchronized. If an explicitly selected timestamp is
missing or invalid, the adapter reports the DataValue and continues.
[OPC UA DataValue specification](https://reference.opcfoundation.org/specs/OPC-10000-4/7.11)

Good values use finite numeric scalars, strings or mapped Boolean states
according to the equipment binding. Integer readings must be representable
exactly as doubles. Bad values are ignored and produce a bad-quality
observation. `BadNoData`, `BadWaitingForInitialData` and good nulls produce
missing observations. Uncertain values produce bad-quality observations.
Arrays, unsupported scalar types and invalid timestamps produce actionable
receipts. The adapter reports local queue drops and reopens the subscription
if the client notification buffer overflows.

Use `--stale-after-ns` for the native freshness threshold and
`--checkpoint-interval` for the minimum number of seconds between recording
publications. A new process starts a new recording session. During a
disconnect the last checkpoint stays readable, and the adapter opens a new
session when the endpoint becomes available. Use a new output path when
starting the adapter again.

## Replay the local server test

The loopback test exercises initial values, updates, quality changes,
unsupported DataValues and a server restart that changes the namespace
index. It checks the live recording and compares the final recording with
equivalent native JSONL ingestion.

```powershell
python -B tests/validation/bim_twin_opcua_server_regression.py `
  --tool out/build/windows-release/BimRoboticsTwin.exe --output out/opcua-server-regression
```
