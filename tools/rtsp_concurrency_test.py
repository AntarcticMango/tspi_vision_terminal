#!/usr/bin/env python3
"""
RTSP concurrency test helper.

The script starts many ffmpeg clients against one RTSP URL, keeps them running
together for a short window, and reports which clients connected cleanly.
It uses stream copy to avoid spending CPU on video decoding.

# ── 使用示例 ──────────────────────────────────────────────────
# 注意：本工具依赖本地 ffmpeg，在板端或装有 ffmpeg 的机器上运行。
#
#   1. 基础测试（默认 12 路客户端拉 rtsp://127.0.0.1:8554/live）：
#      python3 tools/rtsp_concurrency_test.py
#
#   2. 指定 RTSP 地址和并发路数：
#      python3 tools/rtsp_concurrency_test.py rtsp://192.168.1.88:8554/live -n 8
#
#   3. 使用 TCP 传输 + 自定义保持时长：
#      python3 tools/rtsp_concurrency_test.py rtsp://192.168.1.88:8554/live \
#          -n 16 --transport tcp --hold 30 --ramp-delay 0.5
#
#   -n, --clients      最大并发客户端数，默认 12
#   --hold              所有客户端启动后保持运行秒数，默认 20
#   --ramp-delay        每两个客户端启动间隔秒数，默认 1.0
#   --transport         RTSP 传输协议 udp|tcp，默认 udp
#   --ffmpeg            ffmpeg 可执行文件路径，默认 ffmpeg
#
#   输出指标：
#     clean      – 无任何错误，正常接收帧
#     playable   – 连接成功且有输出帧（可能有轻微错误）
#     connected  – 仅 RTSP 握手成功
#     failed     – 中途退出或从未连通
# ─────────────────────────────────────────────────────────────
"""

from __future__ import annotations

import argparse
import os
import shutil
import signal
import subprocess
import sys
import threading
import time
from dataclasses import dataclass, field
from typing import List, Optional


ERROR_PATTERNS = (
    "rtp: missed",
    "missed",
    "bad cseq",
    "max delay reached",
    "non-existing pps",
    "decode_slice_header error",
    "no frame!",
    "connection refused",
    "connection timed out",
    "method setup failed",
    "method describe failed",
    "server returned",
    "invalid data",
    "could not find codec parameters",
)


@dataclass
class ClientState:
    index: int
    process: subprocess.Popen
    started_at: float
    connected: bool = False
    first_progress_at: Optional[float] = None
    last_progress_at: Optional[float] = None
    out_time_sec: float = 0.0
    frame_count: int = 0
    error_count: int = 0
    last_error: str = ""
    last_lines: List[str] = field(default_factory=list)
    stopped_by_script: bool = False

    def add_line(self, line: str) -> None:
        line = line.strip()
        if not line:
            return

        self.last_lines.append(line)
        if len(self.last_lines) > 8:
            self.last_lines.pop(0)

        low = line.lower()
        if "input #0" in low or "stream #0" in low:
            self.connected = True

        if any(pattern in low for pattern in ERROR_PATTERNS):
            self.error_count += 1
            self.last_error = line

    @property
    def returncode(self) -> Optional[int]:
        return self.process.poll()

    @property
    def alive(self) -> bool:
        return self.returncode is None

    @property
    def had_progress(self) -> bool:
        return self.first_progress_at is not None or self.out_time_sec > 0.0

    @property
    def exited_early(self) -> bool:
        return self.returncode is not None and not self.stopped_by_script

    @property
    def playable(self) -> bool:
        return self.connected and self.had_progress and not self.exited_early

    @property
    def clean(self) -> bool:
        return self.playable and self.error_count == 0


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Start multiple ffmpeg RTSP clients and estimate stream capacity."
    )
    parser.add_argument(
        "url",
        nargs="?",
        default="rtsp://127.0.0.1:8554/live",
        help="RTSP URL, for example rtsp://192.168.1.88:8554/live",
    )
    parser.add_argument(
        "-n",
        "--clients",
        type=int,
        default=12,
        help="maximum concurrent ffmpeg clients to start",
    )
    parser.add_argument(
        "--hold",
        type=float,
        default=20.0,
        help="seconds to keep all clients running after ramp-up",
    )
    parser.add_argument(
        "--ramp-delay",
        type=float,
        default=1.0,
        help="seconds to wait between starting clients",
    )
    parser.add_argument(
        "--transport",
        choices=("udp", "tcp"),
        default="udp",
        help="RTSP transport; this project currently expects udp",
    )
    parser.add_argument(
        "--ffmpeg",
        default="ffmpeg",
        help="ffmpeg executable path",
    )
    parser.add_argument(
        "--connect-grace",
        type=float,
        default=5.0,
        help="seconds before a newly started client is counted as slow to connect",
    )
    parser.add_argument(
        "--stop-timeout",
        type=float,
        default=3.0,
        help="seconds to wait after terminate before kill",
    )
    return parser.parse_args()


def ffmpeg_command(ffmpeg: str, url: str, transport: str) -> List[str]:
    return [
        ffmpeg,
        "-hide_banner",
        "-nostdin",
        "-nostats",
        "-loglevel",
        "info",
        "-rtsp_transport",
        transport,
        "-i",
        url,
        "-map",
        "0:v:0",
        "-c:v",
        "copy",
        "-an",
        "-f",
        "null",
        os.devnull,
        "-progress",
        "pipe:1",
    ]


