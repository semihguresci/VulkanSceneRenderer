"""Serve the doorway IFC fixture's two simulated OPC UA readings on loopback."""

import asyncio
from datetime import datetime, timezone

from asyncua import Server, ua


async def run():
    server = Server()
    await server.init()
    server.set_endpoint("opc.tcp://127.0.0.1:4841/doorway/")
    server.set_security_policy([ua.SecurityPolicyType.NoSecurity])
    index = await server.register_namespace("urn:container:doorway")
    doorway = await server.nodes.objects.add_object(index, "Doorway")
    pressure = await doorway.add_variable(ua.NodeId("hydraulic-pressure", index), "Hydraulic pressure", 0.0)
    contact = await doorway.add_variable(ua.NodeId(101, index), "Door contact", False)

    # Variables are readable to subscribers. The simulator updates the server's address space locally.
    async with server:
        print("Doorway OPC UA server is listening on 127.0.0.1:4841", flush=True)
        sample = 0
        while True:
            opened = sample % 12 >= 6
            now = datetime.now(timezone.utc)
            for node, value in ((pressure, float(sample % 6) * 6.0), (contact, opened)):
                await server.write_attribute_value(node.nodeid, ua.DataValue(ua.Variant(value),
                                                                            SourceTimestamp=now,
                                                                            ServerTimestamp=now))
            await asyncio.sleep(0.5)
            sample += 1


if __name__ == "__main__":
    try:
        asyncio.run(run())
    except KeyboardInterrupt:
        pass
