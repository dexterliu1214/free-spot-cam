#!/usr/bin/env python3
"""
FreeSpotCam WebRTC + MSE + HLS Authenticated Reverse Proxy & PTZ Gateway.
Zero third-party dependencies (Python 3 stdlib asyncio only).
"""

import argparse
import asyncio
import base64
import hashlib
import hmac
import http.cookies
import http.cookiejar
import json
import os
import secrets
import sys
import threading
import time
import urllib.parse
import urllib.request
import email.utils
from pathlib import Path
from typing import Dict, List, Optional, Tuple


# MARK: - Password & Session Auth

PBKDF2_ITERATIONS = 200_000
SESSION_COOKIE_NAME = "fsc_session"
SESSION_TTL_SEC = 365 * 24 * 3600
RATE_LIMIT_MAX_FAILS = 8
RATE_LIMIT_WINDOW_SEC = 300


def make_session_cookie(token: str, is_https: bool, ttl: int) -> str:
    expires = email.utils.formatdate(time.time() + ttl, usegmt=True) if ttl > 0 else "Thu, 01 Jan 1970 00:00:00 GMT"
    cookie = (
        f"{SESSION_COOKIE_NAME}={token}; HttpOnly; Path=/; SameSite=Lax; "
        f"Max-Age={ttl}; Expires={expires}"
    )
    if is_https:
        cookie += "; Secure"
    return cookie


def generate_password(length: int = 12) -> str:
    alphabet = "abcdefghjkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789"
    return "".join(secrets.choice(alphabet) for _ in range(length))


def hash_password(password: str, salt: Optional[bytes] = None) -> Tuple[str, str]:
    if salt is None:
        salt = secrets.token_bytes(16)
    dk = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, PBKDF2_ITERATIONS)
    return base64.b64encode(salt).decode("ascii"), base64.b64encode(dk).decode("ascii")


def verify_password(password: str, salt_b64: str, hash_b64: str) -> bool:
    try:
        salt = base64.b64decode(salt_b64)
        expected = base64.b64decode(hash_b64)
    except Exception:
        return False
    dk = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, PBKDF2_ITERATIONS)
    return hmac.compare_digest(dk, expected)


class AuthStore:
    def __init__(self, path: Path, set_password: Optional[str] = None):
        self.path = path
        self.salt_b64 = ""
        self.hash_b64 = ""
        self.secret = b""
        self.generated_password: Optional[str] = None
        self.fail_log: Dict[str, List[float]] = {}
        self._load_or_init(set_password)

    def _load_or_init(self, set_password: Optional[str]) -> None:
        if set_password is not None:
            salt_b64, hash_b64 = hash_password(set_password)
            secret = secrets.token_bytes(32)
            self._save(salt_b64, hash_b64, secret)
            self.salt_b64, self.hash_b64, self.secret = salt_b64, hash_b64, secret
            print(f"[auth] Password updated in {self.path}", flush=True)
            return

        if self.path.exists():
            try:
                data = json.loads(self.path.read_text("utf-8"))
                self.salt_b64 = data["salt"]
                self.hash_b64 = data["hash"]
                self.secret = base64.b64decode(data["secret"])
                return
            except Exception as exc:
                print(f"[auth] Failed reading {self.path}: {exc}; regenerating", file=sys.stderr, flush=True)

        pw = generate_password(12)
        salt_b64, hash_b64 = hash_password(pw)
        secret = secrets.token_bytes(32)
        self._save(salt_b64, hash_b64, secret)
        self.salt_b64, self.hash_b64, self.secret = salt_b64, hash_b64, secret
        self.generated_password = pw
        print(f"[auth] Generated initial web login password: {pw}", flush=True)

    def _save(self, salt_b64: str, hash_b64: str, secret: bytes) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        payload = json.dumps(
            {
                "salt": salt_b64,
                "hash": hash_b64,
                "secret": base64.b64encode(secret).decode("ascii"),
                "iterations": PBKDF2_ITERATIONS,
            },
            indent=2,
        ) + "\n"
        tmp = self.path.with_suffix(".tmp")
        tmp.write_text(payload, "utf-8")
        os.chmod(tmp, 0o600)
        os.replace(tmp, self.path)

    def is_rate_limited(self, client_ip: str) -> bool:
        now = time.time()
        hist = [t for t in self.fail_log.get(client_ip, []) if now - t < RATE_LIMIT_WINDOW_SEC]
        self.fail_log[client_ip] = hist
        return len(hist) >= RATE_LIMIT_MAX_FAILS

    def record_fail(self, client_ip: str) -> None:
        now = time.time()
        hist = [t for t in self.fail_log.get(client_ip, []) if now - t < RATE_LIMIT_WINDOW_SEC]
        hist.append(now)
        self.fail_log[client_ip] = hist

    def clear_fails(self, client_ip: str) -> None:
        self.fail_log.pop(client_ip, None)

    def check_password(self, password: str) -> bool:
        return verify_password(password, self.salt_b64, self.hash_b64)

    def make_token(self) -> str:
        exp = int(time.time()) + SESSION_TTL_SEC
        nonce = secrets.token_hex(8)
        payload = f"{exp}.{nonce}".encode("ascii")
        sig = hmac.new(self.secret, payload, hashlib.sha256).hexdigest()
        return f"{exp}.{nonce}.{sig}"

    def verify_token(self, token: str) -> bool:
        if not token:
            return False
        parts = token.split(".")
        if len(parts) != 3:
            return False
        exp_s, nonce, sig = parts
        try:
            exp = int(exp_s)
        except ValueError:
            return False
        if exp < int(time.time()):
            return False
        payload = f"{exp_s}.{nonce}".encode("ascii")
        expected = hmac.new(self.secret, payload, hashlib.sha256).hexdigest()
        return hmac.compare_digest(sig, expected)


