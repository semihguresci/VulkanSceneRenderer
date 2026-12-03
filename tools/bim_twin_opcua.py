"""Read OPC UA equipment observations into the BIM twin ingest stream."""

import argparse
import asyncio
from base64 import b64encode
from collections import defaultdict
from dataclasses import dataclass
import json
import logging
import os
from pathlib import Path
import signal
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

from bim_twin_adapter import AdapterError, CHECKPOINT, IngestStream, START_TIMEOUT, positive_number, uint64
from bim_twin_adapter_config import ConfigError
from bim_twin_opcua_config import DataValueError, load_config, translate


def emit(kind, **fields):
    print(json.dumps({"schema": "container.bim-twin-opcua-status", "version": 1, "kind": kind, **fields},
                     separators=(",", ":"), allow_nan=False), flush=True)


def node_fields(item, connection, index=None):
    identifier = item.identifier
    if item.identifier_type == "guid":
        identifier = str(identifier)
    elif item.identifier_type == "opaque":
        identifier = b64encode(identifier).decode("ascii")
    return {"connection": connection, "namespaceIndex": index, "namespaceUri": item.namespace_uri,
            "identifierType": item.identifier_type, "identifier": identifier, "source": item.source,
            "channel": item.channel}


def credentials(endpoint):
    names = (endpoint.username_env, endpoint.password_env,
             endpoint.security.private_key_password_env if endpoint.security else None)
    values = tuple(os.environ.get(name) if name else None for name in names)
    if any(name and not value for name, value in zip(names, values)):
        raise ConfigError("Set the environment variables named in the OPC UA endpoint configuration.")
    return names, values


@dataclass(frozen=True)
class Packet:
    item: object
    data_value: object
    received_ns: int
    connection: int
    namespace_index: int


class Inbox:
    def __init__(self, capacity):
        self.packets = asyncio.Queue(maxsize=capacity)
        self.dropped = 0
        self.reported = 0

    def add(self, packet):
        try:
            self.packets.put_nowait(packet)
        except asyncio.QueueFull:
            self.dropped += 1

    def report(self):
        if self.reported != self.dropped:
            emit("queue-overflow", droppedPackets=self.dropped - self.reported, totalDroppedPackets=self.dropped,
                 detail="Increase queueCapacity or reduce the subscription notification rate.")
            self.reported = self.dropped


