#!/usr/bin/env python3
"""Exercise the Nav2 lifecycle handshake without a ROS installation."""

from collections import deque
from concurrent.futures import Future
import os
from pathlib import Path
import signal
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, call, patch

import bim_nav2_planner as planner


class Transition:
    TRANSITION_CONFIGURE = 1
    TRANSITION_ACTIVATE = 3


class State:
    PRIMARY_STATE_INACTIVE = 2
    PRIMARY_STATE_ACTIVE = 3
    TRANSITION_STATE_CONFIGURING = 10
    TRANSITION_STATE_ACTIVATING = 13


class ChangeState:
    class Request:
        def __init__(self):
            self.transition = SimpleNamespace(id=0)


class GetState:
    class Request:
        pass


class FakeExecutor:
    def __init__(self):
        self.now = 20.0
        self.responses = []

    def monotonic(self):
        return self.now

    def spin_once(self, *, timeout_sec):
        # A response wakes the executor before its full wait interval expires.
        if self.responses and self.responses[0][0] <= self.now + timeout_sec:
            self.now, future, result = self.responses.pop(0)
            if not future.cancelled():
                future.set_result(result)
        else:
            self.now += timeout_sec

    def respond(self, result):
        future = Future()
        if result is not None:
            self.responses.append((self.now + 0.02, future, result))
        return future


class FakeClient:
    def __init__(self, node, service_type, path):
        self.node = node
        self.service_type = service_type
        self.path = path
        self.pending = []

    def service_is_ready(self):
        return True

    def call_async(self, request):
        if not isinstance(request, self.service_type.Request):
            raise AssertionError(f"Wrong request type for {self.path}")
        future = self.node.executor.respond(self.node.response(request))
        self.pending.append(future)
        return future

    def remove_pending_request(self, future):
        self.pending.remove(future)
        future.cancel()


class FakeNode:
    def __init__(self, changes, states):
        self.executor = FakeExecutor()
        self.transition = None
        self.changes = changes
        self.states = {transition: deque(samples) for transition, samples in states.items()}
        self.change_calls = []
        self.state_calls = []
        self.clients = []
        self.destroyed_clients = []

    def create_client(self, service_type, path):
        client = FakeClient(self, service_type, path)
        self.clients.append(client)
        return client

    def destroy_client(self, client):
        self.destroyed_clients.append(client)

    def response(self, request):
        if isinstance(request, ChangeState.Request):
            self.transition = request.transition.id
            self.change_calls.append((self.transition, self.executor.now))
            success = self.changes[self.transition]
            return None if success is None else SimpleNamespace(success=success)

        samples = self.states[self.transition]
        state_id = samples.popleft() if samples else None
        self.state_calls.append((self.transition, state_id, self.executor.now))
        # Use a misleading label so only the exact primary state ID can pass.
        return None if state_id is None else SimpleNamespace(
            current_state=SimpleNamespace(id=state_id, label="active"))


CONFIGURE = Transition.TRANSITION_CONFIGURE
ACTIVATE = Transition.TRANSITION_ACTIVATE
INACTIVE = State.PRIMARY_STATE_INACTIVE
ACTIVE = State.PRIMARY_STATE_ACTIVE
CONFIGURING = State.TRANSITION_STATE_CONFIGURING
ACTIVATING = State.TRANSITION_STATE_ACTIVATING


class Nav2LifecycleTests(unittest.TestCase):
    def activate(self, node, deadline=32.0):
        messages = SimpleNamespace(State=State, Transition=Transition)
        services = SimpleNamespace(ChangeState=ChangeState, GetState=GetState)
        with patch.dict(sys.modules, {
            "lifecycle_msgs": SimpleNamespace(msg=messages, srv=services),
            "lifecycle_msgs.msg": messages,
            "lifecycle_msgs.srv": services,
        }), patch.object(planner, "time", node.executor):
            planner.activate(node, node.executor, deadline, {}, "controller_server")

    def assert_requests_and_cleanup(self, node, transitions):
        self.assertEqual([transition for transition, _ in node.change_calls], transitions)
        self.assertCountEqual([(client.service_type, client.path) for client in node.clients], [
            (ChangeState, "/controller_server/change_state"),
            (GetState, "/controller_server/get_state"),
        ])
        self.assertCountEqual(node.destroyed_clients, node.clients)
        for client in node.clients:
            self.assertTrue(all(future.done() for future in client.pending))

    def test_positive_responses_complete_without_state_queries(self):
        node = FakeNode({CONFIGURE: True, ACTIVATE: True}, {})
        start = node.executor.now
        self.activate(node)
        self.assert_requests_and_cleanup(node, [CONFIGURE, ACTIVATE])
        self.assertEqual(node.state_calls, [])
        self.assertLess(node.executor.now - start, 0.2)

    def test_explicit_rejection_stops_handshake(self):
        for change, phase in ((CONFIGURE, "configure"), (ACTIVATE, "activate")):
            with self.subTest(phase=phase):
                changes = {CONFIGURE: True, ACTIVATE: True}
                changes[change] = False
                node = FakeNode(changes, {})
                with self.assertRaisesRegex(ValueError, f"controller_server failed to {phase}"):
                    self.activate(node)
                sent = [CONFIGURE] if change == CONFIGURE else [CONFIGURE, ACTIVATE]
                self.assert_requests_and_cleanup(node, sent)
                self.assertEqual(node.state_calls, [])

    def test_lost_responses_recover_only_at_exact_target_states(self):
        node = FakeNode({CONFIGURE: None, ACTIVATE: None}, {
            CONFIGURE: [None, CONFIGURING, ACTIVE, INACTIVE],
            ACTIVATE: [ACTIVATING, INACTIVE, ACTIVE],
        })
        self.activate(node)
        self.assert_requests_and_cleanup(node, [CONFIGURE, ACTIVATE])
        self.assertEqual([(transition, state) for transition, state, _ in node.state_calls], [
            (CONFIGURE, None), (CONFIGURE, CONFIGURING), (CONFIGURE, ACTIVE), (CONFIGURE, INACTIVE),
            (ACTIVATE, ACTIVATING), (ACTIVATE, INACTIVE), (ACTIVATE, ACTIVE),
        ])
        for transition, sent in node.change_calls:
            first_query = next(now for phase, _, now in node.state_calls if phase == transition)
            self.assertGreaterEqual(first_query - sent, 0.5)

    def test_wrong_and_missing_state_responses_respect_original_deadline(self):
        node = FakeNode({CONFIGURE: None, ACTIVATE: None}, {
            CONFIGURE: [CONFIGURING, INACTIVE],
            ACTIVATE: [ACTIVATING, INACTIVE, None],
        })
        deadline = 25.5
        with self.assertRaisesRegex(RuntimeError, "Timed out waiting for controller_server to activate"):
            self.activate(node, deadline)
        self.assert_requests_and_cleanup(node, [CONFIGURE, ACTIVATE])
        self.assertTrue(any(phase == ACTIVATE for phase, _, _ in node.state_calls))
        self.assertTrue(all(now < deadline for _, _, now in node.state_calls))
        self.assertAlmostEqual(node.executor.now, deadline)