# MARK: - SpotCam Cloud PTZ Client (stdlib urllib)

class SpotCamCloudPtz:
    def __init__(self, config_path: Path, cloud_auth_path: Path):
        self.config_path = config_path
        self.cloud_auth_path = cloud_auth_path
        self.lock = threading.Lock()
        self.cj = http.cookiejar.CookieJar()
        self.opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(self.cj))
        self.logged_in = False
        self.base_url = "https://www.myspotcam.com"
        self.email = ""
        self.password = ""
        self.uid = ""
        self.cid = ""
        self.sn = ""
        self.enabled = False
        self.presets = {"1": "P1", "2": "P2"}
        self.reload_config()

    def reload_config(self) -> None:
        with self.lock:
            self.sn = ""
            self.uid = ""
            self.cid = ""
            self.email = ""
            self.password = ""
            self.base_url = "https://www.myspotcam.com"
            self.enabled = False
            if self.config_path.exists():
                try:
                    c = json.loads(self.config_path.read_text("utf-8"))
                    self.sn = str(c.get("sn", "")).strip()
                    self.uid = str(c.get("uid", "")).strip()
                except Exception:
                    pass
            if self.cloud_auth_path.exists():
                try:
                    a = json.loads(self.cloud_auth_path.read_text("utf-8"))
                    self.base_url = str(a.get("base_url") or self.base_url).rstrip("/")
                    self.email = str(a.get("email", "")).strip()
                    self.password = str(a.get("password", ""))
                    if a.get("uid"):
                        self.uid = str(a["uid"]).strip()
                    if a.get("cid"):
                        self.cid = str(a["cid"]).strip()
                    self.enabled = bool(self.email and self.password)
                except Exception:
                    pass

    def _http(self, path: str, method: str = "POST", form_data: Optional[Dict[str, str]] = None) -> Tuple[int, str, str]:
        url = self.base_url + path
        data = None
        headers = {
            "User-Agent": "Mozilla/5.0 (compatible; FreeSpotCamWebRTC/2.0)",
            "Accept": "application/json, text/plain, */*",
        }
        if form_data is not None:
            data = urllib.parse.urlencode(form_data).encode("utf-8")
            headers["Content-Type"] = "application/x-www-form-urlencoded; charset=UTF-8"
        req = urllib.request.Request(url, data=data, headers=headers, method=method)
        try:
            with self.opener.open(req, timeout=10) as resp:
                body = resp.read().decode("utf-8", errors="replace")
                return resp.status, body, resp.headers.get("Date", "")
        except urllib.error.HTTPError as e:
            body = e.read().decode("utf-8", errors="replace") if e.fp else ""
            return e.code, body, e.headers.get("Date", "") if e.headers else ""
        except Exception as exc:
            return 0, str(exc), ""

    def _ensure_login_locked(self, force: bool = False) -> bool:
        if not self.enabled:
            return False
        if self.logged_in and not force:
            return True
        self.cj.clear()
        srv_ts = int(time.time())
        st, _, date_hdr = self._http("/welcome/get_time", method="GET")
        if date_hdr:
            try:
                dt = email.utils.parsedate_to_datetime(date_hdr)
                srv_ts = int(dt.timestamp())
            except Exception:
                pass
        form = {
            "email": self.email,
            "user_name": self.email,
            "password": self.password,
            "browser": "Chrome 120",
            "loginRemToken": "",
            "time": str(srv_ts),
            "mac": "000000000000",
            "grecaptcharesponse": "",
            "authcode": "",
        }
        st, body, _ = self._http("/account/login", method="POST", form_data=form)
        if st != 200:
            self.logged_in = False
            return False
        try:
            d = json.loads(body)
        except Exception:
            self.logged_in = False
            return False
        if int(d.get("result", 0)) != 1:
            self.logged_in = False
            return False
        if d.get("uid"):
            self.uid = str(d["uid"])
        if not self.cid and self.sn:
            self._resolve_cid_locked()
        self._load_presets_locked()
        self.logged_in = bool(self.uid and self.cid)
        return self.logged_in

    def _resolve_cid_locked(self) -> None:
        st, body, _ = self._http("/myspotcam/myspotcam_json", method="POST", form_data={})
        if st != 200:
            return
        try:
            cams = json.loads(body)
            if isinstance(cams, list):
                for c in cams:
                    if isinstance(c, dict) and str(c.get("sn", "")) == self.sn:
                        if c.get("cid"):
                            self.cid = str(c["cid"])
                        if c.get("uid"):
                            self.uid = str(c["uid"])
                        break
        except Exception:
            pass

    def _load_presets_locked(self) -> None:
        if not (self.uid and self.cid):
            return
        for idx in ("1", "2"):
            st, body, _ = self._http(
                f"/ptzcontrol/get_preset/{self.uid}/{self.cid}",
                method="POST",
                form_data={"index": idx},
            )
            if st == 200:
                try:
                    d = json.loads(body)
                    name = str(d.get("name") or d.get("preset_name") or "").strip()
                    if name:
                        self.presets[idx] = name
                except Exception:
                    pass

    def _post_with_retry_locked(self, path: str, form: Dict[str, str]) -> Tuple[bool, int, str]:
        if not self._ensure_login_locked(False):
            return False, 401, "PTZ cloud login failed"
        st, body, _ = self._http(path, method="POST", form_data=form)
        if st in (401, 403) or (st == 200 and "login" in body.lower() and "result" not in body.lower()):
            if self._ensure_login_locked(True):
                st, body, _ = self._http(path, method="POST", form_data=form)
        return (st == 200), st, body

    def move(self, cmd: str, angle: int = 1) -> Tuple[bool, str]:
        allowed = {"up", "down", "left", "right", "home", "stop"}
        cmd = cmd.strip().lower()
        if cmd not in allowed:
            return False, f"Invalid PTZ cmd: {cmd}"
        angle = max(0, min(45, int(angle)))
        with self.lock:
            if not self.enabled:
                return False, "PTZ not configured"
            if not self._ensure_login_locked(False):
                return False, "Cloud login failed"
            ok, st, body = self._post_with_retry_locked(
                f"/ptzcontrol/move/{self.uid}/{self.cid}",
                {"cmd": cmd, "angle": str(angle)},
            )
            return ok, f"HTTP {st}" if not ok else "OK"

    def preset(self, index: int) -> Tuple[bool, str]:
        idx = 1 if int(index) <= 1 else 2
        with self.lock:
            if not self.enabled:
                return False, "PTZ not configured"
            if not self._ensure_login_locked(False):
                return False, "Cloud login failed"
            ok, st, _ = self._post_with_retry_locked(
                f"/ptzcontrol/move_to_preset/{self.uid}/{self.cid}",
                {"index": str(idx)},
            )
            return ok, f"HTTP {st}" if not ok else f"Preset {idx}"


