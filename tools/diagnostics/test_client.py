#!/usr/bin/env python3
"""Minimal Fluent Display protocol test client (Phase 2 harness).

Connects to a Fluent Display host, starts a stream, receives RTP packets on UDP,
validates packetization and prints statistics. Used for host self-tests and CI.
"""
import argparse
import json
import select
import socket
import struct
import sys
import time


def send_msg(sock: socket.socket, obj: dict) -> None:
    data = json.dumps(obj).encode("utf-8")
    sock.sendall(struct.pack(">I", len(data)) + data)


class ControlReader:
    def __init__(self, sock: socket.socket):
        self.sock = sock
        self.buffer = bytearray()

    def read_messages(self, timeout: float):
        end = time.time() + timeout
        messages = []
        while time.time() < end:
            remaining = max(0.0, end - time.time())
            ready, _, _ = select.select([self.sock], [], [], min(remaining, 0.1))
            if ready:
                chunk = self.sock.recv(65536)
                if not chunk:
                    break
                self.buffer.extend(chunk)
            while len(self.buffer) >= 4:
                length = struct.unpack(">I", self.buffer[:4])[0]
                if len(self.buffer) < 4 + length:
                    break
                payload = bytes(self.buffer[4:4 + length])
                del self.buffer[:4 + length]
                messages.append(json.loads(payload.decode("utf-8")))
        return messages


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=47800)
    parser.add_argument("--seconds", type=float, default=3.0)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=720)
    parser.add_argument("--fps", type=int, default=60)
    parser.add_argument("--codec", default="h264")
    parser.add_argument("--bitrate", type=int, default=8000)
    parser.add_argument("--max-bitrate", type=int, default=12000)
    parser.add_argument("--no-stop", action="store_true")
    parser.add_argument("--pin", default="")
    parser.add_argument("--token", default="")
    args = parser.parse_args()

    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind(("0.0.0.0", 0))
    udp.setblocking(False)
    udp_port = udp.getsockname()[1]
    print(f"UDP port: {udp_port}")

    tcp = socket.create_connection((args.host, args.port), timeout=5)
    tcp.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    reader = ControlReader(tcp)

    hello = {"type": "hello", "protocol": 1, "clientName": "PyTest", "clientId": "py-test", "udpPort": udp_port}
    if args.pin:
        hello["pairingPin"] = args.pin
    if args.token:
        hello["token"] = args.token
    send_msg(tcp, hello)
    msgs = reader.read_messages(1.5)
    for m in msgs:
        print("<-", m)
    welcome = next((m for m in msgs if m.get("type") == "welcome"), None)
    if not welcome:
        print("FAIL: no welcome")
        return 1
    if welcome.get("token"):
        print(f"PAIRED_TOKEN={welcome['token']}")
    if args.codec not in welcome.get("supportedCodecs", []):
        print(f"FAIL: codec {args.codec} not supported: {welcome.get('supportedCodecs')}")
        return 1

    send_msg(tcp, {"type": "start", "width": args.width, "height": args.height, "fps": args.fps,
                   "codec": args.codec, "bitrateKbps": args.bitrate, "maxBitrateKbps": args.max_bitrate})
    streaming = None
    end = time.time() + 10
    while time.time() < end and streaming is None:
        for m in reader.read_messages(0.2):
            print("<-", m)
            if m.get("type") == "error":
                return 1
            if m.get("type") == "streaming":
                streaming = m
    if not streaming:
        print("FAIL: no streaming message")
        return 1

    stats = {"packets": 0, "bytes": 0, "frames": 0, "key_nal": 0, "seq_gaps": 0, "bad_size": 0,
             "fu": 0, "single": 0, "types": {}, "first_pts": None, "last_pts": None, "last_marker_pts": None}
    last_seq = None
    start_time = time.time()
    last_feedback = 0.0
    last_frame_pts = None
    ping_id = 0
    last_ping = 0.0
    jitter_ms = 0.0
    prev_transit = None
    status = "ok"
    while time.time() - start_time < args.seconds:
        now = time.time()
        if now - last_feedback > 0.5:
            send_msg(tcp, {"type": "feedback", "lossPercent": 0.0, "jitterMs": jitter_ms, "rttMs": 2.0,
                           "fps": 60.0, "decodedFps": 60.0, "droppedFrames": 0, "queueLatencyMs": 4.0})
            last_feedback = now
        if now - last_ping > 0.5:
            ping_id += 1
            send_msg(tcp, {"type": "ping", "id": ping_id, "t": now * 1000.0})
            last_ping = now
        for m in reader.read_messages(0.01):
            if m.get("type") == "heartbeat":
                send_msg(tcp, {"type": "heartbeatAck", "t": m.get("t")})
            elif m.get("type") == "bitrate":
                print("<- bitrate change:", m)
            elif m.get("type") in ("stopped", "error"):
                print("<-", m)
                status = m.get("type")
        while True:
            try:
                data, _addr = udp.recvfrom(65535)
            except BlockingIOError:
                break
            stats["packets"] += 1
            stats["bytes"] += len(data)
            if len(data) < 12:
                stats["bad_size"] += 1
                continue
            b0, b1, seq, ts, ssrc = struct.unpack(">BBHII", data[:12])
            if (b0 >> 6) != 2:
                stats["bad_size"] += 1
            if last_seq is not None and ((seq - last_seq) & 0xFFFF) != 1:
                stats["seq_gaps"] += 1
            last_seq = seq
            marker = bool(b1 & 0x80)
            pt = b1 & 0x7F
            payload = data[12:]
            if not payload:
                continue
            if args.codec == "h264":
                t = payload[0] & 0x1F
                if t == 28:
                    stats["fu"] += 1
                    t = payload[1] & 0x1F
                else:
                    stats["single"] += 1
            else:
                t = (payload[0] >> 1) & 0x3F
                if t == 49:
                    stats["fu"] += 1
                    t = payload[2] & 0x3F
                else:
                    stats["single"] += 1
            stats["types"][t] = stats["types"].get(t, 0) + 1
            if stats["first_pts"] is None:
                stats["first_pts"] = ts
            stats["last_pts"] = ts
            if args.codec == "h264" and t == 5:
                stats["key_nal"] += 1
            if args.codec == "hevc" and t in (19, 20, 21):
                stats["key_nal"] += 1
            if marker:
                stats["frames"] += 1
                if last_frame_pts is not None:
                    delta = ((ts - last_frame_pts) & 0xFFFFFFFF) / 90000.0
                    expected = 1.0 / args.fps
                    jitter_ms = 0.9 * jitter_ms + 0.1 * abs(delta - expected) * 1000.0
                last_frame_pts = ts
                stats["last_marker_pts"] = ts

    # Test dynamic bitrate-only reconfiguration.
    send_msg(tcp, {"type": "config", "bitrateKbps": args.bitrate - 1000, "maxBitrateKbps": args.max_bitrate})
    for m in reader.read_messages(1.0):
        print("<-", m)
    if not args.no_stop:
        send_msg(tcp, {"type": "stop"})
        for m in reader.read_messages(1.5):
            print("<-", m)
    tcp.close()
    udp.close()

    duration = max(0.001, time.time() - start_time)
    mbps = stats["bytes"] * 8 / 1_000_000.0 / duration
    print(f"RESULT: packets={stats['packets']} frames={stats['frames']} key_nals={stats['key_nal']} "
          f"seq_gaps={stats['seq_gaps']} bad_size={stats['bad_size']} fu={stats['fu']} single={stats['single']} "
          f"nal_types={dict(sorted(stats['types'].items()))} rate={mbps:.2f} Mbps jitter={jitter_ms:.2f} ms status={status}")
    if stats["packets"] == 0 or stats["frames"] == 0 or stats["bad_size"] > 0 or stats["seq_gaps"] > 0:
        print("RESULT: FAIL")
        return 1
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
