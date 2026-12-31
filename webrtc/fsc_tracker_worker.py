#!/usr/bin/env python3
"""
Standalone OpenCV baby auto-tracking worker subprocess for FreeSpotCam.
Runs in its own interpreter so importing cv2 / loading DNN models never stalls
the asyncio WebRTC gateway event loop, and all OpenCV memory is reclaimed when
auto-tracking is disabled.
"""

import argparse
import json
import math
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import List, Optional, Tuple


FRAME_W = 320
FRAME_H = 180
FRAME_BYTES = FRAME_W * FRAME_H * 3
ADULT_ZONE_TTL_SEC = 3.0
AI_MOTION_CONTEXT_SEC = 8.0
AI_HIJACK_MAX_DIST = 0.30


def emit(obj: dict) -> None:
    try:
        sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
        sys.stdout.flush()
    except BrokenPipeError:
        sys.exit(0)
    except Exception:
        pass


def prune_zones(zones: List[Tuple[float, float, float, float, float]], now: float) -> List[Tuple[float, float, float, float, float]]:
    return [z for z in zones if z[4] > now]


def add_zone(zones: List[Tuple[float, float, float, float, float]],
             x1: float, y1: float, x2: float, y2: float, expires_at: float) -> None:
    cx1 = max(0.0, min(1.0, x1))
    cy1 = max(0.0, min(1.0, y1))
    cx2 = max(0.0, min(1.0, x2))
    cy2 = max(0.0, min(1.0, y2))
    if cx2 > cx1 and cy2 > cy1:
        zones.append((cx1, cy1, cx2, cy2, expires_at))
        if len(zones) > 16:
            del zones[:-16]


def point_in_zones(cx: float, cy: float, zones: List[Tuple[float, float, float, float, float]],
                   upper_frac: Optional[float] = None) -> bool:
    for x1, y1, x2, y2, _ in zones:
        y_end = y2 if upper_frac is None else (y1 + (y2 - y1) * upper_frac)
        if x1 <= cx <= x2 and y1 <= cy <= y_end:
            return True
    return False


def is_adult_face(nx: float, ny: float, nw: float, nh: float,
                  adult_person_zones: List[Tuple[float, float, float, float, float]]) -> bool:
    cx = nx + 0.5 * nw
    cy = ny + 0.5 * nh
    # Reject faces sitting inside the upper 42% of an active standing/tall adult person box.
    if point_in_zones(cx, cy, adult_person_zones, upper_frac=0.42):
        return True
    # Reject giant close-up faces or high-ceiling standing adult faces.
    if nh > 0.28 or (nw * nh) > 0.055:
        return True
    if cy < 0.20 and nh > 0.14:
        return True
    return False


def is_adult_person(x1: float, y1: float, x2: float, y2: float,
                    adult_face_zones: List[Tuple[float, float, float, float, float]]) -> bool:
    nw = max(0.0, x2 - x1)
    nh = max(0.0, y2 - y1)
    area = nw * nh
    aspect = nh / max(nw, 1e-3)
    if nh > 0.48 or area > 0.25:
        return True
    if aspect > 1.80 and nh > 0.34:
        return True
    if y1 < 0.08 and nh > 0.38:
        return True
    upper_y2 = y1 + nh * 0.45
    for fx1, fy1, fx2, fy2, _ in adult_face_zones:
        fcx = 0.5 * (fx1 + fx2)
        fcy = 0.5 * (fy1 + fy2)
        if x1 <= fcx <= x2 and y1 <= fcy <= upper_y2:
            return True
    return False


def baby_face_rank(cand: dict, ref_x: Optional[float], ref_y: Optional[float], recent: bool) -> float:
    # Lower is better: prefer smaller face area, lower vertical position, and proximity to baby lock.
    score = min(1.0, (cand["w"] * cand["h"]) / 0.06) * 0.85
    score += (1.0 - cand["cy"]) * 0.70
    if recent and ref_x is not None and ref_y is not None:
        score += math.hypot(cand["cx"] - ref_x, cand["cy"] - ref_y) * 1.15
    return score


def baby_person_rank(cand: dict, ref_x: Optional[float], ref_y: Optional[float], recent: bool) -> float:
    # Lower is better: prefer proximity to recent baby lock, else smaller/lower/compact silhouettes.
    aspect = cand["h"] / max(cand["w"], 1e-3)
    aspect_pen = abs(aspect - 1.15) * 0.25
    score = (1.0 - cand["cy"]) * 0.70 + cand["h"] * 0.85 + aspect_pen
    if recent and ref_x is not None and ref_y is not None:
        score += math.hypot(cand["cx"] - ref_x, cand["cy"] - ref_y) * 1.50
    return score