# MARK: - HTTP & WebSocket Reverse Proxy Server

def parse_http_headers(raw: bytes) -> Tuple[str, str, Dict[str, str]]:
    text = raw.decode("iso-8859-1", errors="replace")
    lines = text.split("\r\n")
    req_line = lines[0].split(" ", 2)
    method = req_line[0] if len(req_line) >= 1 else ""
    target = req_line[1] if len(req_line) >= 2 else "/"
    headers: Dict[str, str] = {}
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            headers[k.strip().lower()] = v.strip()
    return method, target, headers


def get_session_token(headers: Dict[str, str]) -> str:
    cookie_hdr = headers.get("cookie", "")
    if not cookie_hdr:
        return ""
    c = http.cookies.SimpleCookie()
    try:
        c.load(cookie_hdr)
    except Exception:
        return ""
    m = c.get(SESSION_COOKIE_NAME)
    return m.value if m else ""


def get_client_ip(headers: Dict[str, str], peername) -> str:
    cf = headers.get("cf-connecting-ip", "").strip()
    if cf:
        return cf
    xff = headers.get("x-forwarded-for", "").strip()
    if xff:
        return xff.split(",")[0].strip()
    if isinstance(peername, tuple) and peername:
        return str(peername[0])
    return "unknown"


async def send_response(
    writer: asyncio.StreamWriter,
    status: int,
    reason: str,
    content_type: str,
    body: bytes,
    extra_headers: Optional[List[Tuple[str, str]]] = None,
) -> None:
    lines = [
        f"HTTP/1.1 {status} {reason}",
        f"Content-Type: {content_type}",
        f"Content-Length: {len(body)}",
        "Cache-Control: no-store",
        "X-Content-Type-Options: nosniff",
        "Connection: close",
    ]
    if extra_headers:
        for k, v in extra_headers:
            lines.append(f"{k}: {v}")
    raw = ("\r\n".join(lines) + "\r\n\r\n").encode("iso-8859-1") + body
    writer.write(raw)
    await writer.drain()


