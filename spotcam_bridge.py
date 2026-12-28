#!/usr/bin/env python3
"""SpotCam LAN bridge & supervisor for Raspberry Pi 3 VLC playback."""

from __future__ import annotations

import argparse
import atexit
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
RUNTIME_DIR = SCRIPT_DIR / ".runtime"
DEFAULT_CONFIG_PATH = SCRIPT_DIR / "config.json"

DEFAULT_CONFIG = {
    "uid": "",
    "sn": "",
    "channel": 0,
    "rtmp_port": 1935,
    "http_port": 8089,
    "stat_port": 1938,
    "aac_relay": True,
    "max_log_mb": 5,
    "stall_timeout_sec": 45,
    "spotcam_resources_dir": "/Applications/SpotCam.app/Contents/Resources",
}

BACKOFF_SCHEDULE = [2, 5, 10, 30]
DATED_LOG_RE = re.compile(r"-\d{4}-\d{1,2}-\d{1,2}\.log$")


def log(msg: str) -> None:
    ts = time.strftime("%Y-%m-%d %H:%M:%S")
    print(f"[{ts}] {msg}", flush=True)


def load_config(path: Path) -> Dict:
    cfg = dict(DEFAULT_CONFIG)
    if path.exists():
        with path.open("r", encoding="utf-8") as f:
            loaded = json.load(f)
        if not isinstance(loaded, dict):
            raise ValueError(f"Config file must contain a JSON object: {path}")
        cfg.update(loaded)
    return cfg


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Supervise SpotCam sptpservice + sprtmpsrv (+ optional ffmpeg AAC/HLS relay) for VLC."
    )
    parser.add_argument("--config", type=Path, default=DEFAULT_CONFIG_PATH, help="Path to config.json")
    parser.add_argument("--uid", help="Override SpotCam UID")
    parser.add_argument("--sn", help="Override camera serial number")
    parser.add_argument("--http-port", type=int, help="Override HTTP-FLV / HLS port")
    parser.add_argument("--stat-port", type=int, help="Override nginx-rtmp stat port")
    parser.add_argument("--no-aac", action="store_true", help="Disable ffmpeg H.264 copy + AAC/HLS relay")
    parser.add_argument("--max-log-mb", type=float, help="Max size (MB) per log file before truncation")
    parser.add_argument("--stall-timeout", type=int, help="Seconds with no incoming bytes before restarting sptpservice")
    parser.add_argument(
        "--takeover",
        action="store_true",
        help="Terminate any pre-existing sptpservice/sprtmpsrv processes before starting",
    )
    return parser.parse_args()


def detect_lan_ip() -> str:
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
    return "127.0.0.1"


def find_ffmpeg() -> Optional[str]:
    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg:
        return ffmpeg
    homebrew_ffmpeg = Path("/opt/homebrew/bin/ffmpeg")
    if homebrew_ffmpeg.exists() and os.access(homebrew_ffmpeg, os.X_OK):
        return str(homebrew_ffmpeg)
    return None


def wait_for_tcp_port(host: str, port: int, timeout: float = 5.0) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection((host, port), timeout=0.5):
                return True
        except OSError:
            time.sleep(0.2)
    return False


def is_port_in_use(host: str, port: int) -> bool:
    try:
        with socket.create_connection((host, port), timeout=0.4):
            return True
    except OSError:
        return False