class SubscriptionReader:
    def __init__(self, config, auth, inbox):
        # The renderer and pure config tests do not import the optional UA client.
        try:
            from asyncua import Client, ua
            from asyncua.common.subscription import DataChangeEvent, OverflowPolicy, StatusChangeEvent
            from asyncua.crypto import security_policies
            from cryptography.exceptions import InvalidSignature
        except ImportError as error:
            raise AdapterError("Install asyncua>=2.1,<3 to run the OPC UA adapter.") from error

        self.Client, self.ua, self.security_policies = Client, ua, security_policies
        self.data_change, self.status_change = DataChangeEvent, StatusChangeEvent
        self.overflow_policy = OverflowPolicy.DISCONNECT
        self.connection_errors = (OSError, asyncio.TimeoutError, ua.UaError, InvalidSignature, StopAsyncIteration)
        self.config, self.auth, self.inbox = config, auth, inbox
        self.connection = 0
        self.indices = {}

    async def create_client(self, endpoint):
        client = self.Client(endpoint.url, timeout=endpoint.timeout_seconds)
        client.name = "BIM twin OPC UA adapter"
        if endpoint.application_uri:
            client.application_uri = endpoint.application_uri
        username, password, key_password = self.auth
        if username is not None:
            client.set_user(username)
            client.set_password(password)
        if endpoint.security:
            security = endpoint.security
            policy = getattr(self.security_policies, f"SecurityPolicy{security.policy}")
            modes = self.ua.MessageSecurityMode
            mode = modes.Sign if security.mode == "sign" else modes.SignAndEncrypt
            try:
                await client.set_security(policy, security.certificate, security.private_key,
                                          private_key_password=key_password, server_certificate=security.server_certificate,
                                          mode=mode)
            except (OSError, ValueError, TypeError) as error:
                raise ConfigError("Could not load the OPC UA application certificate, private key or pinned server certificate.") from error
        return client

    def describe_error(self, error):
        if isinstance(error, self.ua.UaStatusCodeError):
            return {"statusCode": error.code, "reason": self.ua.StatusCode(error.code).name}
        return {"reason": type(error).__name__}

    async def monitor(self, client, subscription):
        ua = self.ua
        node_types = {"numeric": ua.NodeIdType.Numeric, "string": ua.NodeIdType.String,
                      "guid": ua.NodeIdType.Guid, "opaque": ua.NodeIdType.ByteString}
        indices = defaultdict(list)
        for index, uri in enumerate(await client.get_namespace_array()):
            indices[uri].append(index)
        groups = defaultdict(list)
        for item in self.config.nodes:
            matches = indices[item.namespace_uri]
            if len(matches) != 1 or matches[0] > 65535:
                emit("node-unresolved", **node_fields(item, self.connection),
                     detail="Expected exactly one usable server namespace index for this URI.")
                continue
            node = client.get_node(ua.NodeId(item.identifier, matches[0], node_types[item.identifier_type]))
            groups[item.sampling_interval_ms, item.monitor_queue_size].append((node, item))

        monitored = {}
        previous_indices = self.indices.copy()
        for (interval, queue_size), group in groups.items():
            statuses = await subscription.subscribe_data_change([node for node, _ in group], queuesize=queue_size,
                                                                sampling_interval=interval)
            if len(statuses) != len(group):
                raise ua.UaError("Unexpected monitored item response count")
            for (node, item), status in zip(group, statuses):
                index = node.nodeid.NamespaceIndex
                fields = node_fields(item, self.connection, index)
                if isinstance(status, ua.StatusCode):
                    emit("node-rejected", **fields, statusCode=status.value, reason=status.name,
                         detail="Check the NodeId, Value attribute and server read permissions.")
                    continue
                previous = previous_indices.get(item.namespace_uri)
                self.indices[item.namespace_uri] = index
                monitored[node.nodeid] = item
                emit("monitored", **fields, samplingIntervalMs=interval, previousNamespaceIndex=previous)
        return monitored

    async def receive(self, client, lost):
        config, ua = self.config, self.ua
        params = ua.CreateSubscriptionParameters()
        params.RequestedPublishingInterval = config.publishing_interval_ms
        params.RequestedMaxKeepAliveCount = client.get_keepalive_count(config.publishing_interval_ms)
        params.RequestedLifetimeCount = max(100, 3 * params.RequestedMaxKeepAliveCount)
        params.MaxNotificationsPerPublish = config.queue_capacity
        params.PublishingEnabled = False
        subscription = await client.create_subscription(params, queue_maxsize=config.queue_capacity,
                                                         overflow=self.overflow_policy)

        def overflow():
            self.inbox.dropped += 1
            lost.set()

        subscription.set_overflow_disconnect_handler(overflow)
        monitored = await self.monitor(client, subscription)
        for status in await subscription.set_publishing_mode(True):
            status.check()
        emit("subscribed", connection=self.connection, monitoredItems=len(monitored))
        drain_limit = config.queue_capacity
        while True:
            if lost.is_set():
                # Bound teardown if the server still publishes after a local overflow.
                if drain_limit == 0:
                    break
                drain_limit -= 1
            event = await subscription.next_event(timeout=0.25)
            if event is None and lost.is_set():
                break
            if isinstance(event, self.data_change):
                node_id = event.node.nodeid
                self.inbox.add(Packet(monitored[node_id], event.data.monitored_item.Value, time.time_ns(),
                                      self.connection, node_id.NamespaceIndex))
            elif isinstance(event, self.status_change) and not event.notification.Status.is_good():
                status = event.notification.Status
                emit("subscription-status", connection=self.connection, statusCode=status.value, reason=status.name)
                break

    async def run(self):
        endpoint = self.config.endpoint
        delay = endpoint.reconnect_min_seconds
        while True:
            client = await self.create_client(endpoint)
            lost = asyncio.Event()
            connected = False

            async def connection_lost(_error):
                lost.set()

            client.connection_lost_callback = connection_lost
            try:
                await client.connect(auto_reconnect=False)
                connected = True
                self.connection += 1
                delay = endpoint.reconnect_min_seconds
                emit("connected", connection=self.connection)
                await self.receive(client, lost)
                emit("disconnected", connection=self.connection)
            except self.connection_errors as error:
                emit("disconnected" if connected else "connect-failed", connection=self.connection,
                     retrySeconds=delay, **self.describe_error(error),
                     detail="Check the endpoint, the configured server certificate and the UA account permissions.")
            finally:
                await client.disconnect()
            await asyncio.sleep(delay)
            delay = min(delay * 2, endpoint.reconnect_max_seconds)


