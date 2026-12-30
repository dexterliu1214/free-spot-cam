#!/usr/bin/env python3
"""
FreeSpotCam WebRTC + MSE + HLS Authenticated Reverse Proxy & PTZ Gateway.
Zero third-party dependencies (Python 3 stdlib asyncio only).
"""

import argparse
import asyncio
import atexit
import hashlib
import hmac
import http.cookies
import http.cookiejar
import importlib.util
import ipaddress
import json
import math
import os
import re
import secrets
import signal
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request
import wave
import email.utils
from pathlib import Path
from typing import Dict, List, Optional, Tuple


# MARK: - Device Whitelist & Pairing Auth

DEVICE_COOKIE_NAME = "fsc_device"
DEVICE_TTL_SEC = 365 * 24 * 3600
PAIR_TTL_SEC = 60
PAIR_MAX_PENDING = 5
PAIR_RATE_LIMIT_MAX = 4
PAIR_RATE_LIMIT_WINDOW_SEC = 600


def make_cookie(name: str, value: str, is_https: bool, ttl: int) -> str:
    expires = email.utils.formatdate(time.time() + ttl, usegmt=True) if ttl > 0 else "Thu, 01 Jan 1970 00:00:00 GMT"
    cookie = f"{name}={value}; HttpOnly; Path=/; SameSite=Lax; Max-Age={ttl}; Expires={expires}"
    if is_https:
        cookie += "; Secure"
    return cookie


def summarize_ua(ua: str) -> str:
    u = (ua or "").lower()
    os_name = "BROWSER"
    if "iphone" in u:
        os_name = "IPHONE"
    elif "ipad" in u:
        os_name = "IPAD"
    elif "android" in u:
        os_name = "ANDROID"
    elif "mac os x" in u or "macintosh" in u:
        os_name = "MAC"
    elif "windows" in u:
        os_name = "WINDOWS"
    elif "linux" in u:
        os_name = "LINUX"

    browser = ""
    if "edg/" in u or "edgios/" in u:
        browser = "EDGE"
    elif "crios/" in u or ("chrome/" in u and "edg/" not in u):
        browser = "CHROME"
    elif "fxios/" in u or "firefox/" in u:
        browser = "FIREFOX"
    elif "safari/" in u and "chrome/" not in u:
        browser = "SAFARI"
    return f"{os_name} / {browser}" if browser else os_name


def sanitize_ascii_label(text: str, fallback: str) -> str:
    cleaned = "".join(ch if 32 <= ord(ch) < 127 else " " for ch in (text or ""))
    cleaned = " ".join(cleaned.split()).strip()
    if not cleaned:
        return fallback[:24].upper()
    return cleaned[:24].upper()


class GeoIpResolver:
    """Cached IPv4/IPv6 reverse geolocation (ip-api.com primary, ipwho.is fallback)."""

    TAILSCALE_NET = ipaddress.ip_network("100.64.0.0/10")
    CACHE_TTL_SEC = 24 * 3600

    def __init__(self):
        self.lock = threading.Lock()
        self.cache: Dict[str, Tuple[float, str, str]] = {}

    @staticmethod
    def _clean_ascii(text: str, max_len: int = 24) -> str:
        out = []
        for ch in (text or ""):
            o = ord(ch)
            if 32 <= o < 127 and ch not in ",()":
                out.append(ch)
            elif ch in ",()":
                out.append(" ")
        s = " ".join("".join(out).split()).upper()
        return s[:max_len].strip()

    def lookup(self, ip_str: str) -> Tuple[str, str]:
        """Returns (display_location, pi_geo_ascii)."""
        ip_s = (ip_str or "").strip()
        if not ip_s:
            return "未知位置", "UNKNOWN"
        try:
            addr = ipaddress.ip_address(ip_s)
            if addr.is_loopback:
                return "本機", "LOCALHOST"
            if addr.version == 4 and addr in self.TAILSCALE_NET:
                return "Tailscale 內網", "TAILSCALE"
            if addr.is_private or addr.is_link_local:
                return "區網", "LAN"
        except ValueError:
            return ip_s, self._clean_ascii(ip_s, 24) or "UNKNOWN"

        now = time.time()
        with self.lock:
            hit = self.cache.get(ip_s)
            if hit and now < hit[0]:
                return hit[1], hit[2]

        display_loc = ""
        pi_geo = ""

        # Primary: ip-api.com
        try:
            url = f"http://ip-api.com/json/{urllib.parse.quote(ip_s)}?fields=status,country,countryCode,regionName,city,isp"
            req = urllib.request.Request(url, headers={"User-Agent": "FreeSpotCam/2.0"})
            with urllib.request.urlopen(req, timeout=2.5) as resp:
                d = json.loads(resp.read().decode("utf-8", errors="replace"))
            if d.get("status") == "success":
                city = str(d.get("city") or d.get("regionName") or "").strip()
                cc = str(d.get("countryCode") or "").strip()
                country = str(d.get("country") or cc).strip()
                isp = str(d.get("isp") or "").strip()
                if "Co., Ltd." in isp:
                    isp = isp.replace("Co., Ltd.", "").strip()
                parts = [p for p in (city, cc or country) if p]
                display_loc = ", ".join(parts) if parts else country
                if isp and display_loc:
                    display_loc += f" ({isp})"
                pi_parts = [p for p in (city, cc or country) if p]
                pi_geo = self._clean_ascii(" / ".join(pi_parts), 24)
        except Exception:
            pass

        # Fallback: ipwho.is
        if not display_loc:
            try:
                url = f"https://ipwho.is/{urllib.parse.quote(ip_s)}"
                req = urllib.request.Request(url, headers={"User-Agent": "FreeSpotCam/2.0"})
                with urllib.request.urlopen(req, timeout=2.5) as resp:
                    d = json.loads(resp.read().decode("utf-8", errors="replace"))
                if d.get("success"):
                    city = str(d.get("city") or d.get("region") or "").strip()
                    cc = str(d.get("country_code") or "").strip()
                    country = str(d.get("country") or cc).strip()
                    isp = str((d.get("connection") or {}).get("isp") or "").strip()
                    parts = [p for p in (city, cc or country) if p]
                    display_loc = ", ".join(parts) if parts else country
                    if isp and display_loc:
                        display_loc += f" ({isp})"
                    pi_parts = [p for p in (city, cc or country) if p]
                    pi_geo = self._clean_ascii(" / ".join(pi_parts), 24)
            except Exception:
                pass

        if not display_loc:
            display_loc = "未知位置"
        if not pi_geo:
            pi_geo = "UNKNOWN"

        with self.lock:
            self.cache[ip_s] = (now + self.CACHE_TTL_SEC, display_loc, pi_geo)
        return display_loc, pi_geo