class ChildShutdownPolicyTests(unittest.TestCase):
    def test_ros_launch_gets_interrupt(self):
        process = Mock(pid=1234)
        process.poll.return_value = None
        with patch.object(planner, "_wait_child_group", return_value=True) as wait_group:
            planner._stop_posix_child(process, ["/opt/ros/jazzy/bin/ros2", "launch"])
        process.send_signal.assert_called_once_with(signal.SIGINT)
        wait_group.assert_called_once_with(process, 3)

    def test_exited_leader_still_requires_group_cleanup(self):
        process = Mock(pid=1234)
        process.poll.return_value = 0
        with patch.object(planner, "signal", SimpleNamespace(SIGTERM=15, SIGKILL=9)), \
                patch.object(planner, "_signal_child_group", return_value=True) as group_signal, \
                patch.object(planner, "_wait_child_group", return_value=False):
            planner._stop_posix_child(process, ["ros2", "launch"])
        process.send_signal.assert_not_called()
        self.assertEqual(group_signal.call_args_list, [call(process, 15), call(process, 9)])
        process.wait.assert_called_once_with(timeout=3)


_LAUNCH_FIXTURE = """
import fcntl
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

action, mode, directory = sys.argv[1:]
root = Path(directory)
if action == "leaf":
    if mode == "orphan":
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
    with (root / "leaf.lock").open("xb") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        (root / "leaf.pid").write_text(str(os.getpid()))
        while True:
            signal.pause()

leaf = subprocess.Popen([sys.executable, __file__, "leaf", mode, directory])
deadline = time.monotonic() + 5.0
while not (root / "leaf.pid").exists():
    if time.monotonic() >= deadline:
        leaf.kill()
        leaf.wait()
        raise SystemExit("fixture leaf did not start")
    time.sleep(.01)
if mode == "orphan":
    raise SystemExit(0)

def shutdown(signum, frame):
    leaf.terminate()
    leaf.wait(timeout=3)
    (root / "interrupt").write_text(str(signum))
    raise SystemExit(0)

signal.signal(signal.SIGINT, shutdown)
(root / "launch-ready").touch()
while True:
    signal.pause()
"""


@unittest.skipUnless(os.name == "posix", "requires POSIX sessions and process groups")
class PosixLaunchTreeTests(unittest.TestCase):
    def wait_for(self, condition, description, timeout=5.0):
        deadline = time.monotonic() + timeout
        while not condition():
            if time.monotonic() >= deadline:
                self.fail(description)
            time.sleep(.01)

    def leaf_stopped(self, root):
        import fcntl

        with (root / "leaf.lock").open("rb") as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                return False
            return True

    def check_launch(self, mode):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            launcher = root / "ros2"
            launcher.write_text("#!/usr/bin/env python3\n" + _LAUNCH_FIXTURE, encoding="utf-8")
            launcher.chmod(0o700)
            try:
                with planner.child_process([str(launcher), "launch", mode, directory], root / "launch.log", os.environ) as process:
                    if mode == "orphan":
                        self.assertEqual(process.wait(timeout=5), 0)
                    else:
                        self.wait_for((root / "launch-ready").is_file, "fixture launcher did not start")
                    self.assertFalse(self.leaf_stopped(root), "fixture leaf did not acquire its lock")
                if mode == "managed":
                    self.assertEqual((root / "interrupt").read_text(), str(signal.SIGINT))
                self.wait_for(lambda: self.leaf_stopped(root), "a descendant survived launch cleanup")
            finally:
                marker = root / "leaf.pid"
                if marker.is_file() and not self.leaf_stopped(root):
                    # Clean up only the test's leaf if the lifecycle helper fails.
                    try:
                        os.kill(int(marker.read_text()), signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    self.wait_for(lambda: self.leaf_stopped(root), "fixture leaf could not be cleaned up")

    def test_ros_launch_shuts_down_its_leaf_via_sigint(self):
        self.check_launch("managed")

    def test_resistant_leaf_is_reclaimed_after_leader_exits(self):
        self.check_launch("orphan")


if __name__ == "__main__":
    unittest.main()
