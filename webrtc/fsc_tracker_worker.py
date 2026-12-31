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


def emit(obj: dict) -> None:
    try:
        sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
        sys.stdout.flush()
    except BrokenPipeError:
        sys.exit(0)
    except Exception:
        pass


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
                str(face_p), "", (FRAME_W, FRAME_H), 0.48, 0.3, 5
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

    def pick_candidate(cands: List[Tuple[float, dict]]) -> Optional[dict]:
        if not cands:
            return None
        with state_lock:
            ref_x = ctrl["ema_x"]
            ref_y = ctrl["ema_y"]
            recent = ctrl["last_seen"] > 0 and (time.time() - ctrl["last_seen"]) < 3.0
        if recent and ref_x is not None and ref_y is not None and len(cands) > 1:
            cands.sort(key=lambda item: (item[1]["cx"] - ref_x) ** 2 + (item[1]["cy"] - ref_y) ** 2)
            return cands[0][1]
        cands.sort(key=lambda item: item[0], reverse=True)
        return cands[0][1]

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
                with state_lock:
                    if ctrl["reset_motion"]:
                        ctrl["reset_motion"] = False
                        prev_gray = None
                        last_motion_pt = None
                    allow_motion = (now >= ctrl["motion_resume_at"] and prev_gray is not None)

                det: Optional[dict] = None
                src = "none"

                # 1. YuNet face detector
                if face_det is not None:
                    try:
                        face_det.setInputSize((FRAME_W, FRAME_H))
                        _, faces = face_det.detect(frame)
                        if faces is not None and len(faces) > 0:
                            cands: List[Tuple[float, dict]] = []
                            for f in faces:
                                fx, fy, fw, fh = float(f[0]), float(f[1]), float(f[2]), float(f[3])
                                score = float(f[14]) if len(f) > 14 else 0.6
                                nx = max(0.0, min(1.0, fx / FRAME_W))
                                ny = max(0.0, min(1.0, fy / FRAME_H))
                                nw = max(0.0, min(1.0 - nx, fw / FRAME_W))
                                nh = max(0.0, min(1.0 - ny, fh / FRAME_H))
                                if nw * nh >= 0.002:
                                    cands.append((score, {
                                        "x": nx, "y": ny, "w": nw, "h": nh,
                                        "cx": nx + 0.5 * nw, "cy": ny + 0.5 * nh,
                                    }))
                            best = pick_candidate(cands)
                            if best:
                                det = best
                                src = "face"
                                last_motion_pt = None
                    except Exception:
                        pass

                # 2. MobileNet-SSD person detector (throttled)
                if det is None and person_net is not None and (now - last_ssd_time) >= ssd_interval:
                    last_ssd_time = now
                    try:
                        blob = cv2.dnn.blobFromImage(frame, 0.007843, (300, 300), 127.5)
                        person_net.setInput(blob)
                        dets = person_net.forward()
                        cands = []
                        for i in range(dets.shape[2]):
                            cls_id = int(dets[0, 0, i, 1])
                            conf = float(dets[0, 0, i, 2])
                            if cls_id != 15 or conf < 0.36:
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
                        best = pick_candidate(cands)
                        if best:
                            det = best
                            src = "person"
                            last_motion_pt = None
                    except Exception:
                        pass

                # 3. Stationary motion centroid fallback
                if det is None:
                    if allow_motion and prev_gray is not None:
                        try:
                            gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
                            gray = cv2.GaussianBlur(gray, (5, 5), 0)
                            diff = cv2.absdiff(prev_gray, gray)
                            _, thresh = cv2.threshold(diff, 20, 255, cv2.THRESH_BINARY)
                            kernel = np.ones((7, 7), np.uint8)
                            thresh = cv2.dilate(thresh, kernel, iterations=2)
                            contours, _ = cv2.findContours(thresh, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
                            frame_area = float(FRAME_W * FRAME_H)
                            best_cnt = None
                            best_area = 0.0
                            for cnt in contours:
                                area = cv2.contourArea(cnt)
                                frac = area / frame_area
                                if 0.008 <= frac <= 0.48 and area > best_area:
                                    best_area = area
                                    best_cnt = cnt
                            if best_cnt is not None:
                                rx, ry, rw, rh = cv2.boundingRect(best_cnt)
                                nx, ny, nw, nh = rx / FRAME_W, ry / FRAME_H, rw / FRAME_W, rh / FRAME_H
                                cx, cy = nx + 0.5 * nw, ny + 0.5 * nh
                                prev_pt = last_motion_pt
                                last_motion_pt = (cx, cy)
                                if prev_pt is not None and math.hypot(cx - prev_pt[0], cy - prev_pt[1]) <= 0.22:
                                    det = {"x": nx, "y": ny, "w": nw, "h": nh, "cx": cx, "cy": cy}
                                    src = "motion"
                            else:
                                last_motion_pt = None
                        except Exception:
                            pass
                    else:
                        last_motion_pt = None

                if det is not None:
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