class DeviceWhitelistStore:
    def __init__(self, path: Path):
        self.path = path
        self.lock = threading.Lock()
        self.devices: Dict[str, dict] = {}
        self.dirty = False
        self.last_save = 0.0
        self._load()

    def _load(self) -> None:
        if not self.path.exists():
            return
        try:
            data = json.loads(self.path.read_text("utf-8"))
            if isinstance(data, dict) and isinstance(data.get("devices"), dict):
                self.devices = data["devices"]
        except Exception as exc:
            print(f"[devices] Failed reading {self.path}: {exc}", file=sys.stderr, flush=True)

    def _save_locked(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        payload = json.dumps({"devices": self.devices}, ensure_ascii=False, indent=2) + "\n"
        tmp = self.path.with_suffix(".tmp")
        tmp.write_text(payload, "utf-8")
        os.chmod(tmp, 0o600)
        os.replace(tmp, self.path)
        self.dirty = False
        self.last_save = time.time()

    def approve(self, name: str, ua_summary: str, client_ip: str, location: str = "", geo: str = "") -> Tuple[str, str]:
        device_id = secrets.token_hex(8)
        secret_hex = secrets.token_hex(32)
        token_hash = hashlib.sha256(secret_hex.encode("ascii")).hexdigest()
        now_iso = time.strftime("%Y-%m-%d %H:%M:%S")
        with self.lock:
            self.devices[device_id] = {
                "device_id": device_id,
                "token_hash": token_hash,
                "name": (name or "").strip()[:48] or ua_summary,
                "ua_summary": ua_summary,
                "approved_at": now_iso,
                "last_seen": now_iso,
                "last_ip": client_ip,
                "location": location,
                "geo": geo,
            }
            self._save_locked()
        return device_id, f"{device_id}.{secret_hex}"

    def set_location(self, device_id: str, ip: str, location: str, geo: str = "") -> None:
        with self.lock:
            entry = self.devices.get(device_id)
            if not entry:
                return
            if entry.get("last_ip") == ip and (entry.get("location") != location or entry.get("geo") != geo):
                entry["location"] = location
                if geo:
                    entry["geo"] = geo
                self._save_locked()

    def verify_cookie(self, cookie_val: str, client_ip: str) -> Optional[str]:
        if not cookie_val or "." not in cookie_val:
            return None
        device_id, secret_hex = cookie_val.split(".", 1)
        if not device_id or not secret_hex:
            return None
        cand_hash = hashlib.sha256(secret_hex.encode("ascii")).hexdigest()
        with self.lock:
            entry = self.devices.get(device_id)
            if not entry:
                return None
            if not hmac.compare_digest(cand_hash, str(entry.get("token_hash", ""))):
                return None
            entry["last_seen"] = time.strftime("%Y-%m-%d %H:%M:%S")
            if client_ip and entry.get("last_ip") != client_ip:
                entry["last_ip"] = client_ip
                entry["location"] = ""
                entry["geo"] = ""
                self.dirty = True
            elif time.time() - self.last_save > 300:
                self.dirty = True
            if self.dirty and time.time() - self.last_save > 10:
                self._save_locked()
            return device_id

    def list_devices(self, current_device_id: Optional[str] = None) -> List[dict]:
        with self.lock:
            out = []
            for dev_id, entry in self.devices.items():
                out.append(
                    {
                        "device_id": dev_id,
                        "name": entry.get("name", ""),
                        "ua_summary": entry.get("ua_summary", ""),
                        "approved_at": entry.get("approved_at", ""),
                        "last_seen": entry.get("last_seen", ""),
                        "last_ip": entry.get("last_ip", ""),
                        "location": entry.get("location", ""),
                        "geo": entry.get("geo", ""),
                        "current": (dev_id == current_device_id),
                    }
                )
            out.sort(key=lambda x: x.get("approved_at", ""), reverse=True)
            return out

    def revoke(self, device_id: str) -> bool:
        with self.lock:
            if device_id in self.devices:
                del self.devices[device_id]
                self._save_locked()
                return True
            return False


class PairingManager:
    def __init__(self, devices: DeviceWhitelistStore):
        self.devices = devices
        self.lock = threading.Lock()
        self.requests: Dict[str, dict] = {}
        self.ip_hist: Dict[str, List[float]] = {}

    def _cleanup_locked(self) -> None:
        now = time.time()
        expired = [rid for rid, r in self.requests.items() if now > r["expires_at"] + 30]
        for rid in expired:
            del self.requests[rid]
        for rid, r in self.requests.items():
            if r["status"] == "pending" and now >= r["expires_at"]:
                r["status"] = "expired"

    def create_request(self, name: str, ua: str, client_ip: str, location: str = "", geo: str = "UNKNOWN") -> Tuple[bool, dict]:
        now = time.time()
        ua_sum = summarize_ua(ua)
        clean_name = " ".join((name or "").split()).strip()[:48]
        ascii_label = sanitize_ascii_label(clean_name, ua_sum)
        with self.lock:
            self._cleanup_locked()
            hist = [t for t in self.ip_hist.get(client_ip, []) if now - t < PAIR_RATE_LIMIT_WINDOW_SEC]
            if len(hist) >= PAIR_RATE_LIMIT_MAX:
                self.ip_hist[client_ip] = hist
                return False, {"error": "請求過於頻繁，請稍後再試", "status_code": 429}
            pending_cnt = sum(1 for r in self.requests.values() if r["status"] == "pending")
            if pending_cnt >= PAIR_MAX_PENDING:
                return False, {"error": "目前等待核准的裝置過多，請稍後再試", "status_code": 429}
            hist.append(now)
            self.ip_hist[client_ip] = hist
            req_id = secrets.token_hex(8)
            claim_secret = secrets.token_hex(16)
            code = f"{secrets.randbelow(10000):04d}"
            self.requests[req_id] = {
                "req_id": req_id,
                "claim_secret": claim_secret,
                "code": code,
                "name": clean_name or ua_sum,
                "label": ascii_label,
                "ua": ua_sum,
                "ip": client_ip,
                "location": location,
                "geo": geo or "UNKNOWN",
                "created_at": now,
                "expires_at": now + PAIR_TTL_SEC,
                "status": "pending",
                "attempts": 0,
                "issued_cookie": None,
                "device_id": None,
            }
            # Security: NEVER return `code` to the web client; it is displayed only on the Pi touchscreen.
            return True, {
                "ok": True,
                "req_id": req_id,
                "claim_secret": claim_secret,
                "expires_in": PAIR_TTL_SEC,
            }

    def get_oldest_pending(self) -> dict:
        now = time.time()
        with self.lock:
            self._cleanup_locked()
            pend = [r for r in self.requests.values() if r["status"] == "pending" and now < r["expires_at"]]
            if not pend:
                return {"has_pending": False}
            pend.sort(key=lambda r: r["created_at"])
            r = pend[0]
            return {
                "has_pending": True,
                "req_id": r["req_id"],
                "code": r["code"],
                "label": r["label"],
                "ua": r["ua"],
                "ip": r["ip"],
                "geo": r.get("geo") or "UNKNOWN",
                "location": r.get("location") or "",
                "remaining": max(1, int(round(r["expires_at"] - now))),
            }

    def decide(self, req_id: str, allow: bool) -> Tuple[bool, str]:
        with self.lock:
            self._cleanup_locked()
            r = self.requests.get(req_id)
            if not r:
                return False, "not_found"
            if r["status"] != "pending":
                return False, r["status"]
            if allow:
                r["status"] = "approved"
                dev_id, cookie_val = self.devices.approve(r["name"], r["ua"], r["ip"], r.get("location", ""), r.get("geo", ""))
                r["device_id"] = dev_id
                r["issued_cookie"] = cookie_val
                print(f"[pair] Approved device {dev_id} ({r['name']} / {r['ip']})", flush=True)
            else:
                r["status"] = "denied"
                print(f"[pair] Denied request {req_id} ({r['name']} / {r['ip']})", flush=True)
            return True, r["status"]

    def verify_code(self, req_id: str, claim_secret: str, code: str) -> Tuple[int, dict, Optional[str]]:
        now = time.time()
        clean_code = "".join(ch for ch in (code or "") if ch.isdigit())
        with self.lock:
            self._cleanup_locked()
            r = self.requests.get(req_id)
            if not r or not hmac.compare_digest(claim_secret or "", r["claim_secret"]):
                return 401, {"ok": False, "status": "expired", "error": "驗證碼已逾時，請重新取得"}, None
            if r["status"] == "denied":
                del self.requests[req_id]
                return 403, {"ok": False, "status": "denied", "error": "樹莓派端已取消此請求"}, None
            if r["status"] != "pending" or now >= r["expires_at"]:
                self.requests.pop(req_id, None)
                return 401, {"ok": False, "status": "expired", "error": "驗證碼已逾時，請重新取得"}, None
            if len(clean_code) != 4 or not hmac.compare_digest(clean_code, r["code"]):
                r["attempts"] = int(r.get("attempts", 0)) + 1
                left = 3 - r["attempts"]
                if left <= 0:
                    del self.requests[req_id]
                    print(f"[pair] Locked request {req_id} after 3 wrong codes ({r['ip']})", flush=True)
                    return 401, {"ok": False, "status": "locked", "error": "錯誤次數過多，請重新取得驗證碼"}, None
                return 401, {
                    "ok": False,
                    "status": "wrong_code",
                    "remaining_attempts": left,
                    "error": f"驗證碼錯誤（剩餘 {left} 次機會）",
                }, None
            dev_id, cookie_val = self.devices.approve(r["name"], r["ua"], r["ip"], r.get("location", ""), r.get("geo", ""))
            del self.requests[req_id]
            print(f"[pair] Verified & approved device {dev_id} ({r['name']} / {r.get('location') or r['ip']})", flush=True)
            return 200, {"ok": True, "status": "approved"}, cookie_val

    def poll(self, req_id: str, claim_secret: str) -> Tuple[dict, Optional[str]]:
        now = time.time()
        with self.lock:
            self._cleanup_locked()
            r = self.requests.get(req_id)
            if not r or not hmac.compare_digest(claim_secret or "", r["claim_secret"]):
                return {"ok": False, "status": "expired"}, None
            st = r["status"]
            if st in ("denied", "expired"):
                del self.requests[req_id]
                return {"ok": True, "status": st}, None
            return {
                "ok": True,
                "status": "pending",
                "remaining": max(0, int(round(r["expires_at"] - now))),
            }, None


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


# MARK: - Camera Speaker Audio Manager (LAN OWSP Talkback)

MAX_AUDIO_UPLOAD_BYTES = 200 * 1024 * 1024
ALLOWED_AUDIO_EXTS = {".mp3", ".wav", ".m4a", ".aac", ".ogg", ".flac", ".opus"}

BUILTIN_AUDIO_PRESETS = [
    {
        "id": "preset:pink",
        "name": "粉紅噪音（柔和助眠）",
        "label": "PINK NOISE",
        "kind": "preset",
        "filter": "anoisesrc=color=pink:sample_rate=8000:amplitude=0.45",
        "af": "highpass=f=120,lowpass=f=2600",
    },
    {
        "id": "preset:brown",
        "name": "褐噪音（低沉雨聲感）",
        "label": "BROWN NOISE",
        "kind": "preset",
        "filter": "anoisesrc=color=brown:sample_rate=8000:amplitude=0.55",
        "af": "highpass=f=100,lowpass=f=2000",
    },
    {
        "id": "preset:white",
        "name": "白噪音（輕柔噓聲）",
        "label": "WHITE NOISE",
        "kind": "preset",
        "filter": "anoisesrc=color=white:sample_rate=8000:amplitude=0.32",
        "af": "highpass=f=150,lowpass=f=2800",
    },
    {
        "id": "preset:lullaby",
        "name": "溫柔八音盒（小星星）",
        "label": "TWINKLE LULLABY",
        "kind": "preset",
        "wav": "twinkle_musicbox.wav",
        "af": "highpass=f=100,lowpass=f=3400",
    },
]


def _ascii_track_label(stem: str, idx: int) -> str:
    ascii_only = "".join(ch if 32 <= ord(ch) < 127 else " " for ch in (stem or ""))
    alnum_count = sum(1 for ch in ascii_only if ch.isalnum())
    if alnum_count >= 2:
        return sanitize_ascii_label(ascii_only, f"CUSTOM TRACK {idx}")
    return f"CUSTOM TRACK {idx}"


def _synthesize_musicbox_wav(out_path: Path) -> None:
    """Synthesize a gentle 8kHz mono music-box Twinkle Twinkle Little Star WAV using stdlib only."""
    sr = 8000
    beat_sec = 60.0 / 68.0
    notes_hz = {
        "C5": 523.25,
        "D5": 587.33,
        "E5": 659.25,
        "F5": 698.46,
        "G5": 783.99,
        "A5": 880.00,
    }
    melody = [
        ("C5", 1), ("C5", 1), ("G5", 1), ("G5", 1), ("A5", 1), ("A5", 1), ("G5", 2),
        ("F5", 1), ("F5", 1), ("E5", 1), ("E5", 1), ("D5", 1), ("D5", 1), ("C5", 2),
        ("G5", 1), ("G5", 1), ("F5", 1), ("F5", 1), ("E5", 1), ("E5", 1), ("D5", 2),
        ("G5", 1), ("G5", 1), ("F5", 1), ("F5", 1), ("E5", 1), ("E5", 1), ("D5", 2),
        ("C5", 1), ("C5", 1), ("G5", 1), ("G5", 1), ("A5", 1), ("A5", 1), ("G5", 2),
        ("F5", 1), ("F5", 1), ("E5", 1), ("E5", 1), ("D5", 1), ("D5", 1), ("C5", 2),
        (None, 2),
    ]
    samples = bytearray()
    for note, beats in melody:
        n_samp = int(round(beats * beat_sec * sr))
        if note is None:
            samples.extend(b"\x00\x00" * n_samp)
            continue
        freq = notes_hz[note]
        decay = 3.2 if beats == 1 else 2.2
        attack_len = max(1, int(0.012 * sr))
        for i in range(n_samp):
            t = i / sr
            env = math.exp(-decay * t)
            if i < attack_len:
                env *= i / attack_len
            # Pure gentle bell: fundamental + soft 2nd harmonic
            val = 0.60 * env * (
                0.82 * math.sin(2.0 * math.pi * freq * t)
                + 0.18 * math.sin(4.0 * math.pi * freq * t) * math.exp(-2.0 * t)
            )
            s = max(-32767, min(32767, int(round(val * 24000))))
            samples.extend(struct.pack("<h", s))

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = out_path.with_suffix(".tmp")
    with wave.open(str(tmp), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(sr)
        wf.writeframes(samples)
    os.replace(tmp, out_path)


def sanitize_audio_filename(raw_name: str) -> Optional[str]:
    base = Path(raw_name.replace("\\", "/")).name.strip()
    if not base or base.startswith("."):
        return None
    stem = Path(base).stem.strip()
    ext = Path(base).suffix.lower()
    if ext not in ALLOWED_AUDIO_EXTS:
        return None
    # Strip control chars and shell/path metachars while keeping CJK & friendly punctuation.
    stem = re.sub(r'[\\/:*?"<>|\x00-\x1f\x7f]+', "_", stem)
    stem = " ".join(stem.split()).strip(" .")
    if not stem:
        stem = "track"
    stem = stem[:64]
    return stem + ext


class SpeakerAudioManager:
    def __init__(self, base_dir: Path, config_path: Path):
        self.base_dir = base_dir
        self.config_path = config_path
        self.music_dir = base_dir / "music"
        self.presets_dir = base_dir / ".presets"
        self.vol_file = base_dir / ".talkback_vol"
        self.talkback_bin = base_dir / "fsc_talkback"
        self.music_dir.mkdir(parents=True, exist_ok=True)
        self.presets_dir.mkdir(parents=True, exist_ok=True)

        self.lock = threading.Lock()
        self.ff_proc: Optional[subprocess.Popen] = None
        self.tb_proc: Optional[subprocess.Popen] = None
        self.playing = False
        self.track_id = ""
        self.track_name = ""
        self.volume = 35
        self.loop = True
        self.timer_min = 0
        self.stop_at = 0.0
        self.last_error = ""
        self.session_gen = 0
        self._write_vol_file(self.volume)

    def _write_vol_file(self, vol: int) -> None:
        v = max(0, min(100, int(vol)))
        tmp = self.vol_file.with_suffix(".tmp")
        tmp.write_text(f"{v}\n", encoding="ascii")
        os.replace(tmp, self.vol_file)

    def _ensure_lullaby_wav(self) -> Path:
        wav_path = self.presets_dir / "twinkle_musicbox.wav"
        if not wav_path.exists():
            _synthesize_musicbox_wav(wav_path)
        return wav_path

    def list_tracks(self) -> List[dict]:
        tracks = [
            {"id": p["id"], "name": p["name"], "label": p["label"], "kind": "preset"}
            for p in BUILTIN_AUDIO_PRESETS
        ]
        try:
            files = sorted(self.music_dir.iterdir(), key=lambda x: x.name.lower())
        except OSError:
            files = []
        custom_idx = 1
        for f in files:
            if not f.is_file() or f.name.startswith("."):
                continue
            if f.suffix.lower() not in ALLOWED_AUDIO_EXTS:
                continue
            try:
                sz = f.stat().st_size
            except OSError:
                sz = 0
            tracks.append(
                {
                    "id": f"file:{f.name}",
                    "name": f.stem,
                    "label": _ascii_track_label(f.stem, custom_idx),
                    "filename": f.name,
                    "size": sz,
                    "kind": "file",
                }
            )
            custom_idx += 1
        return tracks

    def get_status(self) -> dict:
        with self.lock:
            remaining = 0
            if self.playing and self.stop_at > 0:
                remaining = max(0, int(math.ceil(self.stop_at - time.time())))
            tracks = self.list_tracks()
            track_label = ""
            if self.track_id:
                for t in tracks:
                    if t["id"] == self.track_id:
                        track_label = t.get("label", "")
                        break
            return {
                "ok": True,
                "playing": self.playing,
                "track_id": self.track_id,
                "track_name": self.track_name,
                "track_label": track_label,
                "volume": self.volume,
                "loop": self.loop,
                "timer_min": self.timer_min,
                "remaining_sec": remaining,
                "last_error": self.last_error,
                "tracks": tracks,
            }

    def set_volume(self, vol: int) -> dict:
        v = max(0, min(100, int(vol)))
        with self.lock:
            self.volume = v
            self._write_vol_file(v)
            return {"ok": True, "volume": v}

    def _terminate_procs(self, ff: Optional[subprocess.Popen], tb: Optional[subprocess.Popen]) -> None:
        # Terminate fsc_talkback first so it performs 300ms fade-out + stopTalking cleanly.
        if tb and tb.poll() is None:
            try:
                tb.terminate()
            except OSError:
                pass
            try:
                tb.wait(timeout=1.5)
            except subprocess.TimeoutExpired:
                try:
                    tb.kill()
                    tb.wait(timeout=1.0)
                except Exception:
                    pass
        if ff and ff.poll() is None:
            try:
                ff.terminate()
            except OSError:
                pass
            try:
                ff.wait(timeout=1.0)
            except subprocess.TimeoutExpired:
                try:
                    ff.kill()
                    ff.wait(timeout=1.0)
                except Exception:
                    pass

    def _stop_locked(self) -> Tuple[Optional[subprocess.Popen], Optional[subprocess.Popen]]:
        self.session_gen += 1
        ff, tb = self.ff_proc, self.tb_proc
        self.ff_proc = None
        self.tb_proc = None
        self.playing = False
        self.stop_at = 0.0
        self.timer_min = 0
        return ff, tb

    def stop(self) -> dict:
        with self.lock:
            ff, tb = self._stop_locked()
        self._terminate_procs(ff, tb)
        return self.get_status()

    def _resolve_track(self, track_id: str) -> Tuple[Optional[List[str]], str, str]:
        tid = (track_id or "").strip()
        for p in BUILTIN_AUDIO_PRESETS:
            if p["id"] == tid:
                if "wav" in p:
                    wav_path = self._ensure_lullaby_wav()
                    cmd = [
                        "ffmpeg", "-hide_banner", "-loglevel", "error",
                        "-stream_loop", "-1",
                        "-i", str(wav_path),
                        "-vn",
                        "-af", p["af"],
                        "-f", "s16le", "-ac", "1", "-ar", "8000", "pipe:1",
                    ]
                else:
                    cmd = [
                        "ffmpeg", "-hide_banner", "-loglevel", "error",
                        "-f", "lavfi", "-i", p["filter"],
                        "-af", p["af"],
                        "-f", "s16le", "-ac", "1", "-ar", "8000", "pipe:1",
                    ]
                return cmd, p["name"], ""

        if tid.startswith("file:"):
            fname = tid[5:]
            if not fname or Path(fname).name != fname or "/" in fname or "\\" in fname:
                return None, "", "無效的音檔名稱"
            target = (self.music_dir / fname).resolve()
            music_root = self.music_dir.resolve()
            if target.parent != music_root or not target.is_file():
                return None, "", "找不到指定的音樂檔案"
            if target.suffix.lower() not in ALLOWED_AUDIO_EXTS:
                return None, "", "不支援的音檔格式"
            return None, target.stem, str(target)

        return None, "", "找不到指定的音軌"

    def play(self, track_id: str, volume: int = 35, loop: bool = True, timer_min: int = 0) -> Tuple[bool, dict]:
        if not self.talkback_bin.is_file():
            return False, {"ok": False, "error": "找不到 fsc_talkback 執行檔，請先執行 setup_pi_webrtc.sh"}

        preset_cmd, track_name, file_path = self._resolve_track(track_id)
        if preset_cmd is None and not file_path:
            return False, {"ok": False, "error": track_name or "無效的音軌"}

        vol = max(0, min(100, int(volume)))
        t_min = max(0, min(240, int(timer_min)))
        do_loop = bool(loop)

        if preset_cmd is not None:
            ff_cmd = preset_cmd
            if not do_loop and "-stream_loop" in ff_cmd:
                idx = ff_cmd.index("-stream_loop")
                del ff_cmd[idx:idx + 2]
        else:
            ff_cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error"]
            if do_loop:
                ff_cmd.extend(["-stream_loop", "-1"])
            ff_cmd.extend([
                "-i", file_path,
                "-vn",
                "-af", "highpass=f=100,lowpass=f=3600",
                "-f", "s16le", "-ac", "1", "-ar", "8000", "pipe:1",
            ])

        # Stop any active playback before opening a new talkback session.
        with self.lock:
            old_ff, old_tb = self._stop_locked()
        self._terminate_procs(old_ff, old_tb)

        self._write_vol_file(vol)
        tb_cmd = [
            str(self.talkback_bin),
            "--config", str(self.config_path),
            "--volume", str(vol),
            "--vol-file", str(self.vol_file),
            "--fade-in-ms", "1500",
        ]

        try:
            ff_proc = subprocess.Popen(
                ff_cmd,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
            )
            tb_proc = subprocess.Popen(
                tb_cmd,
                stdin=ff_proc.stdout,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
                bufsize=1,
            )
            if ff_proc.stdout:
                ff_proc.stdout.close()
        except Exception as exc:
            return False, {"ok": False, "error": f"啟動播音失敗: {exc}"}

        ready_evt = threading.Event()
        err_holder = {"msg": ""}

        def read_stderr(proc: subprocess.Popen) -> None:
            assert proc.stderr is not None
            try:
                for raw_line in proc.stderr:
                    line = raw_line.strip()
                    if not line:
                        continue
                    print(f"[talkback] {line}", flush=True)
                    if line.startswith("READY "):
                        ready_evt.set()
                    elif line.startswith("ERROR "):
                        err_holder["msg"] = line[6:].strip()
                        ready_evt.set()
            except Exception:
                pass
            finally:
                ready_evt.set()

        t_err = threading.Thread(target=read_stderr, args=(tb_proc,), daemon=True)
        t_err.start()

        waited_ok = ready_evt.wait(timeout=5.0)
        if not waited_ok or err_holder["msg"] or tb_proc.poll() is not None:
            msg = err_holder["msg"] or ("等待攝影機回應逾時" if not waited_ok else "攝影機播音意外結束")
            self._terminate_procs(ff_proc, tb_proc)
            with self.lock:
                self.last_error = msg
            return False, {"ok": False, "error": msg}

        stop_at = (time.time() + t_min * 60.0) if t_min > 0 else 0.0
        with self.lock:
            self.session_gen += 1
            my_gen = self.session_gen
            self.ff_proc = ff_proc
            self.tb_proc = tb_proc
            self.playing = True
            self.track_id = track_id
            self.track_name = track_name
            self.volume = vol
            self.loop = do_loop
            self.timer_min = t_min
            self.stop_at = stop_at
            self.last_error = ""

        def watchdog() -> None:
            while True:
                time.sleep(0.5)
                with self.lock:
                    if self.session_gen != my_gen or not self.playing:
                        return
                    timed_out = (self.stop_at > 0 and time.time() >= self.stop_at)
                    tb_done = (self.tb_proc is None or self.tb_proc.poll() is not None)
                    if timed_out or tb_done:
                        ff_c, tb_c = self._stop_locked()
                        break
                # loop continues if still active
            self._terminate_procs(ff_c, tb_c)
            if timed_out:
                print(f"[talkback] Sleep timer reached ({t_min}m), stopped cleanly.", flush=True)

        threading.Thread(target=watchdog, daemon=True).start()
        return True, self.get_status()

    def prepare_upload(self, raw_name: str) -> Tuple[Optional[str], Optional[Path], Optional[Path], str]:
        fname = sanitize_audio_filename(raw_name)
        if not fname:
            return None, None, None, "不支援的檔名或格式（支援 MP3 / WAV / M4A / AAC / OGG / FLAC / OPUS）"
        dest = (self.music_dir / fname).resolve()
        if dest.parent != self.music_dir.resolve():
            return None, None, None, "無效的儲存路徑"
        tmp = self.music_dir / f".upload_{secrets.token_hex(8)}.tmp"
        return fname, dest, tmp, ""

    def finalize_upload(self, fname: str, dest: Path, tmp: Path, size_bytes: int) -> Tuple[bool, dict]:
        if size_bytes <= 0:
            try:
                tmp.unlink(missing_ok=True)
            except OSError:
                pass
            return False, {"ok": False, "error": "檔案是空的"}
        os.replace(tmp, dest)
        print(f"[talkback] Uploaded audio track: {fname} ({size_bytes} bytes)", flush=True)
        status = self.get_status()
        status["uploaded_id"] = f"file:{fname}"
        return True, status

    def save_upload(self, raw_name: str, data: bytes) -> Tuple[bool, dict]:
        fname, dest, tmp, err = self.prepare_upload(raw_name)
        if not fname or not dest or not tmp:
            return False, {"ok": False, "error": err}
        if not data:
            return False, {"ok": False, "error": "檔案是空的"}
        if len(data) > MAX_AUDIO_UPLOAD_BYTES:
            return False, {"ok": False, "error": "檔案超過 200 MB 上限"}
        tmp.write_bytes(data)
        return self.finalize_upload(fname, dest, tmp, len(data))

    def delete_file(self, track_id: str) -> Tuple[bool, dict]:
        if not track_id or not track_id.startswith("file:"):
            return False, {"ok": False, "error": "內建音效無法刪除"}
        fname = track_id[5:]
        if not fname or Path(fname).name != fname or "/" in fname or "\\" in fname:
            return False, {"ok": False, "error": "無效的音檔名稱"}
        target = (self.music_dir / fname).resolve()
        if target.parent != self.music_dir.resolve() or not target.is_file():
            return False, {"ok": False, "error": "找不到檔案"}
        with self.lock:
            is_cur = self.playing and self.track_id == track_id
            old_ff, old_tb = self._stop_locked() if is_cur else (None, None)
        if old_ff or old_tb:
            self._terminate_procs(old_ff, old_tb)
        target.unlink()
        print(f"[talkback] Deleted audio track: {fname}", flush=True)
        return True, self.get_status()


# MARK: - Baby Auto-Tracking Manager (OpenCV DNN YuNet + MobileNet-SSD + Motion)

class BabyTrackerManager:
    FRAME_W = 320
    FRAME_H = 180
    FRAME_BYTES = 320 * 180 * 3
    DEADZONE_X = 0.18
    DEADZONE_Y = 0.18
    MOVE_COOLDOWN_SEC = 2.4
    MANUAL_PAUSE_SEC = 8.0
    TARGET_LOST_SEC = 4.0
    SSD_INTERVAL_SEC = 1.8
    CONFIRM_FRAMES = 2
    EMA_ALPHA = 0.55

    def __init__(self, base_dir: Path, rtsp_host: str, ptz: SpotCamCloudPtz, dry_run: bool = False):
        self.base_dir = base_dir
        self.models_dir = base_dir / "models"
        self.rtsp_host = rtsp_host
        self.ptz = ptz
        self.dry_run = bool(dry_run)

        self.lock = threading.Lock()
        self.enabled = False
        self.state = "off"
        self.source = "none"
        self.target: Optional[dict] = None
        self.last_move = ""
        self.last_move_time = 0.0
        self.last_seen_time = 0.0
        self.manual_pause_until = 0.0
        self.moves_count = 0
        self.last_error = ""

        self.ema_x: Optional[float] = None
        self.ema_y: Optional[float] = None
        self.confirm_count = 0
        self._last_ssd_time = 0.0
        self._prev_gray = None
        self._last_motion_pt: Optional[Tuple[float, float]] = None

        self._cv2 = None
        self._np = None
        self._face_det = None
        self._person_net = None
        self._models_loaded = False
        self.models_ready = False

        self._stop_evt = threading.Event()
        self._thread: Optional[threading.Thread] = None
        self._ff_proc: Optional[subprocess.Popen] = None
        self._gen = 0

    def _model_paths(self) -> Tuple[Path, Path, Path]:
        return (
            self.models_dir / "face_detection_yunet_2023mar.onnx",
            self.models_dir / "MobileNetSSD_deploy.prototxt",
            self.models_dir / "MobileNetSSD_deploy.caffemodel",
        )

    def _check_models_available(self) -> bool:
        if self._models_loaded:
            return self.models_ready
        if importlib.util.find_spec("cv2") is None or importlib.util.find_spec("numpy") is None:
            return False
        face_p, proto_p, caffe_p = self._model_paths()
        return face_p.is_file() or (proto_p.is_file() and caffe_p.is_file())

    def _ensure_models(self) -> Tuple[bool, str]:
        if self._models_loaded:
            return True, ""
        try:
            import cv2
            import numpy as np
        except Exception as exc:
            return False, f"未安裝 OpenCV ({exc})"

        try:
            cv2.setNumThreads(2)
        except Exception:
            pass
        self._cv2 = cv2
        self._np = np
        face_p, proto_p, caffe_p = self._model_paths()

        face_det = None
        if face_p.is_file() and hasattr(cv2, "FaceDetectorYN"):
            try:
                face_det = cv2.FaceDetectorYN.create(
                    str(face_p), "", (self.FRAME_W, self.FRAME_H), 0.55, 0.3, 5
                )
            except Exception as exc:
                print(f"[track] YuNet load failed: {exc}", flush=True)

        person_net = None
        if proto_p.is_file() and caffe_p.is_file():
            try:
                person_net = cv2.dnn.readNetFromCaffe(str(proto_p), str(caffe_p))
            except Exception as exc:
                print(f"[track] MobileNet-SSD load failed: {exc}", flush=True)

        self._face_det = face_det
        self._person_net = person_net
        self._models_loaded = True
        self.models_ready = bool(face_det or person_net)
        print(
            f"[track] OpenCV {cv2.__version__} ready (yunet={bool(face_det)}, ssd={bool(person_net)})",
            flush=True,
        )
        return True, ""

    def is_enabled(self) -> bool:
        with self.lock:
            return self.enabled

    def notify_manual_ptz(self) -> None:
        with self.lock:
            self.manual_pause_until = time.time() + self.MANUAL_PAUSE_SEC
            self.confirm_count = 0
            self._prev_gray = None
            self._last_motion_pt = None
            if self.enabled:
                self.state = "paused"

    def get_status(self) -> dict:
        now = time.time()
        models_ok = self._check_models_available()
        with self.lock:
            ago = round(max(0.0, now - self.last_move_time), 1) if self.last_move_time > 0 else None
            return {
                "ok": True,
                "enabled": self.enabled,
                "state": self.state,
                "source": self.source,
                "target": dict(self.target) if self.target else None,
                "last_move": self.last_move,
                "last_move_ago": ago,
                "moves_count": self.moves_count,
                "ptz_enabled": self.ptz.enabled,
                "models_ready": models_ok,
                "dry_run": self.dry_run,
                "error": self.last_error,
            }

    def _terminate_ff(self, proc: Optional[subprocess.Popen]) -> None:
        if not proc or proc.poll() is not None:
            return
        try:
            proc.terminate()
        except OSError:
            pass
        try:
            proc.wait(timeout=1.5)
        except subprocess.TimeoutExpired:
            try:
                proc.kill()
                proc.wait(timeout=1.0)
            except Exception:
                pass

    def _pick_candidate(self, cands: List[Tuple[float, dict]]) -> Optional[dict]:
        if not cands:
            return None
        with self.lock:
            ref_x = self.ema_x
            ref_y = self.ema_y
            recent = (self.last_seen_time > 0 and (time.time() - self.last_seen_time) < self.TARGET_LOST_SEC)
        if recent and ref_x is not None and ref_y is not None and len(cands) > 1:
            cands.sort(key=lambda item: (item[1]["cx"] - ref_x) ** 2 + (item[1]["cy"] - ref_y) ** 2)
            return cands[0][1]
        cands.sort(key=lambda item: item[0], reverse=True)
        return cands[0][1]

    def detect_frame(self, frame_bgr, prev_gray, allow_motion: bool, allow_ssd: bool = True) -> Tuple[Optional[dict], str]:
        if self._cv2 is None or self._np is None:
            ok, _ = self._ensure_models()
            if not ok:
                return None, "none"
        cv2 = self._cv2
        np = self._np
        h, w = frame_bgr.shape[:2]

        # 1. YuNet face detector (fast, handles wrapped/sleeping baby facing camera)
        if self._face_det is not None:
            try:
                self._face_det.setInputSize((w, h))
                _, faces = self._face_det.detect(frame_bgr)
                if faces is not None and len(faces) > 0:
                    cands: List[Tuple[float, dict]] = []
                    for f in faces:
                        fx, fy, fw, fh = float(f[0]), float(f[1]), float(f[2]), float(f[3])
                        score = float(f[14]) if len(f) > 14 else 0.6
                        nx = max(0.0, min(1.0, fx / w))
                        ny = max(0.0, min(1.0, fy / h))
                        nw = max(0.0, min(1.0 - nx, fw / w))
                        nh = max(0.0, min(1.0 - ny, fh / h))
                        if nw * nh >= 0.002:
                            cands.append((score, {
                                "x": nx, "y": ny, "w": nw, "h": nh,
                                "cx": nx + 0.5 * nw, "cy": ny + 0.5 * nh,
                            }))
                    best = self._pick_candidate(cands)
                    if best:
                        self._last_motion_pt = None
                        return best, "face"
            except Exception as exc:
                print(f"[track] YuNet infer error: {exc}", flush=True)

        # 2. MobileNet-SSD person detector (class 15, works when facing away/crawling)
        if allow_ssd and self._person_net is not None:
            self._last_ssd_time = time.time()
            try:
                blob = cv2.dnn.blobFromImage(frame_bgr, 0.007843, (300, 300), 127.5)
                self._person_net.setInput(blob)
                dets = self._person_net.forward()
                cands = []
                for i in range(dets.shape[2]):
                    cls_id = int(dets[0, 0, i, 1])
                    conf = float(dets[0, 0, i, 2])
                    if cls_id != 15 or conf < 0.42:
                        continue
                    x1 = max(0.0, min(1.0, float(dets[0, 0, i, 3])))
                    y1 = max(0.0, min(1.0, float(dets[0, 0, i, 4])))
                    x2 = max(0.0, min(1.0, float(dets[0, 0, i, 5])))
                    y2 = max(0.0, min(1.0, float(dets[0, 0, i, 6])))
                    nw = x2 - x1
                    nh = y2 - y1
                    area = nw * nh
                    if area < 0.008 or area > 0.85:
                        continue
                    cands.append((conf, {
                        "x": x1, "y": y1, "w": nw, "h": nh,
                        "cx": x1 + 0.5 * nw, "cy": y1 + 0.42 * nh,
                    }))
                best = self._pick_candidate(cands)
                if best:
                    self._last_motion_pt = None
                    return best, "person"
            except Exception as exc:
                print(f"[track] SSD infer error: {exc}", flush=True)

        # 3. Stationary motion centroid fallback (useful for IR night vision)
        if allow_motion and prev_gray is not None:
            try:
                gray = cv2.cvtColor(frame_bgr, cv2.COLOR_BGR2GRAY)
                gray = cv2.GaussianBlur(gray, (5, 5), 0)
                diff = cv2.absdiff(prev_gray, gray)
                _, thresh = cv2.threshold(diff, 24, 255, cv2.THRESH_BINARY)
                kernel = np.ones((7, 7), np.uint8)
                thresh = cv2.dilate(thresh, kernel, iterations=2)
                contours, _ = cv2.findContours(thresh, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
                frame_area = float(w * h)
                best_cnt = None
                best_area = 0.0
                for cnt in contours:
                    area = cv2.contourArea(cnt)
                    frac = area / frame_area
                    if 0.012 <= frac <= 0.45 and area > best_area:
                        best_area = area
                        best_cnt = cnt
                if best_cnt is not None:
                    rx, ry, rw, rh = cv2.boundingRect(best_cnt)
                    nx, ny, nw, nh = rx / w, ry / h, rw / w, rh / h
                    cx, cy = nx + 0.5 * nw, ny + 0.5 * nh
                    prev_pt = self._last_motion_pt
                    self._last_motion_pt = (cx, cy)
                    if prev_pt is not None:
                        dist = math.hypot(cx - prev_pt[0], cy - prev_pt[1])
                        if dist <= 0.15:
                            return {
                                "x": nx, "y": ny, "w": nw, "h": nh,
                                "cx": cx, "cy": cy,
                            }, "motion"
                else:
                    self._last_motion_pt = None
            except Exception as exc:
                print(f"[track] Motion fallback error: {exc}", flush=True)
        else:
            self._last_motion_pt = None

        return None, "none"

    def process_detection(self, det: Optional[dict], source: str, now: float) -> Optional[Tuple[str, int]]:
        with self.lock:
            if det is None:
                if self.last_seen_time > 0 and (now - self.last_seen_time) > self.TARGET_LOST_SEC:
                    self.target = None
                    self.source = "none"
                    self.ema_x = None
                    self.ema_y = None
                    self.confirm_count = 0
                if now < self.manual_pause_until:
                    self.state = "paused"
                elif self.last_move_time > 0 and (now - self.last_move_time) < self.MOVE_COOLDOWN_SEC:
                    self.state = "cooldown"
                else:
                    self.state = "searching"
                return None

            self.last_seen_time = now
            self.target = {k: round(float(det[k]), 4) for k in ("x", "y", "w", "h", "cx", "cy")}
            self.source = source
            cx = float(det["cx"])
            cy = float(det["cy"])
            if self.ema_x is None or self.ema_y is None:
                self.ema_x = cx
                self.ema_y = cy
            else:
                self.ema_x = self.EMA_ALPHA * cx + (1.0 - self.EMA_ALPHA) * self.ema_x
                self.ema_y = self.EMA_ALPHA * cy + (1.0 - self.EMA_ALPHA) * self.ema_y

            if now < self.manual_pause_until:
                self.state = "paused"
                self.confirm_count = 0
                return None
            if self.last_move_time > 0 and (now - self.last_move_time) < self.MOVE_COOLDOWN_SEC:
                self.state = "cooldown"
                self.confirm_count = 0
                return None

            dx = self.ema_x - 0.5
            dy = self.ema_y - 0.5
            if abs(dx) <= self.DEADZONE_X and abs(dy) <= self.DEADZONE_Y:
                self.state = "locked"
                self.confirm_count = 0
                return None

            self.confirm_count += 1
            if self.confirm_count < self.CONFIRM_FRAMES:
                self.state = "tracking"
                return None

            if abs(dx) >= abs(dy):
                cmd = "right" if dx > 0 else "left"
                angle = max(2, min(12, int(round(abs(dx) * 26))))
            else:
                cmd = "down" if dy > 0 else "up"
                angle = max(2, min(8, int(round(abs(dy) * 20))))

            self.confirm_count = 0
            self.state = "moving"
            self.last_move_time = now
            self.last_move = f"{cmd} {angle}"
            self.moves_count += 1
            self._prev_gray = None
            self._last_motion_pt = None
            return cmd, angle

    @staticmethod
    def _read_exact(stream, nbytes: int, stop_evt: threading.Event) -> Optional[bytes]:
        buf = bytearray()
        while len(buf) < nbytes and not stop_evt.is_set():
            chunk = stream.read(nbytes - len(buf))
            if not chunk:
                return None
            buf.extend(chunk)
        if len(buf) < nbytes:
            return None
        return bytes(buf)

    def _run_loop(self, my_gen: int, stop_evt: threading.Event) -> None:
        cv2 = self._cv2
        np = self._np
        rtsp_url = f"rtsp://{self.rtsp_host}:8554/spotcam_sd"
        ff_cmd = [
            "ffmpeg", "-hide_banner", "-loglevel", "error",
            "-rtsp_transport", "tcp",
            "-fflags", "nobuffer", "-flags", "low_delay",
            "-i", rtsp_url,
            "-an",
            "-vf", f"fps=2,scale={self.FRAME_W}:{self.FRAME_H}",
            "-f", "rawvideo", "-pix_fmt", "bgr24", "pipe:1",
        ]
        while not stop_evt.is_set():
            with self.lock:
                if self._gen != my_gen or not self.enabled:
                    return
                self.state = "searching"
                self.last_error = ""

            proc: Optional[subprocess.Popen] = None
            try:
                proc = subprocess.Popen(
                    ff_cmd,
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.DEVNULL,
                    bufsize=self.FRAME_BYTES * 2,
                )
            except Exception as exc:
                with self.lock:
                    self.last_error = f"啟動影像擷取失敗: {exc}"
                    self.state = "error"
                stop_evt.wait(2.0)
                continue

            with self.lock:
                if self._gen != my_gen or not self.enabled:
                    self._terminate_ff(proc)
                    return
                self._ff_proc = proc

            frame_cond = threading.Condition()
            frame_slot = {"raw": None, "eof": False}

            def _reader_thread() -> None:
                assert proc.stdout is not None
                try:
                    while not stop_evt.is_set():
                        raw = self._read_exact(proc.stdout, self.FRAME_BYTES, stop_evt)
                        if raw is None or stop_evt.is_set():
                            break
                        with frame_cond:
                            frame_slot["raw"] = raw
                            frame_cond.notify()
                finally:
                    with frame_cond:
                        frame_slot["eof"] = True
                        frame_cond.notify()

            rt = threading.Thread(target=_reader_thread, daemon=True)
            rt.start()

            try:
                while not stop_evt.is_set():
                    with frame_cond:
                        if frame_slot["raw"] is None and not frame_slot["eof"]:
                            frame_cond.wait(timeout=1.0)
                        raw = frame_slot["raw"]
                        frame_slot["raw"] = None
                        eof = frame_slot["eof"]
                    if stop_evt.is_set():
                        break
                    if raw is None:
                        if eof:
                            break
                        continue
                    frame = np.frombuffer(raw, dtype=np.uint8).reshape((self.FRAME_H, self.FRAME_W, 3))
                    now = time.time()
                    with self.lock:
                        prev_gray = self._prev_gray
                        allow_motion = (
                            (now - self.last_move_time) >= 2.8
                            and now >= self.manual_pause_until
                            and prev_gray is not None
                        )
                    allow_ssd = (now - self._last_ssd_time) >= self.SSD_INTERVAL_SEC
                    det, src = self.detect_frame(frame, prev_gray, allow_motion, allow_ssd=allow_ssd)
                    move = self.process_detection(det, src, now)
                    if move is None:
                        try:
                            g = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
                            g = cv2.GaussianBlur(g, (5, 5), 0)
                            with self.lock:
                                self._prev_gray = g
                        except Exception:
                            pass
                    else:
                        cmd, angle = move
                        if self.dry_run:
                            print(f"[track] dry-run move {cmd} {angle}deg via {src}", flush=True)
                        else:
                            print(f"[track] move {cmd} {angle}deg via {src}", flush=True)
                            ok, msg = self.ptz.move(cmd, angle)
                            if not ok:
                                print(f"[track] PTZ move failed: {msg}", flush=True)
                                with self.lock:
                                    self.last_error = f"雲台轉動失敗: {msg}"
            finally:
                with self.lock:
                    if self._ff_proc is proc:
                        self._ff_proc = None
                self._terminate_ff(proc)
                rt.join(timeout=1.0)

            if not stop_evt.is_set():
                stop_evt.wait(2.0)

    def set_enabled(self, enabled: bool) -> Tuple[bool, dict]:
        want = bool(enabled)
        if not want:
            self.stop()
            return True, self.get_status()

        if not self.ptz.enabled:
            with self.lock:
                self.last_error = "尚未設定雲台帳號，無法啟用自動追蹤"
            return False, {**self.get_status(), "ok": False, "error": self.last_error}

        ok, err = self._ensure_models()
        if not ok:
            with self.lock:
                self.last_error = err
            return False, {**self.get_status(), "ok": False, "error": err}

        with self.lock:
            if self.enabled and self._thread and self._thread.is_alive():
                return True, self.get_status()
            self._gen += 1
            my_gen = self._gen
            self._stop_evt = threading.Event()
            stop_evt = self._stop_evt
            self.enabled = True
            self.state = "searching"
            self.source = "none"
            self.target = None
            self.ema_x = None
            self.ema_y = None
            self.confirm_count = 0
            self._prev_gray = None
            self._last_motion_pt = None
            self.last_error = ""
            t = threading.Thread(target=self._run_loop, args=(my_gen, stop_evt), daemon=True)
            self._thread = t
            t.start()
        print(f"[track] Auto-tracking enabled (dry_run={self.dry_run})", flush=True)
        return True, self.get_status()

    def toggle(self, enabled: Optional[bool] = None) -> Tuple[bool, dict]:
        if enabled is None:
            return self.set_enabled(not self.is_enabled())
        return self.set_enabled(bool(enabled))

    def stop(self) -> None:
        with self.lock:
            was_enabled = self.enabled
            self._gen += 1
            self.enabled = False
            self.state = "off"
            self.source = "none"
            self.target = None
            self.ema_x = None
            self.ema_y = None
            self.confirm_count = 0
            self._prev_gray = None
            self._last_motion_pt = None
            stop_evt = self._stop_evt
            proc = self._ff_proc
            self._ff_proc = None
            t = self._thread
            self._thread = None
        stop_evt.set()
        self._terminate_ff(proc)
        if t and t.is_alive() and threading.current_thread() is not t:
            t.join(timeout=2.5)
        if was_enabled:
            print("[track] Auto-tracking stopped", flush=True)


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


def get_cookie_value(headers: Dict[str, str], name: str) -> str:
    cookie_hdr = headers.get("cookie", "")
    if not cookie_hdr:
        return ""
    c = http.cookies.SimpleCookie()
    try:
        c.load(cookie_hdr)
    except Exception:
        return ""
    m = c.get(name)
    return m.value if m else ""


def is_direct_localhost(headers: Dict[str, str], peername) -> bool:
    ip = peername[0] if (isinstance(peername, tuple) and peername) else ""
    if ip not in ("127.0.0.1", "::1"):
        return False
    for proxy_hdr in ("x-forwarded-for", "cf-connecting-ip", "tailscale-funnel-request", "forwarded", "x-real-ip"):
        if headers.get(proxy_hdr):
            return False
    return True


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


class PayloadTooLargeError(Exception):
    pass


async def read_http_body(
    reader: asyncio.StreamReader,
    writer: asyncio.StreamWriter,
    headers: Dict[str, str],
    max_bytes: int,
    chunk_timeout: float,
) -> bytes:
    if headers.get("expect", "").lower() == "100-continue":
        writer.write(b"HTTP/1.1 100 Continue\r\n\r\n")
        await writer.drain()

    te = headers.get("transfer-encoding", "").lower()
    if "chunked" in te:
        buf = bytearray()
        while True:
            line = await asyncio.wait_for(reader.readline(), timeout=chunk_timeout)
            if not line:
                break
            size_tok = line.split(b";", 1)[0].strip()
            if not size_tok:
                continue
            chunk_size = int(size_tok, 16)
            if chunk_size == 0:
                while True:
                    trl = await asyncio.wait_for(reader.readline(), timeout=chunk_timeout)
                    if not trl or trl in (b"\r\n", b"\n"):
                        break
                break
            if len(buf) + chunk_size > max_bytes:
                raise PayloadTooLargeError()
            chunk = await asyncio.wait_for(reader.readexactly(chunk_size), timeout=chunk_timeout)
            buf.extend(chunk)
            await asyncio.wait_for(reader.readexactly(2), timeout=chunk_timeout)
        return bytes(buf)

    cl_str = headers.get("content-length", "0")
    try:
        content_len = max(0, int(cl_str))
    except ValueError:
        content_len = 0
    if content_len == 0:
        return b""
    if content_len > max_bytes:
        raise PayloadTooLargeError()
    buf = bytearray()
    remaining = content_len
    while remaining > 0:
        chunk = await asyncio.wait_for(reader.read(min(65536, remaining)), timeout=chunk_timeout)
        if not chunk:
            raise EOFError(f"Incomplete body: got {len(buf)}/{content_len}")
        buf.extend(chunk)
        remaining -= len(chunk)
    return bytes(buf)


async def stream_http_body_to_file(
    reader: asyncio.StreamReader,
    writer: asyncio.StreamWriter,
    headers: Dict[str, str],
    dest_tmp: Path,
    max_bytes: int,
    chunk_timeout: float,
) -> int:
    if headers.get("expect", "").lower() == "100-continue":
        writer.write(b"HTTP/1.1 100 Continue\r\n\r\n")
        await writer.drain()

    te = headers.get("transfer-encoding", "").lower()
    written = 0
    if "chunked" in te:
        with open(dest_tmp, "wb") as fh:
            while True:
                line = await asyncio.wait_for(reader.readline(), timeout=chunk_timeout)
                if not line:
                    break
                size_tok = line.split(b";", 1)[0].strip()
                if not size_tok:
                    continue
                chunk_size = int(size_tok, 16)
                if chunk_size == 0:
                    while True:
                        trl = await asyncio.wait_for(reader.readline(), timeout=chunk_timeout)
                        if not trl or trl in (b"\r\n", b"\n"):
                            break
                    break
                if written + chunk_size > max_bytes:
                    raise PayloadTooLargeError()
                rem = chunk_size
                while rem > 0:
                    data = await asyncio.wait_for(reader.read(min(65536, rem)), timeout=chunk_timeout)
                    if not data:
                        raise EOFError(f"Incomplete chunk: got {chunk_size - rem}/{chunk_size}")
                    fh.write(data)
                    rem -= len(data)
                    written += len(data)
                await asyncio.wait_for(reader.readexactly(2), timeout=chunk_timeout)
        return written

    cl_str = headers.get("content-length", "0")
    try:
        content_len = max(0, int(cl_str))
    except ValueError:
        content_len = 0
    if content_len == 0:
        dest_tmp.write_bytes(b"")
        return 0
    if content_len > max_bytes:
        raise PayloadTooLargeError()
    rem = content_len
    with open(dest_tmp, "wb") as fh:
        while rem > 0:
            data = await asyncio.wait_for(reader.read(min(65536, rem)), timeout=chunk_timeout)
            if not data:
                raise EOFError(f"Incomplete body: got {written}/{content_len}")
            fh.write(data)
            rem -= len(data)
            written += len(data)
    return written


class WebGateway:
    def __init__(
        self,
        go2rtc_host: str,
        go2rtc_port: int,
        web_dir: Path,
        devices: DeviceWhitelistStore,
        pairing: PairingManager,
        geo: GeoIpResolver,
        ptz: SpotCamCloudPtz,
        audio: SpeakerAudioManager,
        tracker: BabyTrackerManager,
    ):
        self.go2rtc_host = go2rtc_host
        self.go2rtc_port = go2rtc_port
        self.web_dir = web_dir
        self.devices = devices
        self.pairing = pairing
        self.geo = geo
        self.ptz = ptz
        self.audio = audio
        self.tracker = tracker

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

        is_https = (
            headers.get("x-forwarded-proto", "").lower() == "https"
            or bool(headers.get("tailscale-funnel-request"))
        )
        client_ip = get_client_ip(headers, peer)
        device_cookie = get_cookie_value(headers, DEVICE_COOKIE_NAME)
        authed_device_id = self.devices.verify_cookie(device_cookie, client_ip)
        authed = bool(authed_device_id)

        is_audio_upload = (method == "POST" and path == "/api/audio/upload")
        if is_audio_upload:
            if not authed:
                await send_json(writer, {"ok": False, "error": "Unauthorized"}, 401, "Unauthorized")
                writer.close()
                return
            qs = urllib.parse.parse_qs(parsed.query)
            raw_name = (qs.get("name") or [""])[0]
            fname, dest_path, tmp_path, prep_err = self.audio.prepare_upload(raw_name)
            if not fname or not dest_path or not tmp_path:
                await send_json(writer, {"ok": False, "error": prep_err}, 400, "Bad Request")
                writer.close()
                return
            try:
                written = await stream_http_body_to_file(
                    reader, writer, headers, tmp_path, MAX_AUDIO_UPLOAD_BYTES, 30.0
                )
            except PayloadTooLargeError:
                try:
                    tmp_path.unlink(missing_ok=True)
                except OSError:
                    pass
                print(
                    f"[talkback] Upload rejected (too large): name={raw_name!r} "
                    f"cl={headers.get('content-length', '')} te={headers.get('transfer-encoding', '')}",
                    flush=True,
                )
                await send_json(writer, {"ok": False, "error": "檔案超過 200 MB 上限"}, 413, "Payload Too Large")
                writer.close()
                return
            except Exception as exc:
                try:
                    tmp_path.unlink(missing_ok=True)
                except OSError:
                    pass
                print(
                    f"[talkback] Upload stream failed: name={raw_name!r} err={exc} "
                    f"cl={headers.get('content-length', '')} te={headers.get('transfer-encoding', '')}",
                    flush=True,
                )
                writer.close()
                return

            try:
                ok, res = await asyncio.to_thread(self.audio.finalize_upload, fname, dest_path, tmp_path, written)
                if not ok:
                    print(
                        f"[talkback] Upload finalize failed name={raw_name!r} bytes={written} "
                        f"te={headers.get('transfer-encoding', '')!r} cl={headers.get('content-length', '')!r} "
                        f"err={res.get('error', '')}",
                        flush=True,
                    )
                await send_json(writer, res, 200 if ok else 400, "OK" if ok else "Bad Request")
            except Exception as exc:
                try:
                    tmp_path.unlink(missing_ok=True)
                except OSError:
                    pass
                await send_json(writer, {"ok": False, "error": f"儲存失敗: {exc}"}, 500, "Internal Server Error")
            finally:
                try:
                    writer.close()
                    await writer.wait_closed()
                except Exception:
                    pass
            return

        try:
            body = await read_http_body(reader, writer, headers, 1_048_576, 15.0)
        except PayloadTooLargeError:
            await send_json(writer, {"ok": False, "error": "Payload too large"}, 413, "Payload Too Large")
            writer.close()
            return
        except Exception:
            writer.close()
            return

        try:
            # --- Localhost-only internal routes for Pi touchscreen approval dialog ---
            if path.startswith("/internal/"):
                if not is_direct_localhost(headers, peer):
                    await send_json(writer, {"ok": False, "error": "Forbidden"}, 403, "Forbidden")
                    return
                if method == "GET" and path == "/internal/pending":
                    await send_json(writer, self.pairing.get_oldest_pending())
                    return
                if method == "POST" and path == "/internal/decide":
                    try:
                        d = json.loads(body.decode("utf-8") or "{}")
                    except Exception:
                        await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                        return
                    req_id = str(d.get("req_id", ""))
                    allow = bool(d.get("allow", False))
                    ok, st = self.pairing.decide(req_id, allow)
                    await send_json(writer, {"ok": ok, "status": st}, 200 if ok else 404, "OK" if ok else "Not Found")
                    return
                if method == "GET" and path == "/internal/devices":
                    devs = self.devices.list_devices()
                    for item in devs:
                        if (not item.get("geo") or not item.get("location")) and item.get("last_ip"):
                            disp_loc, pi_geo = await asyncio.to_thread(self.geo.lookup, item["last_ip"])
                            item["location"] = disp_loc
                            item["geo"] = pi_geo
                            self.devices.set_location(item["device_id"], item["last_ip"], disp_loc, pi_geo)
                        item["label"] = sanitize_ascii_label(item.get("name", ""), item.get("ua_summary", ""))
                        item["ua"] = item.get("ua_summary", "")
                        if not item.get("geo"):
                            item["geo"] = "UNKNOWN"
                    await send_json(writer, {"ok": True, "devices": devs})
                    return
                if method == "POST" and path == "/internal/devices/revoke":
                    try:
                        d = json.loads(body.decode("utf-8") or "{}")
                    except Exception:
                        await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                        return
                    dev_id = str(d.get("device_id", ""))
                    ok = self.devices.revoke(dev_id)
                    if ok:
                        print(f"[devices] Revoked device {dev_id} from Pi touchscreen", flush=True)
                    await send_json(writer, {"ok": ok}, 200 if ok else 404, "OK" if ok else "Not Found")
                    return
                if method == "GET" and path == "/internal/audio/status":
                    st = await asyncio.to_thread(self.audio.get_status)
                    await send_json(writer, st)
                    return
                if method == "POST" and path == "/internal/audio/play":
                    try:
                        d = json.loads(body.decode("utf-8") or "{}")
                    except Exception:
                        await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                        return
                    track = str(d.get("track", ""))
                    volume = int(d.get("volume", 35))
                    loop = bool(d.get("loop", True))
                    timer_min = int(d.get("timer_min", 0))
                    ok, res = await asyncio.to_thread(self.audio.play, track, volume, loop, timer_min)
                    await send_json(writer, res, 200 if ok else 502, "OK" if ok else "Bad Gateway")
                    return
                if method == "POST" and path == "/internal/audio/stop":
                    st = await asyncio.to_thread(self.audio.stop)
                    await send_json(writer, st)
                    return
                if method == "POST" and path == "/internal/audio/volume":
                    try:
                        d = json.loads(body.decode("utf-8") or "{}")
                    except Exception:
                        await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                        return
                    res = await asyncio.to_thread(self.audio.set_volume, int(d.get("volume", 35)))
                    await send_json(writer, res)
                    return
                if method == "GET" and path == "/internal/track/status":
                    await send_json(writer, self.tracker.get_status())
                    return
                if method == "POST" and path == "/internal/track/toggle":
                    try:
                        d = json.loads(body.decode("utf-8") or "{}")
                    except Exception:
                        await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                        return
                    en = d["enabled"] if isinstance(d, dict) and "enabled" in d else None
                    ok, res = await asyncio.to_thread(self.tracker.toggle, en)
                    await send_json(writer, res, 200 if ok else 400, "OK" if ok else "Bad Request")
                    return
                if method == "POST" and path == "/internal/track/pause":
                    self.tracker.notify_manual_ptz()
                    await send_json(writer, {"ok": True})
                    return
                await send_json(writer, {"ok": False, "error": "Not found"}, 404, "Not Found")
                return

            # --- Public pairing routes ---
            if method == "POST" and path == "/api/pair/request":
                try:
                    d = json.loads(body.decode("utf-8") or "{}")
                except Exception:
                    d = {}
                name = str(d.get("name", ""))
                disp_loc, pi_geo = await asyncio.to_thread(self.geo.lookup, client_ip)
                ok, res = self.pairing.create_request(name, headers.get("user-agent", ""), client_ip, disp_loc, pi_geo)
                if not ok:
                    code = int(res.pop("status_code", 429))
                    await send_json(writer, {"ok": False, **res}, code, "Too Many Requests")
                    return
                await send_json(writer, res)
                return

            if method == "POST" and path == "/api/pair/verify":
                try:
                    d = json.loads(body.decode("utf-8") or "{}")
                except Exception:
                    await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                    return
                http_st, res, issued_cookie = self.pairing.verify_code(
                    str(d.get("req_id", "")),
                    str(d.get("claim_secret", "")),
                    str(d.get("code", "")),
                )
                extra = []
                if issued_cookie:
                    extra.append(("Set-Cookie", make_cookie(DEVICE_COOKIE_NAME, issued_cookie, is_https, DEVICE_TTL_SEC)))
                reason = "OK" if http_st == 200 else ("Forbidden" if http_st == 403 else "Unauthorized")
                await send_json(writer, res, http_st, reason, extra)
                return

            if method == "POST" and path == "/api/pair/poll":
                try:
                    d = json.loads(body.decode("utf-8") or "{}")
                except Exception:
                    await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                    return
                res, issued_cookie = self.pairing.poll(str(d.get("req_id", "")), str(d.get("claim_secret", "")))
                extra = []
                if issued_cookie:
                    extra.append(("Set-Cookie", make_cookie(DEVICE_COOKIE_NAME, issued_cookie, is_https, DEVICE_TTL_SEC)))
                await send_json(writer, res, 200, "OK", extra)
                return

            # --- Public routes ---
            if method == "GET" and path == "/login":
                if authed:
                    await send_redirect(writer, "/")
                else:
                    html = (self.web_dir / "login.html").read_bytes()
                    await send_response(writer, 200, "OK", "text/html; charset=utf-8", html)
                return

            if method == "POST" and path == "/logout":
                if authed_device_id:
                    self.devices.revoke(authed_device_id)
                hdrs = [("Set-Cookie", make_cookie(DEVICE_COOKIE_NAME, "", is_https, 0))]
                await send_json(writer, {"ok": True}, 200, "OK", hdrs)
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
                extra = [("Set-Cookie", make_cookie(DEVICE_COOKIE_NAME, device_cookie, is_https, DEVICE_TTL_SEC))]
                await send_response(writer, 200, "OK", "text/html; charset=utf-8", html, extra)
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
                        "track_enabled": self.tracker.is_enabled(),
                    },
                )
                return

            if method == "POST" and path == "/api/ptz/move":
                try:
                    d = json.loads(body.decode("utf-8") or "{}")
                except Exception:
                    await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                    return
                self.tracker.notify_manual_ptz()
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
                self.tracker.notify_manual_ptz()
                idx = int(d.get("index", 1))
                ok, msg = await asyncio.to_thread(self.ptz.preset, idx)
                await send_json(writer, {"ok": ok, "message": msg}, 200 if ok else 502, "OK" if ok else "Bad Gateway")
                return

            # --- Baby Auto-Track APIs ---
            if method == "GET" and path == "/api/track/status":
                await send_json(writer, self.tracker.get_status())
                return

            if method == "POST" and path == "/api/track/toggle":
                try:
                    d = json.loads(body.decode("utf-8") or "{}")
                except Exception:
                    await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                    return
                en = d["enabled"] if isinstance(d, dict) and "enabled" in d else None
                ok, res = await asyncio.to_thread(self.tracker.toggle, en)
                await send_json(writer, res, 200 if ok else 400, "OK" if ok else "Bad Request")
                return

            # --- Camera Speaker / Music / Lullaby APIs (LAN OWSP Talkback) ---
            if method == "GET" and path == "/api/audio/status":
                st = await asyncio.to_thread(self.audio.get_status)
                await send_json(writer, st)
                return

            if method == "POST" and path == "/api/audio/play":
                try:
                    d = json.loads(body.decode("utf-8") or "{}")
                except Exception:
                    await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                    return
                track = str(d.get("track", ""))
                volume = int(d.get("volume", 35))
                loop = bool(d.get("loop", True))
                timer_min = int(d.get("timer_min", 0))
                ok, res = await asyncio.to_thread(self.audio.play, track, volume, loop, timer_min)
                await send_json(writer, res, 200 if ok else 502, "OK" if ok else "Bad Gateway")
                return

            if method == "POST" and path == "/api/audio/stop":
                st = await asyncio.to_thread(self.audio.stop)
                await send_json(writer, st)
                return

            if method == "POST" and path == "/api/audio/volume":
                try:
                    d = json.loads(body.decode("utf-8") or "{}")
                except Exception:
                    await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                    return
                res = await asyncio.to_thread(self.audio.set_volume, int(d.get("volume", 35)))
                await send_json(writer, res)
                return

            if method == "POST" and path == "/api/audio/delete":
                try:
                    d = json.loads(body.decode("utf-8") or "{}")
                except Exception:
                    await send_json(writer, {"ok": False, "error": "Invalid JSON"}, 400, "Bad Request")
                    return
                ok, res = await asyncio.to_thread(self.audio.delete_file, str(d.get("track", "")))
                await send_json(writer, res, 200 if ok else 400, "OK" if ok else "Bad Request")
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
    g_host, g_port_s = args.go2rtc.rsplit(":", 1)
    devices = DeviceWhitelistStore(Path(args.devices_file))
    pairing = PairingManager(devices)
    geo = GeoIpResolver()
    ptz = SpotCamCloudPtz(Path(args.config), Path(args.cloud_auth))
    audio = SpeakerAudioManager(Path(__file__).resolve().parent, Path(args.config))
    tracker = BabyTrackerManager(Path(__file__).resolve().parent, g_host, ptz, dry_run=args.track_dry_run)
    atexit.register(audio.stop)
    atexit.register(tracker.stop)

    def _on_term(signum, _frame):
        tracker.stop()
        audio.stop()
        sys.exit(0)

    signal.signal(signal.SIGTERM, _on_term)

    web_dir = Path(__file__).resolve().parent / "web"
    gw = WebGateway(g_host, int(g_port_s), web_dir, devices, pairing, geo, ptz, audio, tracker)

    server = await asyncio.start_server(gw.handle_client, args.host, args.port, limit=131072)
    addrs = ", ".join(str(s.getsockname()) for s in server.sockets)
    print(f"[gateway] Listening on {addrs} -> go2rtc {args.go2rtc}", flush=True)
    try:
        async with server:
            await server.serve_forever()
    finally:
        tracker.stop()
        audio.stop()


def main() -> None:
    base_dir = Path(__file__).resolve().parent
    root_dir = base_dir.parent
    parser = argparse.ArgumentParser(description="FreeSpotCam Authenticated WebRTC Gateway")
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8088)
    parser.add_argument("--go2rtc", default="127.0.0.1:1984")
    parser.add_argument("--config", default=str(root_dir / "config.json"))
    parser.add_argument("--cloud-auth", default=str(root_dir / "cloud_auth.json"))
    parser.add_argument("--devices-file", default=str(base_dir / "approved_devices.json"))
    parser.add_argument("--track-dry-run", action="store_true", help="Log auto-track PTZ commands without moving camera")
    args = parser.parse_args()
    try:
        asyncio.run(run_server(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