async def send_json(
    writer: asyncio.StreamWriter,
    obj: dict,
    status: int = 200,
    reason: str = "OK",
    extra_headers: Optional[List[Tuple[str, str]]] = None,
) -> None:
    body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
    await send_response(writer, status, reason, "application/json; charset=utf-8", body, extra_headers)


async def send_redirect(
    writer: asyncio.StreamWriter,
    location: str,
    extra_headers: Optional[List[Tuple[str, str]]] = None,
) -> None:
    hdrs = [("Location", location)]
    if extra_headers:
        hdrs.extend(extra_headers)
    await send_response(writer, 302, "Found", "text/plain; charset=utf-8", b"", hdrs)


async def pipe_stream(reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
    try:
        while True:
            chunk = await reader.read(65536)
            if not chunk:
                break
            writer.write(chunk)
            await writer.drain()
    except (ConnectionResetError, BrokenPipeError, asyncio.CancelledError, OSError):
        pass
    finally:
        try:
            if writer.can_write_eof():
                writer.write_eof()
        except Exception:
            pass


class WebGateway:
    def __init__(
        self,
        go2rtc_host: str,
        go2rtc_port: int,
        web_dir: Path,
        auth: AuthStore,
        ptz: SpotCamCloudPtz,
    ):
        self.go2rtc_host = go2rtc_host
        self.go2rtc_port = go2rtc_port
        self.web_dir = web_dir
        self.auth = auth
        self.ptz = ptz

    async def proxy_raw(
        self,
        method: str,
        target: str,
        headers: Dict[str, str],
        body: bytes,
        client_reader: asyncio.StreamReader,
        client_writer: asyncio.StreamWriter,
        is_websocket: bool,
    ) -> None:
        try:
            up_reader, up_writer = await asyncio.wait_for(
                asyncio.open_connection(self.go2rtc_host, self.go2rtc_port),
                timeout=5.0,
            )
        except Exception as exc:
            await send_json(client_writer, {"ok": False, "error": f"go2rtc unavailable: {exc}"}, 502, "Bad Gateway")
            return

        fwd_lines = [
            f"{method} {target} HTTP/1.1",
            f"Host: {self.go2rtc_host}:{self.go2rtc_port}",
        ]
        skip = {"host", "cookie", "authorization", "accept-encoding", "connection", "origin"}
        for k, v in headers.items():
            if k in skip:
                continue
            fwd_lines.append(f"{k}: {v}")
        if is_websocket:
            fwd_lines.append("Connection: Upgrade")
        else:
            fwd_lines.append("Connection: close")
        if body and "content-length" not in headers:
            fwd_lines.append(f"Content-Length: {len(body)}")
        up_writer.write(("\r\n".join(fwd_lines) + "\r\n\r\n").encode("iso-8859-1") + body)
        await up_writer.drain()

        if is_websocket:
            t1 = asyncio.create_task(pipe_stream(up_reader, client_writer))
            t2 = asyncio.create_task(pipe_stream(client_reader, up_writer))
            done, pending = await asyncio.wait({t1, t2}, return_when=asyncio.FIRST_COMPLETED)
            for p in pending:
                p.cancel()
            await asyncio.gather(*pending, return_exceptions=True)
        else:
            await pipe_stream(up_reader, client_writer)

        try:
            up_writer.close()
            await up_writer.wait_closed()
        except Exception:
            pass

    async def handle_client(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        peer = writer.get_extra_info("peername")
        try:
            raw_hdr = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), timeout=15.0)
        except Exception:
            writer.close()
            return

        if len(raw_hdr) > 32768:
            await send_response(writer, 431, "Request Header Fields Too Large", "text/plain", b"Header too large")
            writer.close()
            return

        method, target, headers = parse_http_headers(raw_hdr[:-4])
        parsed = urllib.parse.urlsplit(target)
        path = parsed.path or "/"

        cl_str = headers.get("content-length", "0")
        try:
            content_len = max(0, min(1_048_576, int(cl_str)))
        except ValueError:
            content_len = 0

        body = b""
        if content_len > 0:
            try:
                body = await asyncio.wait_for(reader.readexactly(content_len), timeout=15.0)
            except Exception:
                writer.close()
                return

        is_https = (
            headers.get("x-forwarded-proto", "").lower() == "https"
            or bool(headers.get("tailscale-funnel-request"))
        )
        cookie_token = get_session_token(headers)
        authed = self.auth.verify_token(cookie_token)
        client_ip = get_client_ip(headers, peer)

        try:
            # --- Public routes ---
            if method == "GET" and path == "/login":
                if authed:
                    await send_redirect(writer, "/")
                else:
                    html = (self.web_dir / "login.html").read_bytes()
                    await send_response(writer, 200, "OK", "text/html; charset=utf-8", html)
                return

            if method == "POST" and path == "/login":
                if self.auth.is_rate_limited(client_ip):
                    await send_json(writer, {"ok": False, "error": "嘗試次數過多，請 5 分鐘後再試"}, 429, "Too Many Requests")
                    return
                pw = ""
                ct = headers.get("content-type", "")
                if "json" in ct:
                    try:
                        pw = str(json.loads(body.decode("utf-8")).get("password", ""))
                    except Exception:
                        pw = ""
                else:
                    qs = urllib.parse.parse_qs(body.decode("utf-8", errors="replace"))
                    pw = qs.get("password", [""])[0]
                if not self.auth.check_password(pw):
                    self.auth.record_fail(client_ip)
                    await asyncio.sleep(0.35)
                    await send_json(writer, {"ok": False, "error": "密碼錯誤"}, 401, "Unauthorized")
                    return
                self.auth.clear_fails(client_ip)
                tok = self.auth.make_token()
                cookie = make_session_cookie(tok, is_https, SESSION_TTL_SEC)
                await send_json(writer, {"ok": True}, 200, "OK", [("Set-Cookie", cookie)])
                return

            if method == "POST" and path == "/logout":
                cookie = make_session_cookie("", is_https, 0)
                await send_json(writer, {"ok": True}, 200, "OK", [("Set-Cookie", cookie)])
                return

            if method == "GET" and path == "/health":
                await send_json(writer, {"ok": True})
                return

            # --- Auth guard for all remaining routes ---
            if not authed:
                if path == "/" or path == "/index.html":
                    await send_redirect(writer, "/login")
                else:
                    await send_json(writer, {"ok": False, "error": "Unauthorized"}, 401, "Unauthorized")
                return

            # --- Authenticated Web UI (sliding 365-day cookie refresh) ---
            if method == "GET" and (path == "/" or path == "/index.html"):
                html = (self.web_dir / "index.html").read_bytes()
                refreshed = make_session_cookie(self.auth.make_token(), is_https, SESSION_TTL_SEC)
                await send_response(writer, 200, "OK", "text/html; charset=utf-8", html, [("Set-Cookie", refreshed)])
                return

            # --- Info & PTZ APIs ---
            if method == "GET" and path == "/api/info":
                await send_json(
                    writer,
                    {
                        "ok": True,
                        "sn": self.ptz.sn,
                        "ptz_enabled": self.ptz.enabled,
                        "presets": self.ptz.presets,
                    },
                )
                return

            if method == "POST" and path == "/api/ptz/move":
                try:
                    d = json.loads(body.decode("utf-8") or "{}")
                except Exception:
                    await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                    return
                cmd = str(d.get("cmd", ""))
                angle = int(d.get("angle", 1))
                ok, msg = await asyncio.to_thread(self.ptz.move, cmd, angle)
                await send_json(writer, {"ok": ok, "message": msg}, 200 if ok else 502, "OK" if ok else "Bad Gateway")
                return

            if method == "POST" and path == "/api/ptz/stop":
                ok, msg = await asyncio.to_thread(self.ptz.move, "stop", 0)
                await send_json(writer, {"ok": ok, "message": msg}, 200 if ok else 502, "OK" if ok else "Bad Gateway")
                return

            if method == "POST" and path == "/api/ptz/preset":
                try:
                    d = json.loads(body.decode("utf-8") or "{}")
                except Exception:
                    await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                    return
                idx = int(d.get("index", 1))
                ok, msg = await asyncio.to_thread(self.ptz.preset, idx)
                await send_json(writer, {"ok": ok, "message": msg}, 200 if ok else 502, "OK" if ok else "Bad Gateway")
                return

            # --- Authenticated go2rtc streaming proxy ---
            if path == "/api/ws" and headers.get("upgrade", "").lower() == "websocket":
                origin = headers.get("origin", "")
                req_host = headers.get("host", "")
                if origin and req_host:
                    orig_host = urllib.parse.urlsplit(origin).netloc.lower()
                    if orig_host and orig_host != req_host.lower():
                        await send_json(writer, {"ok": False, "error": "Cross-origin WebSocket rejected"}, 403, "Forbidden")
                        return
                await self.proxy_raw(method, target, headers, b"", reader, writer, is_websocket=True)
                return

            allowed_proxy = (
                path == "/api/webrtc"
                or path == "/api/stream.mp4"
                or path == "/api/stream.m3u8"
                or path.startswith("/api/hls/")
            )
            if allowed_proxy:
                await self.proxy_raw(method, target, headers, body, reader, writer, is_websocket=False)
                return

            await send_json(writer, {"ok": False, "error": "Not found"}, 404, "Not Found")
        except Exception as exc:
            try:
                await send_json(writer, {"ok": False, "error": str(exc)}, 500, "Internal Server Error")
            except Exception:
                pass
        finally:
            try:
                writer.close()
                await writer.wait_closed()
            except Exception:
                pass


