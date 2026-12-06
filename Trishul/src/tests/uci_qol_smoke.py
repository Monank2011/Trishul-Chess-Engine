#!/usr/bin/env python3
"""Regression tests for UCI options, detailed telemetry, and ponder support."""
from __future__ import annotations

import queue
import subprocess
import sys
import threading
import time
from pathlib import Path


def main() -> int:
    if len(sys.argv) != 2:
        raise SystemExit("usage: python3 tests/uci_qol_smoke.py ./trishul")

    proc = subprocess.Popen(
        [str(Path(sys.argv[1]).resolve())],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
    )
    assert proc.stdin is not None and proc.stdout is not None

    lines: queue.Queue[str | None] = queue.Queue()

    def reader() -> None:
        for line in proc.stdout:
            lines.put(line.rstrip("\r\n"))
        lines.put(None)

    threading.Thread(target=reader, daemon=True).start()

    def send(command: str) -> None:
        if proc.poll() is not None:
            raise RuntimeError(f"engine exited early: {proc.returncode}")
        proc.stdin.write(command + "\n")
        proc.stdin.flush()

    def until(predicate, label: str, timeout: float = 20.0) -> list[str]:
        output: list[str] = []
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                line = lines.get(timeout=min(0.1, deadline - time.monotonic()))
            except queue.Empty:
                continue
            if line is None:
                raise RuntimeError(f"engine ended while waiting for {label}")
            output.append(line)
            if predicate(line):
                return output
        raise RuntimeError(
            f"timeout waiting for {label}:\n" + "\n".join(output[-40:])
        )

    try:
        send("uci")
        uci = until(lambda line: line == "uciok", "uciok")
        expected_options = (
            "option name Threads type spin default 1",
            "option name DetailedInfo type check default false",
            "option name Ponder type check default true",
        )
        for option in expected_options:
            if not any(line.startswith(option) for line in uci):
                raise RuntimeError(f"missing/wrong UCI option: {option}")

        send("isready")
        until(lambda line: line == "readyok", "readyok")

        send("setoption name UseBook value false")
        until(lambda line: "UseBook applied: false" in line, "UseBook confirmation")
        send("position startpos")
        send("go depth 1")
        basic = until(lambda line: line.startswith("bestmove "), "basic search")
        basic_info = [line for line in basic if line.startswith("info depth ")]
        if not basic_info or any("seldepth " in line or " nodes " in line for line in basic_info):
            raise RuntimeError(f"DetailedInfo should default to off: {basic_info}")

        send("setoption name Hash value 16")
        until(lambda line: "Hash applied: 16 MB" in line, "Hash confirmation")
        send("setoption name BookFile value <empty>")
        until(lambda line: "BookFile applied: built-in repertoire" in line,
              "BookFile confirmation")
        send("setoption name Clear Hash")
        until(lambda line: "Clear Hash applied" in line, "Clear Hash confirmation")
        send("setoption name DetailedInfo value true")
        until(lambda line: "DetailedInfo applied: true" in line, "DetailedInfo confirmation")
        send("setoption name Threads value 2")
        until(lambda line: "Threads applied: 2" in line, "Threads confirmation")

        send("position startpos")
        send("go depth 3")
        normal = until(lambda line: line.startswith("bestmove "), "normal bestmove")
        best_line = next(line for line in normal if line.startswith("bestmove "))
        if " ponder " not in best_line:
            raise RuntimeError(f"bestmove omitted its predicted reply: {best_line}")
        info = [line for line in normal if line.startswith("info depth ")]
        if not info:
            raise RuntimeError("normal search emitted no depth information")
        for field in ("seldepth ", "nodes ", "nps ", "time ", "hashfull "):
            if not all(field in line for line in info):
                raise RuntimeError(f"DetailedInfo omitted {field!r}: {info}")

        # Ponder hit: thinking starts immediately, but the move clock starts
        # only when ponderhit is received.
        send("go ponder wtime 10000 btime 10000 winc 100 binc 100")
        ponder_start = until(
            lambda line: "Ponder search started" in line,
            "ponder start",
        )
        ponder_info = until(
            lambda line: line.startswith("info depth "),
            "ponder depth info",
        )
        send("ponderhit")
        until(
            lambda line: "ponderhit accepted; game clock started" in line,
            "ponderhit confirmation",
        )
        until(lambda line: line.startswith("bestmove "), "ponderhit bestmove", 20.0)

        # Ponder miss: stop must still be honoured and return a bestmove.
        send("go ponder")
        until(lambda line: "Ponder search started" in line, "second ponder start")
        until(lambda line: line.startswith("info depth "), "second ponder info")
        send("stop")
        until(lambda line: line.startswith("bestmove "), "bestmove after ponder stop", 20.0)

        # Ponder option off: a ponder token is treated as an ordinary search.
        send("setoption name Ponder value false")
        until(lambda line: "Ponder applied: false" in line, "Ponder-off confirmation")
        send("go ponder wtime 300 btime 300")
        nonponder = until(lambda line: line.startswith("bestmove "), "normal search with Ponder off")
        if any("Ponder search started" in line for line in nonponder):
            raise RuntimeError("Ponder=false still entered ponder mode")

        send("quit")
        proc.wait(timeout=10)
        if proc.returncode != 0:
            raise RuntimeError(f"engine exit code {proc.returncode}")

        print("UCI QoL smoke test: PASS")
        print(" - option confirmations and Threads=1 default: PASS")
        print(" - DetailedInfo telemetry (seldepth/nodes/nps/time/hashfull): PASS")
        print(" - ponder search + ponderhit clock transition: PASS")
        print(" - ponder stop/miss: PASS")
        print(" - Ponder=false fallback: PASS")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