def parse_progress_line(state: ClientState, line: str) -> None:
    line = line.strip()
    if not line or "=" not in line:
        return

    key, value = line.split("=", 1)
    now = time.monotonic()

    if key == "frame":
        try:
            state.frame_count = max(state.frame_count, int(value))
        except ValueError:
            pass
    elif key == "out_time_us":
        try:
            state.out_time_sec = max(state.out_time_sec, int(value) / 1_000_000.0)
        except ValueError:
            pass
    elif key == "progress":
        state.last_progress_at = now
        if state.first_progress_at is None:
            state.first_progress_at = now
        state.connected = True


def read_stdout(state: ClientState) -> None:
    assert state.process.stdout is not None
    for line in state.process.stdout:
        parse_progress_line(state, line)


def read_stderr(state: ClientState) -> None:
    assert state.process.stderr is not None
    for line in state.process.stderr:
        state.add_line(line)


def start_client(index: int, cmd: List[str]) -> ClientState:
    process = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
        start_new_session=True,
    )
    state = ClientState(index=index, process=process, started_at=time.monotonic())

    threading.Thread(target=read_stdout, args=(state,), daemon=True).start()
    threading.Thread(target=read_stderr, args=(state,), daemon=True).start()
    return state


def terminate_client(state: ClientState, stop_timeout: float) -> None:
    if state.returncode is not None:
        return

    state.stopped_by_script = True
    try:
        os.killpg(state.process.pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    except PermissionError:
        state.process.terminate()

    try:
        state.process.wait(timeout=stop_timeout)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(state.process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        except PermissionError:
            state.process.kill()
        state.process.wait(timeout=stop_timeout)


def status_text(state: ClientState) -> str:
    if state.clean:
        return "clean"
    if state.playable:
        return "playable-with-errors"
    if state.connected:
        return "connected-no-progress"
    if state.exited_early:
        return "failed"
    if state.alive:
        return "starting"
    return "stopped"


def print_live_status(states: List[ClientState]) -> None:
    clean = sum(1 for s in states if s.clean)
    playable = sum(1 for s in states if s.playable)
    alive = sum(1 for s in states if s.alive)
    errors = sum(s.error_count for s in states)
    print(
        f"status: started={len(states)} alive={alive} playable={playable} "
        f"clean={clean} errors={errors}",
        flush=True,
    )


def max_clean_prefix(states: List[ClientState]) -> int:
    count = 0
    for state in sorted(states, key=lambda item: item.index):
        if not state.clean:
            break
        count += 1
    return count


def main() -> int:
    args = parse_args()

    ffmpeg = shutil.which(args.ffmpeg) if os.path.basename(args.ffmpeg) == args.ffmpeg else args.ffmpeg
    if not ffmpeg or not os.path.exists(ffmpeg):
        print(f"error: ffmpeg not found: {args.ffmpeg}", file=sys.stderr)
        return 2

    if args.clients <= 0:
        print("error: --clients must be > 0", file=sys.stderr)
        return 2

    cmd = ffmpeg_command(ffmpeg, args.url, args.transport)
    states: List[ClientState] = []

    print(f"url: {args.url}")
    print(f"transport: {args.transport}")
    print(f"clients: {args.clients}, ramp_delay: {args.ramp_delay}s, hold: {args.hold}s")
    print("ffmpeg command:")
    print(" ".join(cmd))

    try:
        for index in range(1, args.clients + 1):
            state = start_client(index, cmd)
            states.append(state)
            print(f"started client {index}/{args.clients}, pid={state.process.pid}", flush=True)

            deadline = time.monotonic() + args.ramp_delay
            warned_slow = False
            while time.monotonic() < deadline:
                time.sleep(0.2)
                if (
                    not warned_slow
                    and not state.connected
                    and time.monotonic() - state.started_at > args.connect_grace
                ):
                    print(f"client {index}: still waiting for RTSP progress", flush=True)
                    warned_slow = True

            print_live_status(states)

        hold_until = time.monotonic() + args.hold
        while time.monotonic() < hold_until:
            time.sleep(min(2.0, max(0.1, hold_until - time.monotonic())))
            print_live_status(states)

    except KeyboardInterrupt:
        print("\ninterrupted, stopping clients...", flush=True)
    finally:
        for state in states:
            terminate_client(state, args.stop_timeout)

    print("\nsummary:")
    print(
        "idx  status                rc    frames  out_time  errors  last_error",
        flush=True,
    )
    for state in states:
        rc = state.returncode
        rc_text = "run" if rc is None else str(rc)
        print(
            f"{state.index:>3}  {status_text(state):<20} "
            f"{rc_text:>4}  {state.frame_count:>6}  "
            f"{state.out_time_sec:>8.2f}  {state.error_count:>6}  "
            f"{state.last_error[:100]}",
            flush=True,
        )

    clean = sum(1 for s in states if s.clean)
    playable = sum(1 for s in states if s.playable)
    print()
    print(f"estimated clean prefix capacity: {max_clean_prefix(states)}")
    print(f"clean clients total: {clean}")
    print(f"playable clients total: {playable}")

    if playable < args.clients:
        return 1
    if clean < args.clients:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
