#!/usr/bin/env python3
"""Verify the native viewer against snapshots written by a real ROS 2 graph."""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import struct
import time

from live_camera_rtsp_runtime_regression import await_telemetry, read_telemetry, require, start, write_json


def graph_snapshot(path):
    payload = path.read_bytes()
    require(len(payload) >= 12 and payload[:8] == b"VSRCAM1\0", "Invalid graph snapshot signature")
    header_end = 12 + struct.unpack_from("<I", payload, 8)[0]
    metadata = json.loads(payload[12:header_end])
    require(metadata["schema"] == "container.ros-camera-snapshot", "Unexpected graph snapshot schema")
    require(metadata["version"] == 1 and metadata["encoding"] == "rgb8", "Unsupported graph fixture")
    width, height = metadata["width"], metadata["height"]
    require(width > 0 and height > 0 and len(payload) - header_end == 3 * width * height, "Invalid RGB bytes")
    center = header_end + 3 * ((height // 2) * width + width // 2)
    return payload, metadata, list(payload[center:center + 3])


def publish_snapshot(path, payload):
    staged = path.with_suffix(".tmp")
    staged.write_bytes(payload)
    os.replace(staged, path)


def check_snapshot(feed, metadata, rgb, publish_started):
    stamp = metadata["acquisitionStamp"]
    require((feed["width"], feed["height"]) == (metadata["width"], metadata["height"]), "ROS image layout differs")
    require(feed["centerRgb"] == rgb, f"Native RGB differs from the ROS graph snapshot pixel {rgb}")
    require(feed["opticalFrame"] == metadata["opticalFrame"], "ROS optical frame was lost")
    require(feed["calibrationId"] == metadata["calibrationId"], "ROS calibration identity differs")
    require(
        feed["acquisition"] == {
            "clock": "ros",
            "nanoseconds": stamp["seconds"] * 1_000_000_000 + stamp["nanoseconds"],
            "source": "rosHeader",
        },
        "ROS acquisition time changed during handoff",
    )
    require(feed["pts"] is None and feed["timeBase"] is None, "A ROS snapshot reported media PTS")
    require(feed["adapterReceiveUnixNs"] == metadata["receivedUnixNanoseconds"], "ROS adapter receive time differs")
    require(
        feed["receiveSource"] == "snapshotRead" and publish_started <= feed["hostReceiveUnixNs"] <= time.time_ns(),
        "Native host receipt did not record the local snapshot read",
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", type=Path, required=True)
    parser.add_argument("--first", type=Path, required=True, help="First output saved by the real ROS graph")
    parser.add_argument("--last", type=Path, required=True, help="Later output from the same real ROS graph")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    driver = args.renderer.resolve(strict=True)
    first, second = graph_snapshot(args.first), graph_snapshot(args.last)
    initial, updated = first[1], second[1]
    for key in ["robotId", "cameraId", "session", "opticalFrame"]:
        require(initial[key] == updated[key], f"Both graph outputs must use the same {key}")
    require(updated["sequence"] > initial["sequence"], "Second publisher output did not advance")
    require(first[2] != second[2], "ROS fixture must publish a visibly different second frame")

    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    snapshot = output / "ros-camera.bin"
    config = output / "live-cameras.json"
    telemetry = output / "native-telemetry.jsonl"
    identity = initial["robotId"], initial["cameraId"]
    write_json(config, {
        "version": 1,
        "feeds": [{
            "robotId": identity[0],
            "cameraId": identity[1],
            "source": "ros2",
            "snapshot": snapshot.name,
            "opticalFrame": initial["opticalFrame"],
            "staleMs": 900,
        }],
    })

    with ExitStack() as stack:
        child = start(stack, output, "native", [driver, "--probe-live-cameras", config, "10", telemetry])

        def find(test, description):
            elapsed, feeds = await_telemetry(
                child, telemetry, lambda row: test(row[0], row[1][identity]),
                description, identities=(identity,),
            )
            return elapsed, feeds[identity]

        _, waiting = find(
            lambda _, feed: feed["state"] == "waiting" and feed["stale"] and feed["frames"] == 0,
            "a ROS source waiting for its first snapshot",
        )
        publish_started = time.time_ns()
        publish_snapshot(snapshot, first[0])
        first_elapsed, first_feed = find(
            lambda _, feed: feed["state"] == "live" and not feed["stale"] and feed["frames"] == 1,
            "the first real ROS graph frame",
        )
        check_snapshot(first_feed, initial, first[2], publish_started)
        require(first_feed["sourceDrops"] == initial["droppedImages"], "Initial ROS source drops differ")
        stale_elapsed, stale = find(
            lambda elapsed, feed: elapsed > first_elapsed and feed["stale"] and feed["frames"] == 1,
            "a retained ROS frame aging out without another publication",
        )
        require(stale["ageMs"] >= 900, "ROS snapshot marked stale earlier than its stated freshness policy")
        require(stale["acquisition"] == first_feed["acquisition"], "Stale image lost its acquisition stamp")
        publish_snapshot(snapshot, first[0])
        _, duplicate = find(
            lambda elapsed, feed: elapsed >= stale_elapsed + 350 and feed["stale"] and feed["frames"] == 1,
            "an exact repeated ROS frame remaining stale",
        )
        require(duplicate["hostReceiveUnixNs"] == first_feed["hostReceiveUnixNs"], "Repeated frame created a receipt")

        locked_snapshot = None
        if os.name == "nt":
            from bim_equipment_windows_runtime_regression import deny_snapshot_reads

            pending = snapshot.with_suffix(".pending")
            pending.write_bytes(second[0])
            require(pending.stat().st_mtime_ns != snapshot.stat().st_mtime_ns,
                    "The locked snapshot must advance the publication timestamp")
            with deny_snapshot_reads(pending):
                os.replace(pending, snapshot)
                publication = snapshot.stat()
                waiting_ms, locked_feed = find(
                    lambda elapsed, feed: elapsed > stale_elapsed and feed["state"] == "waiting" and feed["frames"] == 1
                    and feed["detail"] in ("The configured ROS snapshot could not be read.",
                                           "Waiting for a valid ROS snapshot with the configured camera identity."),
                    "the native ROS reader to observe the Windows sharing lock",
                )
                require(locked_feed["centerRgb"] == first[2]
                        and locked_feed["hostReceiveUnixNs"] == first_feed["hostReceiveUnixNs"]
                        and locked_feed["sourceDrops"] == first_feed["sourceDrops"],
                        "The locked publication changed the last good frame or counters")
                publish_started = time.time_ns()
            require(snapshot.stat().st_mtime_ns == publication.st_mtime_ns and snapshot.read_bytes() == second[0],
                    "Releasing the lock must leave the published snapshot bytes and timestamp unchanged")
            locked_snapshot = {"waitingMs": waiting_ms, "feed": locked_feed, "mtimeNanoseconds": publication.st_mtime_ns}
        else:
            publish_started = time.time_ns()
            publish_snapshot(snapshot, second[0])
        last_elapsed, last_feed = find(
            lambda elapsed, feed: elapsed > stale_elapsed
            and feed["state"] == "live" and not feed["stale"] and feed["frames"] == 2,
            "the same ROS graph frame after releasing the sharing lock" if locked_snapshot
            else "a later real ROS graph frame after the stale interval",
        )
        check_snapshot(last_feed, updated, second[2], publish_started)
        require(last_feed["hostReceiveUnixNs"] > first_feed["hostReceiveUnixNs"], "Second host receipt did not advance")
        expected_drops = updated["droppedImages"] + updated["sequence"] - initial["sequence"] - 1
        require(last_feed["sourceDrops"] == expected_drops, "ROS source drop count omitted an adapter or sequence gap")
        if initial["calibrationId"] != updated["calibrationId"]:
            require(last_feed["generation"] > first_feed["generation"], "Updated ROS calibration retained an old generation")
        require(child.wait(timeout=12) == 0, "Native ROS camera probe returned an error")
        if locked_snapshot:
            recovered = [feeds[identity] for elapsed, feeds in read_telemetry(telemetry, (identity,))
                         if elapsed >= last_elapsed]
            require(recovered and all(feed["frames"] == 2 and feed["hostReceiveUnixNs"] == last_feed["hostReceiveUnixNs"]
                                      and feed["sourceDrops"] == expected_drops for feed in recovered),
                    "The unlocked snapshot was accepted more than once or changed the source counters")

        old_telemetry = output / "native-preexisting-telemetry.jsonl"
        aged = time.time_ns() - 3_000_000_000
        os.utime(snapshot, ns=(aged, aged))
        restart = start(stack, output, "native-preexisting", [
            driver, "--probe-live-cameras", config, "2", old_telemetry,
        ])
        require(restart.wait(timeout=5) == 0, "Native ROS restart returned an error")
        old_feeds = [row[1][identity] for row in read_telemetry(old_telemetry, (identity,))]
        require(old_feeds and all(feed["stale"] for feed in old_feeds), "Restart presented an old snapshot as fresh")
        require(old_feeds[-1]["frames"] == 1 and old_feeds[-1]["ageMs"] >= 3000, "Restart did not preserve snapshot age")

    write_json(output / "result.json", {
        "waiting": waiting,
        "firstLiveMs": first_elapsed,
        "firstLive": first_feed,
        "firstStaleMs": stale_elapsed,
        "firstStale": stale,
        "lastLiveMs": last_elapsed,
        "lastLive": last_feed,
        "preexisting": old_feeds[-1],
        **({"lockedSnapshot": locked_snapshot} if locked_snapshot else {}),
    })
    print(f"Native ROS camera regression passed. Evidence written to {output}")


if __name__ == "__main__":
    main()