async def run_server(args: argparse.Namespace) -> None:
    auth = AuthStore(Path(args.auth_file), set_password=args.set_password)
    if args.set_password is not None:
        return

    g_host, g_port_s = args.go2rtc.rsplit(":", 1)
    ptz = SpotCamCloudPtz(Path(args.config), Path(args.cloud_auth))
    web_dir = Path(__file__).resolve().parent / "web"
    gw = WebGateway(g_host, int(g_port_s), web_dir, auth, ptz)

    server = await asyncio.start_server(gw.handle_client, args.host, args.port, limit=131072)
    addrs = ", ".join(str(s.getsockname()) for s in server.sockets)
    print(f"[gateway] Listening on {addrs} -> go2rtc {args.go2rtc}", flush=True)
    async with server:
        await server.serve_forever()


def main() -> None:
    base_dir = Path(__file__).resolve().parent
    root_dir = base_dir.parent
    parser = argparse.ArgumentParser(description="FreeSpotCam Authenticated WebRTC Gateway")
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8088)
    parser.add_argument("--go2rtc", default="127.0.0.1:1984")
    parser.add_argument("--config", default=str(root_dir / "config.json"))
    parser.add_argument("--cloud-auth", default=str(root_dir / "cloud_auth.json"))
    parser.add_argument("--auth-file", default=str(base_dir / "web_auth.json"))
    parser.add_argument("--set-password", default=None, help="Set login password and exit")
    args = parser.parse_args()
    try:
        asyncio.run(run_server(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
