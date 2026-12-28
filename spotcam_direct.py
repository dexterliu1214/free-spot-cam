#!/usr/bin/env python3
"""Pure-Python SpotCam GooLink/OWSP direct LAN client with built-in HTTP-FLV server.

Zero external dependencies. Runs natively on Raspberry Pi (ARM64/ARMv7), Linux, and macOS.
Connects directly to the SpotCam camera over LAN TCP (port 49000 by default) without
Mac bridge, SpotCam.app, Wine/Box64, or cloud relay.
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import queue
import signal
import socket
import struct
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT_CONFIG_PATH = SCRIPT_DIR / "config.json"

FLV_HEADER = b"FLV\x01\x05\x00\x00\x00\x09\x00\x00\x00\x00"
BACKOFF_SCHEDULE = [2, 5, 10]
MAX_GOP_TAGS = 500
CLIENT_QUEUE_SIZE = 250
KEEPALIVE_INTERVAL_SEC = 10.0
SOCKET_READ_TIMEOUT_SEC = 15.0
DISCOVERY_PORT = 1500
DEFAULT_TCP_PORT = 49000
MAX_BODY_LEN = 4 * 1024 * 1024


def log(msg: str) -> None:
    ts = time.strftime("%Y-%m-%d %H:%M:%S")
    print(f"[{ts}] {msg}", flush=True)


def rc4(key: bytes, data: bytes) -> bytes:
    state = list(range(256))
    j = 0
    key_len = len(key)
    for i in range(256):
        j = (j + state[i] + key[i % key_len]) & 0xFF
        state[i], state[j] = state[j], state[i]
    i = j = 0
    out = bytearray(len(data))
    for idx, b in enumerate(data):
        i = (i + 1) & 0xFF
        j = (j + state[i]) & 0xFF
        state[i], state[j] = state[j], state[i]
        out[idx] = b ^ state[(state[i] + state[j]) & 0xFF]
    return bytes(out)


def derive_password(sn: str, uid: str) -> bytes:
    return base64.b64encode(rc4(sn.encode("utf-8"), uid.encode("utf-8")))


def detect_lan_ip() -> Optional[str]:
    for target in ("192.168.1.1", "10.0.0.1", "8.8.8.8"):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            sock.connect((target, 80))
            ip = sock.getsockname()[0]
            if ip and not ip.startswith("127."):
                return ip
        except OSError:
            pass
        finally:
            sock.close()
    return None


def discover_camera(sn: str, timeout: float = 2.5) -> Optional[Tuple[str, int]]:
    """Discover SpotCam camera IP & TCP port via GooLink UDP 1500 broadcast/multicast."""
    target_gid = sn.lower().encode("ascii", errors="ignore")
    lan_ip = detect_lan_ip()
    targets: List[Tuple[str, int]] = [
        ("255.255.255.255", DISCOVERY_PORT),
        ("235.10.10.10", DISCOVERY_PORT),
    ]
    if lan_ip and lan_ip.count(".") == 3:
        prefix = ".".join(lan_ip.split(".")[:3])
        subnet_bcast = f"{prefix}.255"
        if (subnet_bcast, DISCOVERY_PORT) not in targets:
            targets.insert(0, (subnet_bcast, DISCOVERY_PORT))

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        if lan_ip:
            try:
                sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(lan_ip))
            except OSError:
                pass
            try:
                sock.bind((lan_ip, 0))
            except OSError:
                sock.bind(("0.0.0.0", 0))
        else:
            sock.bind(("0.0.0.0", 0))
        sock.settimeout(0.5)

        for gid_bytes in (target_gid, b""):
            pkt = struct.pack("<HH", 0xA007, 0x0020) + gid_bytes.ljust(32, b"\x00")
            for dst in targets:
                try:
                    sock.sendto(pkt, dst)
                except OSError:
                    pass

        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                data, addr = sock.recvfrom(1024)
            except socket.timeout:
                continue
            except OSError:
                break
            if len(data) < 40:
                continue
            cmd, plen = struct.unpack_from("<HH", data, 0)
            if cmd != 0xA008 or plen < 36:
                continue
            dev_gid = data[4:36].split(b"\x00", 1)[0].decode("ascii", errors="ignore").lower()
            if target_gid and dev_gid and dev_gid != target_gid.decode("ascii", errors="ignore"):
                continue
            _udp_port, tcp_port = struct.unpack_from("<HH", data, 36)
            cam_ip = addr[0]
            if len(data) > 40:
                ip_bytes = data[40:].split(b"\x00", 1)[0]
                try:
                    ip_str = ip_bytes.decode("ascii")
                    socket.inet_aton(ip_str)
                    cam_ip = ip_str
                except (UnicodeDecodeError, OSError):
                    pass
            port = tcp_port if tcp_port > 0 else DEFAULT_TCP_PORT
            return cam_ip, port
    finally:
        sock.close()
    return None


def build_login_packet(passwd: bytes, channel: int, mode: int) -> bytes:
    buf = bytearray(0x58)
    struct.pack_into(">I", buf, 0, 0x54)
    struct.pack_into("<I", buf, 4, 0)
    struct.pack_into("<HHI", buf, 8, 0x0028, 4, 5)
    struct.pack_into("<HH", buf, 0x10, 0x0029, 0x44)
    buf[0x14] = 0
    buf[0x15:0x35] = b"admin".ljust(32, b"\x00")
    buf[0x35:0x45] = passwd[:16].ljust(16, b"\x00")
    struct.pack_into("<I", buf, 0x45, 0)
    if channel >= 32:
        struct.pack_into("<I", buf, 0x49, 1 << (channel - 32))
        struct.pack_into("<I", buf, 0x50, 0)
    else:
        struct.pack_into("<I", buf, 0x49, 0)
        struct.pack_into("<I", buf, 0x50, 1 << channel)
    buf[0x54] = mode & 0xFF
    buf[0x55] = 2
    return bytes(buf)


def build_keepalive_packet(channel: int) -> bytes:
    return struct.pack(">I", 0x0C) + struct.pack("<IHH", 0, 0x0031, 4) + bytes([channel & 0xFF, 0, 0, 0])


def split_annexb(buf: bytes) -> List[bytes]:
    nals: List[bytes] = []
    n = len(buf)
    i = 0
    start = -1
    while i < n - 3:
        if buf[i] == 0 and buf[i + 1] == 0:
            if buf[i + 2] == 1:
                if start >= 0 and i > start:
                    nals.append(buf[start:i])
                i += 3
                start = i
                continue
            if i < n - 4 and buf[i + 2] == 0 and buf[i + 3] == 1:
                if start >= 0 and i > start:
                    nals.append(buf[start:i])
                i += 4
                start = i
                continue
        i += 1
    if start >= 0 and start < n:
        nals.append(buf[start:])
    return nals


def build_avcc_record(sps: bytes, pps: bytes) -> bytes:
    profile = sps[1] if len(sps) > 1 else 0x42
    compat = sps[2] if len(sps) > 2 else 0x00
    level = sps[3] if len(sps) > 3 else 0x28
    return (
        bytes([0x01, profile, compat, level, 0xFF, 0xE1])
        + struct.pack(">H", len(sps))
        + sps
        + bytes([0x01])
        + struct.pack(">H", len(pps))
        + pps
    )


def build_flv_tag(tag_type: int, payload: bytes, timestamp_ms: int) -> bytes:
    ts = timestamp_ms & 0xFFFFFFFF
    data_size = len(payload)
    header = bytes([
        tag_type & 0xFF,
        (data_size >> 16) & 0xFF,
        (data_size >> 8) & 0xFF,
        data_size & 0xFF,
        (ts >> 16) & 0xFF,
        (ts >> 8) & 0xFF,
        ts & 0xFF,
        (ts >> 24) & 0xFF,
        0,
        0,
        0,
    ])
    prev_tag_size = struct.pack(">I", 11 + data_size)
    return header + payload + prev_tag_size


def recv_exact(sock: socket.socket, n: int) -> bytes:
    chunks = bytearray()
    while len(chunks) < n:
        part = sock.recv(n - len(chunks))
        if not part:
            raise ConnectionError("Camera closed TCP connection")
        chunks.extend(part)
    return bytes(chunks)


class StreamHub:
    """Thread-safe FLV muxer, GOP cache, and fan-out broadcaster."""

    def __init__(self, mode: int, channel: int) -> None:
        self.mode = mode
        self.channel = channel
        self.start_time = time.monotonic()

        self._lock = threading.Lock()
        self._clients: List[queue.Queue] = []

        self._sps: Optional[bytes] = None
        self._pps: Optional[bytes] = None
        self._avc_seq_tag: Optional[bytes] = None
        self._gop_tags: List[bytes] = []

        self._base_ts: Optional[int] = None
        self._last_rel_ts: int = 0

        self.connected = False
        self.camera_ip: Optional[str] = None
        self.camera_port: Optional[int] = None
        self.video_frames = 0
        self.audio_frames = 0

    def reset_stream_timing(self) -> None:
        with self._lock:
            self._base_ts = None
            self._last_rel_ts = 0

    def set_connected(self, state: bool, ip: Optional[str] = None, port: Optional[int] = None) -> None:
        with self._lock:
            self.connected = state
            if ip is not None:
                self.camera_ip = ip
            if port is not None:
                self.camera_port = port

    def _normalize_ts(self, raw_ts: int) -> int:
        if self._base_ts is None:
            self._base_ts = raw_ts
            self._last_rel_ts = 0
            return 0
        delta = (raw_ts - self._base_ts) & 0xFFFFFFFF
        # Treat very large wrap-around as small backward jitter and clamp safely.
        if delta > 0x80000000:
            return max(self._last_rel_ts, 0)
        self._last_rel_ts = delta
        return delta

    def _push_to_clients_locked(self, tag: bytes) -> None:
        dead: List[queue.Queue] = []
        for q in self._clients:
            try:
                q.put_nowait(tag)
            except queue.Full:
                dead.append(q)
        if dead:
            self._clients = [q for q in self._clients if q not in dead]

    def feed_video(self, annexb_data: bytes, raw_ts: int, is_keyframe: bool) -> None:
        nals = split_annexb(annexb_data)
        if not nals:
            return

        new_sps: Optional[bytes] = None
        new_pps: Optional[bytes] = None
        avcc_payload = bytearray()

        for nal in nals:
            if not nal:
                continue
            nal_type = nal[0] & 0x1F
            if nal_type == 7:
                sps = bytearray(nal)
                # Patch H.264 Level 5.1 -> 4.0 so VLC / hardware decoders accept the stream.
                if len(sps) >= 4 and sps[3] > 0x28:
                    sps[3] = 0x28
                new_sps = bytes(sps)
            elif nal_type == 8:
                new_pps = nal
            elif nal_type in (1, 5):
                avcc_payload.extend(struct.pack(">I", len(nal)))
                avcc_payload.extend(nal)

        with self._lock:
            seq_updated = False
            if new_sps is not None and new_sps != self._sps:
                self._sps = new_sps
                seq_updated = True
            if new_pps is not None and new_pps != self._pps:
                self._pps = new_pps
                seq_updated = True

            if seq_updated and self._sps and self._pps:
                avcc = build_avcc_record(self._sps, self._pps)
                self._avc_seq_tag = build_flv_tag(9, b"\x17\x00\x00\x00\x00" + avcc, 0)
                self._push_to_clients_locked(self._avc_seq_tag)

            if not avcc_payload or not self._avc_seq_tag:
                return

            rel_ts = self._normalize_ts(raw_ts)
            frame_hdr = b"\x17\x01\x00\x00\x00" if is_keyframe else b"\x27\x01\x00\x00\x00"
            tag = build_flv_tag(9, frame_hdr + bytes(avcc_payload), rel_ts)

            if is_keyframe:
                self._gop_tags = [tag]
            elif self._gop_tags:
                if len(self._gop_tags) < MAX_GOP_TAGS:
                    self._gop_tags.append(tag)
                else:
                    self._gop_tags.clear()

            self.video_frames += 1
            self._push_to_clients_locked(tag)

    def feed_audio(self, g711a_data: bytes, raw_ts: int) -> None:
        if not g711a_data:
            return
        with self._lock:
            if not self._avc_seq_tag:
                return
            rel_ts = self._normalize_ts(raw_ts)
            # FLV audio header 0x72: SoundFormat=7 (G.711 A-law), 16-bit, mono
            tag = build_flv_tag(8, b"\x72" + g711a_data, rel_ts)
            if self._gop_tags and len(self._gop_tags) < MAX_GOP_TAGS:
                self._gop_tags.append(tag)
            self.audio_frames += 1
            self._push_to_clients_locked(tag)

    def register_client(self) -> Tuple[queue.Queue, List[bytes]]:
        q: queue.Queue = queue.Queue(maxsize=CLIENT_QUEUE_SIZE)
        with self._lock:
            init_chunks = [FLV_HEADER]
            if self._avc_seq_tag:
                init_chunks.append(self._avc_seq_tag)
            init_chunks.extend(self._gop_tags)
            self._clients.append(q)
        return q, init_chunks

    def unregister_client(self, q: queue.Queue) -> None:
        with self._lock:
            if q in self._clients:
                self._clients.remove(q)

    def health(self) -> Dict:
        with self._lock:
            return {
                "connected": self.connected,
                "camera_ip": self.camera_ip,
                "camera_port": self.camera_port,
                "channel": self.channel,
                "mode": self.mode,
                "has_avcc": self._avc_seq_tag is not None,
                "video_frames": self.video_frames,
                "audio_frames": self.audio_frames,
                "clients": len(self._clients),
                "uptime_sec": round(time.monotonic() - self.start_time, 1),
            }


def make_handler(hub: StreamHub, stop_event: threading.Event):
    class FlvHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.0"

        def log_message(self, format: str, *args) -> None:
            return

        def do_GET(self) -> None:
            path = self.path.split("?", 1)[0]
            if path == "/health":
                body = json.dumps(hub.health(), indent=2).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Access-Control-Allow-Origin", "*")
                self.end_headers()
                try:
                    self.wfile.write(body)
                except OSError:
                    pass
                return

            if path != "/live.flv":
                self.send_response(404)
                self.send_header("Content-Type", "text/plain")
                self.end_headers()
                try:
                    self.wfile.write(b"Not found. Use /live.flv or /health\n")
                except OSError:
                    pass
                return

            self.connection.settimeout(5.0)
            self.send_response(200)
            self.send_header("Content-Type", "video/x-flv")
            self.send_header("Cache-Control", "no-cache, no-store")
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()

            q, init_chunks = hub.register_client()
            client_addr = f"{self.client_address[0]}:{self.client_address[1]}"
            log(f"HTTP-FLV client connected: {client_addr}")
            try:
                for chunk in init_chunks:
                    self.wfile.write(chunk)
                self.wfile.flush()
                while not stop_event.is_set():
                    try:
                        tag = q.get(timeout=1.0)
                    except queue.Empty:
                        continue
                    self.wfile.write(tag)
            except (BrokenPipeError, ConnectionResetError, TimeoutError, OSError):
                pass
            finally:
                hub.unregister_client(q)
                log(f"HTTP-FLV client disconnected: {client_addr}")

    return FlvHandler


class CameraReader(threading.Thread):
    def __init__(
        self,
        hub: StreamHub,
        stop_event: threading.Event,
        sn: str,
        uid: str,
        channel: int,
        mode: int,
        fixed_ip: Optional[str],
        fixed_port: int,
    ) -> None:
        super().__init__(daemon=True)
        self.hub = hub
        self.stop_event = stop_event
        self.sn = sn
        self.uid = uid
        self.channel = channel
        self.mode = mode
        self.fixed_ip = fixed_ip
        self.fixed_port = fixed_port
        self.passwd = derive_password(sn, uid)

    def _run_session(self, ip: str, port: int) -> None:
        log(f"Connecting directly to camera {self.sn} at {ip}:{port} (mode={self.mode}, ch={self.channel})...")
        sock = socket.create_connection((ip, port), timeout=5.0)
        sock.settimeout(SOCKET_READ_TIMEOUT_SEC)
        try:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass

        try:
            login_pkt = build_login_packet(self.passwd, self.channel, self.mode)
            sock.sendall(login_pkt)
            keepalive_pkt = build_keepalive_packet(self.channel)
            last_keepalive = time.monotonic()
            last_video_ts = 0
            last_audio_ts = 0
            logged_in = False

            self.hub.reset_stream_timing()

            while not self.stop_event.is_set():
                now = time.monotonic()
                if now - last_keepalive >= KEEPALIVE_INTERVAL_SEC:
                    sock.sendall(keepalive_pkt)
                    last_keepalive = now

                hdr = recv_exact(sock, 8)
                pkt_len = struct.unpack(">I", hdr[:4])[0]
                if pkt_len < 4 or pkt_len > MAX_BODY_LEN:
                    raise ValueError(f"Invalid OWSP packet length: {pkt_len}")
                body = recv_exact(sock, pkt_len - 4)

                pos = 0
                body_len = len(body)
                while pos + 4 <= body_len:
                    tlv_type, tlv_len = struct.unpack_from("<HH", body, pos)
                    pos += 4
                    if tlv_type in (0x64, 0x65):
                        # OWSP tlv_len is uint16 and wraps mod 65536 for frames >= 64 KB (e.g. 1080p I-frames).
                        val = body[pos:]
                        pos = body_len
                    else:
                        if pos + tlv_len > body_len:
                            break
                        val = body[pos : pos + tlv_len]
                        pos += tlv_len

                    if tlv_type == 0x2A:
                        if len(val) >= 2:
                            result = struct.unpack_from("<H", val, 0)[0]
                            if result != 1:
                                raise PermissionError(f"Camera login failed with code {result} ({val.hex()})")
                            logged_in = True
                            self.hub.set_connected(True, ip, port)
                            log(f"Direct OWSP login OK ({ip}:{port}, mode={self.mode})")
                    elif tlv_type == 0x63:
                        if len(val) >= 12:
                            last_video_ts = struct.unpack_from("<I", val, 8)[0]
                    elif tlv_type == 0x64:
                        if not logged_in:
                            self.hub.set_connected(True, ip, port)
                            logged_in = True
                        self.hub.feed_video(val, last_video_ts, is_keyframe=True)
                    elif tlv_type == 0x65:
                        self.hub.feed_video(val, last_video_ts, is_keyframe=False)
                    elif tlv_type == 0x61:
                        if len(val) >= 8:
                            last_audio_ts = struct.unpack_from("<I", val, 4)[0]
                    elif tlv_type == 0x62:
                        self.hub.feed_audio(val, last_audio_ts)
        finally:
            self.hub.set_connected(False)
            try:
                sock.close()
            except OSError:
                pass

    def run(self) -> None:
        fail_count = 0
        while not self.stop_event.is_set():
            if self.fixed_ip:
                cam_ip, cam_port = self.fixed_ip, self.fixed_port
            else:
                log(f"Discovering SpotCam {self.sn} on LAN (UDP {DISCOVERY_PORT})...")
                found = discover_camera(self.sn, timeout=2.5)
                if not found:
                    fail_count += 1
                    delay = BACKOFF_SCHEDULE[min(fail_count - 1, len(BACKOFF_SCHEDULE) - 1)]
                    log(f"Camera not found via LAN discovery; retrying in {delay}s...")
                    self.stop_event.wait(delay)
                    continue
                cam_ip, cam_port = found
                log(f"Discovered camera {self.sn} at {cam_ip}:{cam_port}")

            try:
                fail_count = 0
                self._run_session(cam_ip, cam_port)
            except Exception as exc:
                if self.stop_event.is_set():
                    break
                fail_count += 1
                delay = BACKOFF_SCHEDULE[min(fail_count - 1, len(BACKOFF_SCHEDULE) - 1)]
                log(f"Camera connection error: {exc}; reconnecting in {delay}s...")
                self.stop_event.wait(delay)


def load_defaults(config_path: Path) -> Dict:
    defaults = {"uid": "", "sn": "", "channel": 0}
    if config_path.exists():
        try:
            with config_path.open("r", encoding="utf-8") as f:
                data = json.load(f)
            if isinstance(data, dict):
                for key in ("uid", "sn", "channel"):
                    if key in data:
                        defaults[key] = data[key]
        except Exception as exc:
            log(f"WARNING: Could not read {config_path}: {exc}")
    return defaults


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Pure-Python SpotCam direct LAN TCP/OWSP client with HTTP-FLV server."
    )
    parser.add_argument("--config", type=Path, default=DEFAULT_CONFIG_PATH, help="Path to config.json")
    parser.add_argument("--uid", help="SpotCam UID")
    parser.add_argument("--sn", help="Camera serial number")
    parser.add_argument("--channel", type=int, help="Camera channel (default: 0)")
    parser.add_argument("--mode", type=int, choices=(0, 1), default=1, help="Stream mode: 1=640x360 (default), 0=1920x1080")
    parser.add_argument("--ip", help="Fixed camera LAN IP (skips UDP discovery)")
    parser.add_argument("--port", type=int, default=DEFAULT_TCP_PORT, help="Camera TCP port (default: 49000)")
    parser.add_argument("--listen-host", default="0.0.0.0", help="HTTP bind address (default: 0.0.0.0)")
    parser.add_argument("--listen-port", type=int, default=8090, help="HTTP port (default: 8090)")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    defaults = load_defaults(args.config)
    uid = str(args.uid or defaults["uid"])
    sn = str(args.sn or defaults["sn"])
    channel = int(args.channel if args.channel is not None else defaults["channel"])

    stop_event = threading.Event()
    hub = StreamHub(mode=args.mode, channel=channel)

    server = ThreadingHTTPServer((args.listen_host, args.listen_port), make_handler(hub, stop_event))
    server.daemon_threads = True

    def handle_signal(signum, _frame) -> None:
        if not stop_event.is_set():
            log(f"Received signal {signum}, shutting down...")
            stop_event.set()
            threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, handle_signal)
    signal.signal(signal.SIGTERM, handle_signal)

    reader = CameraReader(
        hub=hub,
        stop_event=stop_event,
        sn=sn,
        uid=uid,
        channel=channel,
        mode=args.mode,
        fixed_ip=args.ip,
        fixed_port=args.port,
    )
    reader.start()

    lan_ip = detect_lan_ip() or "127.0.0.1"
    stream_url = f"http://{lan_ip}:{args.listen_port}/live.flv"
    local_url = f"http://127.0.0.1:{args.listen_port}/live.flv"
    health_url = f"http://127.0.0.1:{args.listen_port}/health"
    mode_desc = "640x360 sub-stream" if args.mode == 1 else "1920x1080 main stream"
    print(
        "\n".join([
            "",
            "=" * 64,
            f"  SpotCam Direct LAN Server  |  {sn} ({mode_desc})",
            "=" * 64,
            f"  Local FLV : {local_url}",
            f"  LAN FLV   : {stream_url}",
            f"  Health    : {health_url}",
            "  No Mac bridge / No SpotCam.app / No cloud relay required.",
            "=" * 64,
            "",
        ]),
        flush=True,
    )

    try:
        server.serve_forever()
    finally:
        stop_event.set()
        server.server_close()
        reader.join(timeout=2.0)
        log("SpotCam Direct LAN Server stopped cleanly.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
