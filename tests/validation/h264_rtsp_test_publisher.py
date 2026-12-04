"""Loopback RTSP/TCP fixture that publishes exactly the supplied H.264 NALs."""

import base64
import re
import socket
import socketserver
import struct
import time

from live_camera_rtsp_runtime_regression import require


CLOCK = 90_000
_SSRC = 0x12345678
_TIMESTAMP = 200_000
_SEQUENCE = 45_000
_SESSION = "72356321"
_PAYLOAD = 96


def _stap_a(nals):
    # One single-time aggregation packet per access unit (RFC 6184 §5.7.1).
    header = max(nal[0] & 0x60 for nal in nals) | 24
    payload = bytes([header]) + b"".join(struct.pack("!H", len(nal)) + nal for nal in nals)
    require(len(payload) < 1400, f"Fixture access unit exceeds the RTP payload budget: {len(payload)} bytes")
    return payload


def _interleaved(channel, packet):
    return struct.pack("!BBH", 0x24, channel, len(packet)) + packet


def _sender_report(timestamp, packets, octets, *, bye):
    seconds, fraction = divmod(time.time_ns(), 1_000_000_000)
    sender = struct.pack("!BBHIIIIII", 0x80, 200, 6, _SSRC, seconds + 2_208_988_800,
                         (fraction << 32) // 1_000_000_000, timestamp, packets, octets)
    cname = b"container-rtsp-fixture"
    description = struct.pack("!IBB", _SSRC, 1, len(cname)) + cname + b"\0"
    description += b"\0" * (-len(description) % 4)
    sdes = struct.pack("!BBH", 0x81, 202, len(description) // 4) + description
    return sender + sdes + (struct.pack("!BBHI", 0x81, 203, 1, _SSRC) if bye else b"")


class H264RtspTestPublisher(socketserver.TCPServer):
    timeout = 15

    def __init__(self, access_units, rate):
        require(rate > 0 and CLOCK % rate == 0, f"Invalid RTP fixture frame rate: {rate}")
        self.payloads = [_stap_a(nals) for nals in access_units]
        sps, pps = [nal for nal in access_units[0] if nal[0] & 31 in (7, 8)]
        require(sps[0] & 31 == 7 and pps[0] & 31 == 8, "The first access unit must announce SPS and PPS")
        parameters = ",".join(base64.b64encode(nal).decode("ascii") for nal in (sps, pps))
        self.sdp = ("v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=Deterministic H.264 RTSP fixture\r\n"
                    "c=IN IP4 127.0.0.1\r\nt=0 0\r\na=control:*\r\n"
                    f"m=video 0 RTP/AVP {_PAYLOAD}\r\na=rtpmap:{_PAYLOAD} H264/{CLOCK}\r\n"
                    f"a=fmtp:{_PAYLOAD} packetization-mode=1;profile-level-id={sps[1:4].hex()};"
                    f"sprop-parameter-sets={parameters}\r\na=control:trackID=0\r\n").encode("ascii")
        super().__init__(("127.0.0.1", 0), _RtspHandler)
        self.url = f"rtsp://127.0.0.1:{self.server_address[1]}/fixture"
        self.rate = rate
        self.trace = {"control": [], "sentAccessUnits": 0}


class _RtspHandler(socketserver.StreamRequestHandler):
    def respond(self, cseq, headers=(), body=b""):
        lines = ["RTSP/1.0 200 OK", f"CSeq: {cseq}", *headers]
        if body:
            lines.append(f"Content-Length: {len(body)}")
        self.request.sendall(("\r\n".join(lines) + "\r\n\r\n").encode("ascii") + body)

    def handle(self):
        self.request.settimeout(15)
        channel = None
        trace = self.server.trace
        try:
            while (line := self.rfile.readline()):
                method, _, protocol = line.decode("ascii").strip().split(" ")
                require(protocol == "RTSP/1.0", protocol)
                headers = {}
                while (line := self.rfile.readline()) not in (b"\r\n", b""):
                    field, value = line.decode("ascii").rstrip().split(":", 1)
                    headers[field.lower()] = value.strip()
                cseq = headers["cseq"]
                trace["control"].append(method)
                if method == "OPTIONS":
                    self.respond(cseq, ["Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN"])
                elif method == "DESCRIBE":
                    self.respond(cseq, [f"Content-Base: {self.server.url}/", "Content-Type: application/sdp"], self.server.sdp)
                elif method == "SETUP":
                    transport = headers["transport"]
                    match = re.search(r"interleaved=(\d+)-(\d+)", transport)
                    require("RTP/AVP/TCP" in transport and match is not None, transport)
                    channel = int(match[1])
                    require(int(match[2]) == channel + 1, transport)
                    self.respond(cseq, [f"Session: {_SESSION};timeout=60",
                                       f"Transport: RTP/AVP/TCP;unicast;interleaved={channel}-{channel + 1};ssrc={_SSRC:08X}"])
                elif method == "PLAY":
                    require(channel is not None and headers.get("session") == _SESSION, str(headers))
                    self.respond(cseq, [f"Session: {_SESSION}", "Range: npt=0.000-",
                                       f"RTP-Info: url={self.server.url}/trackID=0;seq={_SEQUENCE};rtptime={_TIMESTAMP}"])
                    self.stream(channel)
                    return
                else:
                    raise AssertionError(f"Unexpected RTSP method {method}")
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError) as error:
            trace["peerClosed"] = str(error)
        except Exception as error:
            trace["serverError"] = repr(error)

    def stream(self, channel):
        rate = self.server.rate
        step = CLOCK // rate
        start = time.monotonic() + 0.08
        octets = 0
        for index, payload in enumerate(self.server.payloads):
            delay = start + index / rate - time.monotonic()
            if delay > 0:
                time.sleep(delay)
            timestamp = _TIMESTAMP + index * step
            header = struct.pack("!BBHII", 0x80, 0x80 | _PAYLOAD, _SEQUENCE + index, timestamp, _SSRC)
            self.request.sendall(_interleaved(channel, header + payload))
            self.server.trace["sentAccessUnits"] = index + 1
            octets += len(payload)
            if index % (3 * rate) == 0:
                self.request.sendall(_interleaved(channel + 1, _sender_report(timestamp, index + 1, octets, bye=False)))
        time.sleep(1 / rate)
        self.request.sendall(_interleaved(channel + 1, _sender_report(timestamp, index + 1, octets, bye=True)))
        self.request.shutdown(socket.SHUT_WR)
        # Drain the peer's RTCP and give the client time to consume its last picture.
        self.request.settimeout(0.5)
        try:
            while self.request.recv(4096):
                pass
        except TimeoutError:
            pass