async def process_packet(packet, config, engine):
    fields = node_fields(packet.item, packet.connection, packet.namespace_index)
    try:
        row, diagnostics = translate(config, packet.item, packet.data_value, packet.received_ns)
    except DataValueError as error:
        diagnostics = error.diagnostics
        receipt = {"disposition": "unsupported-datavalue", "detail": str(error)}
    else:
        response = await asyncio.to_thread(engine.request, row, "receipt")
        receipt = response.get("receipt")
        if not isinstance(receipt, dict) or not isinstance(receipt.get("disposition"), str):
            raise AdapterError("Twin ingest returned an invalid observation receipt.")
    status = getattr(packet.data_value, "StatusCode", None)
    emit("receipt", **fields, **diagnostics, statusName=getattr(status, "name", None), receipt=receipt)
    return receipt["disposition"] in {"accepted", "accepted-out-of-order"}


async def consume(args, config, engine, inbox):
    deadline = time.monotonic() + args.checkpoint_interval
    changed = False
    while True:
        try:
            packet = await asyncio.wait_for(inbox.packets.get(), timeout=0.1)
        except asyncio.TimeoutError:
            pass
        else:
            if packet is None:
                return
            changed |= await process_packet(packet, config, engine)
        inbox.report()
        if changed and time.monotonic() >= deadline:
            result = await asyncio.to_thread(engine.request, CHECKPOINT, "checkpoint")
            emit("checkpoint", eventCount=result["eventCount"], published=result["published"])
            changed = False
            deadline = time.monotonic() + args.checkpoint_interval


async def run_session(args, config, bindings, stopped):
    names, auth = credentials(config.endpoint)
    inbox = Inbox(config.queue_capacity)
    reader = SubscriptionReader(config, auth, inbox)
    arguments = [args.tool, "ingest-stream", args.model, args.output, config.source_namespace, config.clock_id,
                 "--equipment-bindings", bindings, "--stale-after-ns", args.stale_after_ns]
    if args.metres_per_renderer_unit is not None:
        arguments.extend(("--metres-per-renderer-unit", args.metres_per_renderer_unit))
    engine = IngestStream(arguments, names)
    try:
        await asyncio.to_thread(engine.receive, "ready", START_TIMEOUT)
        if stopped.is_set():
            return
        timer = asyncio.get_running_loop().call_later(args.duration, stopped.set) if args.duration else None
        producer = asyncio.create_task(reader.run())
        consumer = asyncio.create_task(consume(args, config, engine, inbox))
        stop = asyncio.create_task(stopped.wait())
        try:
            done, _ = await asyncio.wait((producer, consumer, stop), return_when=asyncio.FIRST_COMPLETED)
            if consumer in done:
                await consumer
            producer.cancel()
            await asyncio.gather(producer, return_exceptions=True)
            # The ingest actor can fail while draining a full queue. Observe its
            # completion before waiting on a producer-side queue operation.
            sentinel = asyncio.create_task(inbox.packets.put(None))
            try:
                await asyncio.wait((sentinel, consumer), return_when=asyncio.FIRST_COMPLETED)
                await consumer
            finally:
                sentinel.cancel()
                await asyncio.gather(sentinel, return_exceptions=True)
            inbox.report()
            result = await asyncio.to_thread(engine.finish)
            emit("closed", eventCount=result["eventCount"], published=result["published"], droppedPackets=inbox.dropped)
            if producer in done:
                await producer
        finally:
            if timer:
                timer.cancel()
            for task in (producer, consumer, stop):
                task.cancel()
            await asyncio.gather(producer, consumer, stop, return_exceptions=True)
    finally:
        await asyncio.to_thread(engine.close)


async def run(args):
    config = load_config(args.config, args.bindings)
    logging.getLogger("asyncua").setLevel(logging.CRITICAL + 1)
    stopped = asyncio.Event()
    loop = asyncio.get_running_loop()

    def stop(_signal, _frame):
        loop.call_soon_threadsafe(stopped.set)

    signals = [signal.SIGINT, signal.SIGTERM]
    if hasattr(signal, "SIGBREAK"):
        signals.append(signal.SIGBREAK)
    previous = {sig: signal.signal(sig, stop) for sig in signals}
    try:
        with TemporaryDirectory(prefix="bim-twin-opcua-") as temporary:
            bindings = Path(temporary) / "bindings.json"
            bindings.write_bytes(config.binding_bytes)
            await run_session(args, config, bindings, stopped)
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", required=True, type=Path, help="version 1 OPC UA subscription configuration")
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

    try:
        asyncio.run(run(args))
    except BrokenPipeError:
        return 1
    except (AdapterError, ConfigError, OSError, subprocess.SubprocessError) as error:
        emit("error", detail=str(error))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