def terminate_existing_processes() -> None:
    for pattern in ("sptpservice", "sprtmpsrv"):
        res = subprocess.run(["pgrep", "-f", pattern], capture_output=True, text=True)
        if res.returncode != 0:
            continue
        my_pid = os.getpid()
        pids = []
        for line in res.stdout.strip().splitlines():
            try:
                pid = int(line.strip())
            except ValueError:
                continue
            if pid != my_pid:
                pids.append(pid)
        if not pids:
            continue
        log(f"Stopping pre-existing {pattern} process(es): {pids}")
        for pid in pids:
            try:
                os.kill(pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline:
            alive = []
            for pid in pids:
                try:
                    os.kill(pid, 0)
                    alive.append(pid)
                except ProcessLookupError:
                    pass
            if not alive:
                break
            time.sleep(0.2)
        for pid in pids:
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass


def generate_nginx_conf(runtime_dir: Path, rtmp_port: int, http_port: int, stat_port: int) -> Path:
    abs_rt = runtime_dir.resolve()
    hls_dir = abs_rt / "hls"
    temp_dir = abs_rt / "temp"
    logs_dir = abs_rt / "logs"

    for d in (
        logs_dir,
        hls_dir,
        temp_dir / "client_body_temp",
        temp_dir / "proxy_temp",
        temp_dir / "fastcgi_temp",
        temp_dir / "uwsgi_temp",
        temp_dir / "scgi_temp",
    ):
        d.mkdir(parents=True, exist_ok=True)

    conf_text = f"""daemon off;
worker_processes 1;

pid {abs_rt}/logs/nginx.pid;
error_log {abs_rt}/logs/error.log warn;

events {{
    worker_connections 256;
}}

rtmp {{
    server {{
        listen {rtmp_port};
        chunk_size 4096;

        application live {{
            live on;
            meta copy;
            gop_cache on;
        }}

        application vlc {{
            live on;
            meta copy;
            gop_cache on;
            hls on;
            hls_path {hls_dir};
            hls_fragment 2s;
            hls_playlist_length 6s;
            hls_cleanup on;
        }}

        application pi {{
            live on;
            meta copy;
            gop_cache on;
        }}
    }}
}}

http {{
    access_log off;
    default_type application/octet-stream;

    client_body_temp_path {temp_dir}/client_body_temp;
    proxy_temp_path {temp_dir}/proxy_temp;
    fastcgi_temp_path {temp_dir}/fastcgi_temp;
    uwsgi_temp_path {temp_dir}/uwsgi_temp;
    scgi_temp_path {temp_dir}/scgi_temp;

    server {{
        listen {stat_port};

        location /stat {{
            rtmp_stat all;
        }}

        location /control {{
            rtmp_control all;
        }}
    }}

    server {{
        listen {http_port} default_server;

        location /live {{
            flv_live on;
            chunked_transfer_encoding on;
            add_header Access-Control-Allow-Origin *;
            add_header Access-Control-Allow-Methods 'GET, POST, OPTIONS';
            add_header Access-Control-Allow-Headers 'DNT,X-Mx-ReqToken,Keep-Alive,User-Agent,X-Requested-With,If-Modified-Since,Cache-Control,Content-Type,Authorization';
            add_header Access-Control-Allow-Private-Network true;

            if ($request_method = 'OPTIONS') {{
                return 204;
            }}
        }}

        location /hls {{
            types {{
                application/vnd.apple.mpegurl m3u8;
                video/mp2t ts;
            }}
            alias {hls_dir}/;
            add_header Cache-Control no-cache;
            add_header Access-Control-Allow-Origin *;
        }}
    }}
}}
"""
    conf_path = abs_rt / "nginx.conf"
    conf_path.write_text(conf_text, encoding="utf-8")
    return conf_path


def query_stat_bytes_in(stat_port: int, app_name: str, stream_name: str) -> Optional[int]:
    url = f"http://127.0.0.1:{stat_port}/stat"
    try:
        with urllib.request.urlopen(url, timeout=2.0) as resp:
            data = resp.read()
    except (urllib.error.URLError, TimeoutError, OSError):
        return None
    try:
        root = ET.fromstring(data)
    except ET.ParseError:
        return None

    for app in root.findall(".//application"):
        name_el = app.find("name")
        if name_el is None or name_el.text != app_name:
            continue
        live_el = app.find("live")
        if live_el is None:
            continue
        for stream in live_el.findall("stream"):
            sname_el = stream.find("name")
            if sname_el is None or sname_el.text != stream_name:
                continue
            bytes_el = stream.find("bytes_in")
            if bytes_el is not None and bytes_el.text:
                try:
                    return int(bytes_el.text)
                except ValueError:
                    return None
    return None


def maintain_logs(logs_dir: Path, max_log_mb: float) -> None:
    if not logs_dir.exists():
        return
    max_bytes = int(max_log_mb * 1024 * 1024)
    cutoff = time.time() - (2 * 86400)
    for entry in logs_dir.iterdir():
        if not entry.is_file() or not entry.name.endswith(".log"):
            continue
        try:
            st = entry.stat()
            if DATED_LOG_RE.search(entry.name) and st.st_mtime < cutoff:
                entry.unlink()
                log(f"Removed old log file: {entry.name}")
                continue
            if st.st_size > max_bytes:
                os.truncate(entry, 0)
                log(f"Truncated oversized log ({st.st_size / (1024 * 1024):.1f} MB): {entry.name}")
        except OSError:
            pass


def stop_proc(name: str, proc: Optional[subprocess.Popen], timeout: float = 3.0) -> None:
    if proc is None or proc.poll() is not None:
        return
    log(f"Stopping {name} (pid={proc.pid})...")
    try:
        proc.terminate()
    except ProcessLookupError:
        return
    try:
        proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        log(f"Force-killing {name} (pid={proc.pid})...")
        try:
            proc.kill()
            proc.wait(timeout=2.0)
        except (ProcessLookupError, subprocess.TimeoutExpired):
            pass


class BridgeSupervisor:
    def __init__(self, cfg: Dict, takeover: bool = False) -> None:
        self.cfg = cfg
        self.takeover = takeover
        self.resources_dir = Path(cfg["spotcam_resources_dir"])
        self.sprtmpsrv_bin = self.resources_dir / "sprtmpsrv"
        self.sptpservice_bin = self.resources_dir / "sptpservice"
        self.uid = str(cfg["uid"])
        self.sn = str(cfg["sn"])
        self.rtmp_port = int(cfg["rtmp_port"])
        self.http_port = int(cfg["http_port"])
        self.stat_port = int(cfg["stat_port"])
        self.aac_relay = bool(cfg["aac_relay"])
        self.max_log_mb = float(cfg["max_log_mb"])
        self.stall_timeout_sec = int(cfg["stall_timeout_sec"])

        self.ffmpeg_bin = find_ffmpeg() if self.aac_relay else None
        if self.aac_relay and not self.ffmpeg_bin:
            log("WARNING: ffmpeg not found; disabling AAC/HLS relay.")
            self.aac_relay = False

        self.logs_dir = RUNTIME_DIR / "logs"
        self.hls_dir = RUNTIME_DIR / "hls"
        self.nginx_conf: Optional[Path] = None

        self.nginx_proc: Optional[subprocess.Popen] = None
        self.p2p_proc: Optional[subprocess.Popen] = None
        self.ffmpeg_proc: Optional[subprocess.Popen] = None

        self.p2p_log_fh = None
        self.ffmpeg_log_fh = None
        self.nginx_log_fh = None

        self.stopping = False
        self.shut_down_done = False

        self.p2p_start_time = 0.0
        self.last_bytes_in = 0
        self.last_progress_time = 0.0
        self.p2p_fail_count = 0
        self.ffmpeg_fail_count = 0
        self.ffmpeg_next_start = 0.0
        self.p2p_next_start = 0.0

    def _validate_binaries(self) -> None:
        for b in (self.sprtmpsrv_bin, self.sptpservice_bin):
            if not b.exists():
                raise FileNotFoundError(f"Required SpotCam binary not found: {b}")
            if not os.access(b, os.X_OK):
                raise PermissionError(f"SpotCam binary is not executable: {b}")

    def _start_nginx(self) -> None:
        self.nginx_conf = generate_nginx_conf(RUNTIME_DIR, self.rtmp_port, self.http_port, self.stat_port)
        # Clear stale HLS segments on fresh start
        if self.hls_dir.exists():
            for p in self.hls_dir.iterdir():
                if p.is_file():
                    try:
                        p.unlink()
                    except OSError:
                        pass

        if self.nginx_log_fh:
            self.nginx_log_fh.close()
        self.nginx_log_fh = (self.logs_dir / "sprtmpsrv_console.log").open("ab")

        cmd = [
            str(self.sprtmpsrv_bin),
            "-p",
            f"{RUNTIME_DIR.resolve()}/",
            "-c",
            str(self.nginx_conf.resolve()),
        ]
        log(f"Starting sprtmpsrv (RTMP:{self.rtmp_port}, HTTP:{self.http_port}, STAT:{self.stat_port})")
        self.nginx_proc = subprocess.Popen(
            cmd,
            cwd=str(RUNTIME_DIR.resolve()),
            stdout=self.nginx_log_fh,
            stderr=subprocess.STDOUT,
        )
        if not wait_for_tcp_port("127.0.0.1", self.rtmp_port, timeout=5.0):
            rc = self.nginx_proc.poll()
            raise RuntimeError(f"sprtmpsrv failed to open port {self.rtmp_port} (exit={rc}). Check {self.logs_dir}/error.log")

    def _start_p2p(self) -> None:
        if self.p2p_log_fh:
            self.p2p_log_fh.close()
        self.p2p_log_fh = (self.logs_dir / "sptpservice_console.log").open("ab")

        cmd = [str(self.sptpservice_bin), self.uid, self.sn]
        log(f"Starting sptpservice for camera {self.sn} (uid={self.uid})")
        self.p2p_proc = subprocess.Popen(
            cmd,
            cwd=str(RUNTIME_DIR.resolve()),
            stdout=self.p2p_log_fh,
            stderr=subprocess.STDOUT,
        )
        now = time.monotonic()
        self.p2p_start_time = now
        self.last_bytes_in = 0
        self.last_progress_time = now

    def _start_ffmpeg(self) -> None:
        if not self.aac_relay or not self.ffmpeg_bin:
            return
        if self.ffmpeg_log_fh:
            self.ffmpeg_log_fh.close()
        self.ffmpeg_log_fh = (self.logs_dir / "ffmpeg_relay.log").open("ab")

        src = f"rtmp://127.0.0.1:{self.rtmp_port}/live/{self.sn}"
        dst_vlc = f"rtmp://127.0.0.1:{self.rtmp_port}/vlc/{self.sn}"
        dst_pi = f"rtmp://127.0.0.1:{self.rtmp_port}/pi/{self.sn}"
        cmd = [
            self.ffmpeg_bin,
            "-hide_banner",
            "-loglevel",
            "warning",
            "-fflags",
            "+genpts+discardcorrupt",
            "-i",
            src,
            "-map",
            "0:v:0",
            "-map",
            "0:a:0?",
            "-c:v",
            "copy",
            "-bsf:v",
            "h264_metadata=level=40",
            "-c:a",
            "aac",
            "-ar",
            "44100",
            "-ac",
            "1",
            "-b:a",
            "64k",
            "-f",
            "flv",
            dst_vlc,
            "-map",
            "0:v:0",
            "-map",
            "0:a:0?",
            "-vf",
            "scale=768:432",
            "-c:v",
            "h264_videotoolbox",
            "-pix_fmt",
            "yuv420p",
            "-b:v",
            "1000k",
            "-g",
            "30",
            "-allow_sw",
            "1",
            "-c:a",
            "aac",
            "-ar",
            "44100",
            "-ac",
            "1",
            "-b:a",
            "64k",
            "-f",
            "flv",
            dst_pi,
        ]
        log(f"Starting ffmpeg relay: live/{self.sn} -> vlc/{self.sn} (1080p L4.0) & pi/{self.sn} (768x432)")
        self.ffmpeg_proc = subprocess.Popen(
            cmd,
            cwd=str(RUNTIME_DIR.resolve()),
            stdout=self.ffmpeg_log_fh,
            stderr=subprocess.STDOUT,
        )

    def _stop_all(self) -> None:
        if self.shut_down_done:
            return
        self.shut_down_done = True
        stop_proc("ffmpeg", self.ffmpeg_proc)
        stop_proc("sptpservice", self.p2p_proc)
        stop_proc("sprtmpsrv", self.nginx_proc)
        self.ffmpeg_proc = None
        self.p2p_proc = None
        self.nginx_proc = None
        for fh_attr in ("ffmpeg_log_fh", "p2p_log_fh", "nginx_log_fh"):
            fh = getattr(self, fh_attr, None)
            if fh:
                try:
                    fh.close()
                except OSError:
                    pass
                setattr(self, fh_attr, None)

    def _print_banner(self) -> None:
        ip = detect_lan_ip()
        raw_url = f"http://{ip}:{self.http_port}/live?port={self.rtmp_port}&app=live&stream={self.sn}"
        pi_flv_url = f"http://{ip}:{self.http_port}/live?port={self.rtmp_port}&app=pi&stream={self.sn}"
        vlc_flv_url = f"http://{ip}:{self.http_port}/live?port={self.rtmp_port}&app=vlc&stream={self.sn}"
        hls_url = f"http://{ip}:{self.http_port}/hls/{self.sn}.m3u8"
        rtmp_url = f"rtmp://{ip}:{self.rtmp_port}/vlc/{self.sn}"
        stat_url = f"http://127.0.0.1:{self.stat_port}/stat"

        lines = [
            "",
            "=" * 68,
            f"  SpotCam Bridge Ready  |  Camera: {self.sn}  |  Mac LAN IP: {ip}",
            "=" * 68,
        ]
        if self.aac_relay:
            lines += [
                "  1) [Pi 3 768x432] HTTP-FLV (H.264 + AAC, low-load):",
                f"     {pi_flv_url}",
                "  2) [Mac/HD 1080p] HTTP-FLV (H.264 L4.0 + AAC):",
                f"     {vlc_flv_url}",
                "  3) [Resilient]    HLS (.m3u8):",
                f"     {hls_url}",
                "  4) [Raw]          HTTP-FLV (original G.711 audio):",
                f"     {raw_url}",
                "  5) [Direct]       RTMP (H.264 L4.0 + AAC):",
                f"     {rtmp_url}",
                "",
                "  Raspberry Pi 3 VLC command (GUI, avoids wl_dmabuf crash & v4l2m2m deadlock):",
                f"    vlc --vout=gles2 --avcodec-codec=h264 --avcodec-hw=none --network-caching=1500 --no-video-title-show '{pi_flv_url}'",
                "  Raspberry Pi 3 VLC command (HLS fallback):",
                f"    vlc --vout=gles2 --avcodec-codec=h264 --avcodec-hw=none --network-caching=1500 --no-video-title-show '{hls_url}'",
            ]
        else:
            lines += [
                "  1) [Raw] HTTP-FLV (original G.711 audio):",
                f"     {raw_url}",
                "  2) [Raw] RTMP:",
                f"     rtmp://{ip}:{self.rtmp_port}/live/{self.sn}",
                "",
                "  Raspberry Pi 3 VLC command:",
                f"    vlc --network-caching=1000 --avcodec-hw=any --no-video-title-show '{raw_url}'",
            ]
        lines += [
            "",
            f"  Status XML: {stat_url}",
            f"  Runtime logs: {self.logs_dir} (auto-capped at {self.max_log_mb:g} MB/file)",
            "  Press Ctrl+C to stop cleanly.",
            "=" * 68,
            "",
        ]
        print("\n".join(lines), flush=True)

    def _wait_for_live_stream(self, timeout: float = 25.0) -> bool:
        log(f"Waiting for camera stream live/{self.sn} to publish...")
        deadline = time.monotonic() + timeout
        while not self.stopping and time.monotonic() < deadline:
            if self.p2p_proc and self.p2p_proc.poll() is not None:
                log(f"sptpservice exited early (code={self.p2p_proc.returncode})")
                return False
            bytes_in = query_stat_bytes_in(self.stat_port, "live", self.sn)
            if bytes_in is not None and bytes_in > 0:
                self.last_bytes_in = bytes_in
                self.last_progress_time = time.monotonic()
                log(f"Camera stream live/{self.sn} is online (bytes_in={bytes_in})")
                return True
            time.sleep(1.0)
        return False

    def _backoff(self, fail_count: int) -> int:
        idx = min(max(fail_count - 1, 0), len(BACKOFF_SCHEDULE) - 1)
        return BACKOFF_SCHEDULE[idx]

    def run(self) -> int:
        self._validate_binaries()

        if self.takeover:
            terminate_existing_processes()
        else:
            busy = [p for p in (self.rtmp_port, self.http_port, self.stat_port) if is_port_in_use("127.0.0.1", p)]
            if busy:
                log(f"ERROR: Port(s) already in use on 127.0.0.1: {busy}")
                log("Stop existing SpotCam/bridge processes or re-run with --takeover.")
                return 1

        def handle_signal(signum, _frame):
            if not self.stopping:
                log(f"Received signal {signum}, shutting down...")
            self.stopping = True

        signal.signal(signal.SIGINT, handle_signal)
        signal.signal(signal.SIGTERM, handle_signal)
        atexit.register(self._stop_all)

        try:
            self._start_nginx()
            self._start_p2p()

            if self._wait_for_live_stream(timeout=25.0):
                self.p2p_fail_count = 0
                if self.aac_relay:
                    self._start_ffmpeg()
            else:
                log("WARNING: Stream not yet online after 25s; supervisor will keep monitoring/retrying.")

            self._print_banner()

            while not self.stopping:
                time.sleep(5.0)
                if self.stopping:
                    break

                now = time.monotonic()
                maintain_logs(self.logs_dir, self.max_log_mb)

                # 1. Check sprtmpsrv
                if self.nginx_proc is None or self.nginx_proc.poll() is not None:
                    rc = self.nginx_proc.returncode if self.nginx_proc else None
                    log(f"sprtmpsrv exited unexpectedly (code={rc}); restarting stack...")
                    stop_proc("ffmpeg", self.ffmpeg_proc)
                    self.ffmpeg_proc = None
                    stop_proc("sptpservice", self.p2p_proc)
                    self.p2p_proc = None
                    self._start_nginx()
                    self._start_p2p()
                    self.p2p_next_start = 0.0
                    self.ffmpeg_next_start = 0.0
                    continue

                # 2. Check sptpservice health & stall timeout
                bytes_in = query_stat_bytes_in(self.stat_port, "live", self.sn)
                live_active = bytes_in is not None and bytes_in > 0

                if self.p2p_proc is None or self.p2p_proc.poll() is not None:
                    if now >= self.p2p_next_start:
                        rc = self.p2p_proc.returncode if self.p2p_proc else None
                        self.p2p_fail_count += 1
                        delay = self._backoff(self.p2p_fail_count)
                        log(f"sptpservice exited (code={rc}); restarting (attempt #{self.p2p_fail_count}, next backoff={delay}s)...")
                        stop_proc("ffmpeg", self.ffmpeg_proc)
                        self.ffmpeg_proc = None
                        self._start_p2p()
                        self.p2p_next_start = now + delay
                    continue

                if bytes_in is not None and bytes_in > self.last_bytes_in:
                    self.last_bytes_in = bytes_in
                    self.last_progress_time = now
                    if self.p2p_fail_count > 0:
                        self.p2p_fail_count = 0
                elif (now - self.p2p_start_time) > 20.0 and (now - self.last_progress_time) >= self.stall_timeout_sec:
                    self.p2p_fail_count += 1
                    delay = self._backoff(self.p2p_fail_count)
                    log(
                        f"Stream live/{self.sn} stalled for {now - self.last_progress_time:.0f}s "
                        f"(bytes_in={bytes_in}); restarting sptpservice (attempt #{self.p2p_fail_count})..."
                    )
                    stop_proc("ffmpeg", self.ffmpeg_proc)
                    self.ffmpeg_proc = None
                    stop_proc("sptpservice", self.p2p_proc)
                    self.p2p_proc = None
                    time.sleep(min(delay, 5))
                    if self.stopping:
                        break
                    self._start_p2p()
                    self.p2p_next_start = time.monotonic() + delay
                    continue

                # 3. Check ffmpeg AAC/HLS relay
                if self.aac_relay and live_active:
                    if self.ffmpeg_proc is None or self.ffmpeg_proc.poll() is not None:
                        if now >= self.ffmpeg_next_start:
                            if self.ffmpeg_proc is not None:
                                self.ffmpeg_fail_count += 1
                                delay = self._backoff(self.ffmpeg_fail_count)
                                log(
                                    f"ffmpeg relay exited (code={self.ffmpeg_proc.returncode}); "
                                    f"restarting (backoff={delay}s)..."
                                )
                            else:
                                self.ffmpeg_fail_count = 0
                                delay = 2
                            self._start_ffmpeg()
                            self.ffmpeg_next_start = now + delay
                    elif self.ffmpeg_fail_count > 0:
                        vlc_bytes = query_stat_bytes_in(self.stat_port, "vlc", self.sn)
                        if vlc_bytes is not None and vlc_bytes > 0:
                            self.ffmpeg_fail_count = 0

        except Exception as exc:
            log(f"ERROR: {exc}")
            return 1
        finally:
            self._stop_all()

        log("SpotCam Bridge stopped cleanly.")
        return 0


def main() -> int:
    args = parse_args()
    cfg = load_config(args.config)
    if args.uid:
        cfg["uid"] = args.uid
    if args.sn:
        cfg["sn"] = args.sn
    if args.http_port is not None:
        cfg["http_port"] = args.http_port
    if args.stat_port is not None:
        cfg["stat_port"] = args.stat_port
    if args.no_aac:
        cfg["aac_relay"] = False
    if args.max_log_mb is not None:
        cfg["max_log_mb"] = args.max_log_mb
    if args.stall_timeout is not None:
        cfg["stall_timeout_sec"] = args.stall_timeout

    supervisor = BridgeSupervisor(cfg, takeover=args.takeover)
    return supervisor.run()


if __name__ == "__main__":
    sys.exit(main())