def is_baby_motion_contour(nx: float, ny: float, nw: float, nh: float, frac: float) -> bool:
    if not (0.015 <= frac <= 0.18):
        return False
    if nh > 0.40:
        return False
    cy = ny + 0.5 * nh
    if cy < 0.22:
        return False
    aspect = nh / max(nw, 1e-3)
    if aspect > 1.55 and nh > 0.26:
        return False
    return True


def mask_adult_zones(thresh, zones: List[Tuple[float, float, float, float, float]], w: int, h: int) -> None:
    for x1, y1, x2, y2, _ in zones:
        px1 = max(0, int((x1 - 0.05) * w))
        py1 = max(0, int(y1 * h))
        px2 = min(w, int((x2 + 0.05) * w))
        py2 = min(h, int(y2 * h))
        if px2 > px1 and py2 > py1:
            thresh[py1:py2, px1:px2] = 0


def read_exact(stream, nbytes: int, stop_evt: threading.Event) -> Optional[bytes]:
    buf = bytearray()
    while len(buf) < nbytes and not stop_evt.is_set():
        chunk = stream.read(nbytes - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    if len(buf) < nbytes:
        return None
    return bytes(buf)


def terminate_ff(proc: Optional[subprocess.Popen]) -> None:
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


def main() -> int:
    parser = argparse.ArgumentParser(description="FreeSpotCam OpenCV tracker worker")
    parser.add_argument("--rtsp", default="rtsp://127.0.0.1:8554/spotcam_sd")
    parser.add_argument("--models-dir", required=True)
    parser.add_argument("--fps", type=int, default=4)
    parser.add_argument("--ssd-interval", type=float, default=1.1)
    args = parser.parse_args()

    stop_evt = threading.Event()
    state_lock = threading.Lock()
    ctrl = {
        "motion_resume_at": 0.0,
        "reset_motion": False,
        "ema_x": None,
        "ema_y": None,
        "last_seen": 0.0,
    }

    def _on_signal(_signum, _frame) -> None:
        stop_evt.set()

    signal.signal(signal.SIGTERM, _on_signal)
    signal.signal(signal.SIGINT, _on_signal)

    def _stdin_loop() -> None:
        try:
            for line in sys.stdin:
                line = line.strip()
                if not line:
                    continue
                try:
                    msg = json.loads(line)
                except Exception:
                    continue
                cmd = msg.get("cmd")
                if cmd == "stop":
                    stop_evt.set()
                    return
                if cmd == "reset_motion":
                    try:
                        hold_sec = max(0.5, min(10.0, float(msg.get("hold_sec", 1.5))))
                    except Exception:
                        hold_sec = 1.5
                    with state_lock:
                        ctrl["motion_resume_at"] = time.time() + hold_sec
                        ctrl["reset_motion"] = True
        except Exception:
            pass
        finally:
            stop_evt.set()

    threading.Thread(target=_stdin_loop, daemon=True).start()

    try:
        import cv2
        import numpy as np
    except Exception as exc:
        emit({"type": "error", "error": f"未安裝 OpenCV ({exc})"})
        return 1

    try:
        cv2.setNumThreads(2)
    except Exception:
        pass

    models_dir = Path(args.models_dir)
    face_p = models_dir / "face_detection_yunet_2023mar.onnx"
    proto_p = models_dir / "MobileNetSSD_deploy.prototxt"
    caffe_p = models_dir / "MobileNetSSD_deploy.caffemodel"

    face_det = None
    if face_p.is_file() and hasattr(cv2, "FaceDetectorYN"):
        try:
            face_det = cv2.FaceDetectorYN.create(
                str(face_p), "", (FRAME_W, FRAME_H), 0.52, 0.3, 5
            )
        except Exception as exc:
            emit({"type": "log", "message": f"YuNet load failed: {exc}"})

    person_net = None
    if proto_p.is_file() and caffe_p.is_file():
        try:
            person_net = cv2.dnn.readNetFromCaffe(str(proto_p), str(caffe_p))
        except Exception as exc:
            emit({"type": "log", "message": f"MobileNet-SSD load failed: {exc}"})

    emit({
        "type": "ready",
        "cv2": cv2.__version__,
        "yunet": bool(face_det),
        "ssd": bool(person_net),
    })

    if stop_evt.is_set():
        return 0

    fps = max(1, min(5, int(args.fps)))
    ssd_interval = max(0.5, float(args.ssd_interval))
    ff_cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error",
        "-rtsp_transport", "tcp",
        "-fflags", "nobuffer", "-flags", "low_delay",
        "-i", args.rtsp,
        "-an",
        "-vf", f"fps={fps},scale={FRAME_W}:{FRAME_H}",
        "-f", "rawvideo", "-pix_fmt", "bgr24", "pipe:1",
    ]

    last_ssd_time = 0.0
    prev_gray = None
    last_motion_pt: Optional[Tuple[float, float]] = None
    motion_streak = 0
    last_ai_seen = 0.0
    last_ai_pt: Optional[Tuple[float, float]] = None
    adult_face_zones: List[Tuple[float, float, float, float, float]] = []
    adult_person_zones: List[Tuple[float, float, float, float, float]] = []
    last_adult_face_log = 0.0
    last_adult_person_log = 0.0

    while not stop_evt.is_set():
        proc: Optional[subprocess.Popen] = None
        try:
            proc = subprocess.Popen(
                ff_cmd,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                bufsize=FRAME_BYTES * 2,
            )
        except Exception as exc:
            emit({"type": "error", "error": f"啟動影像擷取失敗: {exc}"})
            return 1

        frame_cond = threading.Condition()
        frame_slot = {"raw": None, "eof": False}

        def _reader_thread() -> None:
            assert proc.stdout is not None
            try:
                while not stop_evt.is_set():
                    raw = read_exact(proc.stdout, FRAME_BYTES, stop_evt)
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

                frame = np.frombuffer(raw, dtype=np.uint8).reshape((FRAME_H, FRAME_W, 3))
                now = time.time()
                adult_face_zones = prune_zones(adult_face_zones, now)
                adult_person_zones = prune_zones(adult_person_zones, now)
                with state_lock:
                    if ctrl["reset_motion"]:
                        ctrl["reset_motion"] = False
                        prev_gray = None
                        last_motion_pt = None
                        motion_streak = 0
                    allow_motion = (now >= ctrl["motion_resume_at"] and prev_gray is not None)
                    ref_x = ctrl["ema_x"]
                    ref_y = ctrl["ema_y"]
                    recent = ctrl["last_seen"] > 0 and (now - ctrl["last_seen"]) < 3.0

                person_det: Optional[dict] = None
                face_det_cand: Optional[dict] = None

                # Step 1: Always refresh MobileNet-SSD on its interval FIRST so tall/standing adult bodies
                # populate adult_person_zones before faces are evaluated.
                if person_net is not None and (now - last_ssd_time) >= ssd_interval:
                    last_ssd_time = now
                    try:
                        blob = cv2.dnn.blobFromImage(frame, 0.007843, (300, 300), 127.5)
                        person_net.setInput(blob)
                        dets = person_net.forward()
                        baby_person_cands: List[Tuple[float, dict]] = []
                        for i in range(dets.shape[2]):
                            cls_id = int(dets[0, 0, i, 1])
                            conf = float(dets[0, 0, i, 2])
                            if cls_id != 15 or conf < 0.55:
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
                            if is_adult_person(x1, y1, x2, y2, adult_face_zones):
                                add_zone(adult_person_zones, x1, y1, x2, y2, now + ADULT_ZONE_TTL_SEC)
                                if (now - last_adult_person_log) >= 5.0:
                                    last_adult_person_log = now
                                    aspect = nh / max(nw, 1e-3)
                                    emit({"type": "log", "message": f"ignored adult person (h={nh:.2f}, ar={aspect:.2f})"})
                                continue
                            cand = {
                                "x": x1, "y": y1, "w": nw, "h": nh,
                                "cx": x1 + 0.5 * nw, "cy": y1 + 0.42 * nh,
                                "conf": round(conf, 3),
                            }
                            rank = baby_person_rank(cand, ref_x, ref_y, recent)
                            baby_person_cands.append((rank, cand))
                        if baby_person_cands:
                            baby_person_cands.sort(key=lambda item: item[0])
                            person_det = baby_person_cands[0][1]
                    except Exception:
                        pass

                # Step 2: Run YuNet face detector and filter against active adult_person_zones + physical scale.
                if face_det is not None:
                    try:
                        face_det.setInputSize((FRAME_W, FRAME_H))
                        _, faces = face_det.detect(frame)
                        if faces is not None and len(faces) > 0:
                            baby_face_cands: List[Tuple[float, dict]] = []
                            for f in faces:
                                fx, fy, fw, fh = float(f[0]), float(f[1]), float(f[2]), float(f[3])
                                nx = max(0.0, min(1.0, fx / FRAME_W))
                                ny = max(0.0, min(1.0, fy / FRAME_H))
                                nw = max(0.0, min(1.0 - nx, fw / FRAME_W))
                                nh = max(0.0, min(1.0 - ny, fh / FRAME_H))
                                if nw * nh < 0.002:
                                    continue
                                if is_adult_face(nx, ny, nw, nh, adult_person_zones):
                                    add_zone(adult_face_zones, nx, ny, nx + nw, ny + nh, now + ADULT_ZONE_TTL_SEC)
                                    add_zone(
                                        adult_person_zones,
                                        nx - nw, ny - 0.3 * nh,
                                        nx + 2.0 * nw, min(1.0, ny + 4.5 * nh),
                                        now + ADULT_ZONE_TTL_SEC,
                                    )
                                    if (now - last_adult_face_log) >= 5.0:
                                        last_adult_face_log = now
                                        emit({"type": "log", "message": f"ignored adult face (h={nh:.2f}, y={ny:.2f})"})
                                    continue
                                cand = {
                                    "x": nx, "y": ny, "w": nw, "h": nh,
                                    "cx": nx + 0.5 * nw, "cy": ny + 0.5 * nh,
                                    "conf": round(float(f[14]) if len(f) > 14 else 0.6, 3),
                                }
                                rank = baby_face_rank(cand, ref_x, ref_y, recent)
                                baby_face_cands.append((rank, cand))
                            if baby_face_cands:
                                baby_face_cands.sort(key=lambda item: item[0])
                                face_det_cand = baby_face_cands[0][1]
                    except Exception:
                        pass

                det: Optional[dict] = None
                src = "none"
                if face_det_cand is not None:
                    det = face_det_cand
                    src = "face"
                    last_motion_pt = None
                    motion_streak = 0
                elif person_det is not None:
                    det = person_det
                    src = "person"
                    last_motion_pt = None
                    motion_streak = 0

                # Step 3: Strict adult-masked motion fallback (only with recent AI baby context).
                if det is None:
                    ai_context_ok = (
                        last_ai_pt is not None
                        and last_ai_seen > 0
                        and (now - last_ai_seen) <= AI_MOTION_CONTEXT_SEC
                    )
                    if allow_motion and prev_gray is not None and ai_context_ok:
                        try:
                            gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
                            gray = cv2.GaussianBlur(gray, (5, 5), 0)
                            diff = cv2.absdiff(prev_gray, gray)
                            _, thresh = cv2.threshold(diff, 35, 255, cv2.THRESH_BINARY)
                            kernel = np.ones((7, 7), np.uint8)
                            thresh = cv2.dilate(thresh, kernel, iterations=2)
                            all_adult_zones = adult_person_zones + adult_face_zones
                            if all_adult_zones:
                                mask_adult_zones(thresh, all_adult_zones, FRAME_W, FRAME_H)
                            contours, _ = cv2.findContours(thresh, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
                            frame_area = float(FRAME_W * FRAME_H)
                            best_cnt = None
                            best_area = 0.0
                            for cnt in contours:
                                area = cv2.contourArea(cnt)
                                frac = area / frame_area
                                rx, ry, rw, rh = cv2.boundingRect(cnt)
                                nx, ny, nw, nh = rx / FRAME_W, ry / FRAME_H, rw / FRAME_W, rh / FRAME_H
                                if not is_baby_motion_contour(nx, ny, nw, nh, frac):
                                    continue
                                cx = nx + 0.5 * nw
                                cy = ny + 0.5 * nh
                                if math.hypot(cx - last_ai_pt[0], cy - last_ai_pt[1]) > AI_HIJACK_MAX_DIST:
                                    continue
                                if area > best_area:
                                    best_area = area
                                    best_cnt = (nx, ny, nw, nh, cx, cy)
                            if best_cnt is not None:
                                nx, ny, nw, nh, cx, cy = best_cnt
                                prev_pt = last_motion_pt
                                last_motion_pt = (cx, cy)
                                if prev_pt is not None and math.hypot(cx - prev_pt[0], cy - prev_pt[1]) <= 0.18:
                                    motion_streak += 1
                                else:
                                    motion_streak = 1
                                if motion_streak >= 3:
                                    det = {"x": nx, "y": ny, "w": nw, "h": nh, "cx": cx, "cy": cy, "conf": 0.5}
                                    src = "motion"
                            else:
                                last_motion_pt = None
                                motion_streak = 0
                        except Exception:
                            pass
                    else:
                        last_motion_pt = None
                        motion_streak = 0

                if det is not None:
                    if src in ("face", "person"):
                        last_ai_seen = now
                        last_ai_pt = (det["cx"], det["cy"])
                    with state_lock:
                        ctrl["last_seen"] = now
                        if ctrl["ema_x"] is None or ctrl["ema_y"] is None:
                            ctrl["ema_x"] = det["cx"]
                            ctrl["ema_y"] = det["cy"]
                        else:
                            ctrl["ema_x"] = 0.78 * det["cx"] + 0.22 * ctrl["ema_x"]
                            ctrl["ema_y"] = 0.78 * det["cy"] + 0.22 * ctrl["ema_y"]

                emit({"type": "det", "det": det, "source": src})

                with state_lock:
                    can_update_bg = (now >= ctrl["motion_resume_at"])
                if can_update_bg:
                    try:
                        g = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
                        prev_gray = cv2.GaussianBlur(g, (5, 5), 0)
                    except Exception:
                        pass
        finally:
            terminate_ff(proc)
            rt.join(timeout=1.0)

        if not stop_evt.is_set():
            stop_evt.wait(2.0)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
