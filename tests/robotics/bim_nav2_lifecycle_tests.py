#!/usr/bin/env python3
"""Exercise the Nav2 lifecycle handshake without a ROS installation."""

from collections import deque
from concurrent.futures import Future
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch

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


if __name__ == "__main__":
    unittest.main()
