#!/usr/bin/env python3
"""Regression tests for Trishul's second UCI QoL batch."""
from __future__ import annotations

import os
import queue
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path


MOVE_RE = re.compile(r"^[a-h][1-8][a-h][1-8][qrbn]?$", re.I)


def main() -> int:
    if len(sys.argv) != 2:
        raise SystemExit("usage: python3 tests/uci_batch2_smoke.py ./trishul")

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

    def until(predicate, label: str, timeout: float = 30.0) -> list[str]:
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
        raise RuntimeError(f"timeout waiting for {label}:\n" + "\n".join(output[-40:]))

    try:
        send("uci")
        uci = until(lambda line: line == "uciok", "uciok")
        required = (
            "option name MultiPV type spin default 1",
            "option name Move Overhead type spin default 20",
            "option name InfoInterval type spin default 100",
            "option name DebugLog type check default false",
            "option name LogFile type string default trishul_uci.log",
        )
        for option in required:
            if not any(line.startswith(option) for line in uci):
                raise RuntimeError(f"missing/wrong UCI option: {option}")

        send("setoption name UseBook value false")
        until(lambda line: "UseBook applied: false" in line, "disable book")
        send("setoption name DetailedInfo value true")
        until(lambda line: "DetailedInfo applied: true" in line, "DetailedInfo")

        # MultiPV must expose N ranked lines, with distinct root moves.
        send("setoption name MultiPV value 3")
        until(lambda line: "MultiPV applied: 3" in line, "MultiPV option")
        send("position startpos")
        send("go depth 2")
        multipv_output = until(lambda line: line.startswith("bestmove "), "MultiPV bestmove")
        depth_two = [line for line in multipv_output if line.startswith("info depth 2 multipv ")]
        if len(depth_two) != 3:
            raise RuntimeError(f"expected three MultiPV lines at depth 2, got {depth_two}")
        roots = [line.split(" pv ", 1)[1].split()[0] for line in depth_two]
        if len(set(roots)) != 3:
            raise RuntimeError(f"MultiPV root moves are not distinct: {roots}")
        send("setoption name MultiPV value 1")
        until(lambda line: "MultiPV applied: 1" in line, "reset MultiPV")

        # searchmoves must constrain the root move, even with an opening book installed.
        send("go searchmoves e2e4 d2d4 depth 3")
        restricted = until(lambda line: line.startswith("bestmove "), "searchmoves bestmove")
        best = restricted[-1].split()[1]
        if best not in {"e2e4", "d2d4"}:
            raise RuntimeError(f"searchmoves returned an unrequested root move: {best}")
        if not any("rootmoves 2" in line for line in restricted):
            raise RuntimeError("searchmoves did not report the two-move root restriction")

        # A book hit must not override explicit searchmoves or MultiPV requests.
        send("setoption name UseBook value true")
        until(lambda line: "UseBook applied: true" in line, "enable book")
        send("go searchmoves e2e4 d2d4 depth 2")
        book_restricted = until(lambda line: line.startswith("bestmove "),
                                "searchmoves with book enabled")
        if book_restricted[-1].split()[1] not in {"e2e4", "d2d4"}:
            raise RuntimeError("opening book overrode the explicit searchmoves filter")
        send("setoption name MultiPV value 3")
        until(lambda line: "MultiPV applied: 3" in line, "MultiPV with book enabled")
        send("go depth 2")
        book_multipv = until(lambda line: line.startswith("bestmove "),
                             "MultiPV with book enabled")
        if len([line for line in book_multipv
                if line.startswith("info depth 2 multipv ")]) != 3:
            raise RuntimeError("opening book overrode the MultiPV request")
        send("setoption name Threads value 2")
        until(lambda line: "Threads applied: 2" in line, "Threads=2")
        send("go depth 2")
        threaded_multipv = until(lambda line: line.startswith("bestmove "),
                                 "two-thread MultiPV")
        if len([line for line in threaded_multipv
                if line.startswith("info depth 2 multipv ")]) != 3:
            raise RuntimeError("two-thread MultiPV did not produce three lines")
        send("setoption name Threads value 1")
        until(lambda line: "Threads applied: 1" in line, "Threads=1 restore")
        send("setoption name MultiPV value 1")
        until(lambda line: "MultiPV applied: 1" in line, "reset MultiPV after book test")
        # Benchmark must isolate itself from enabled book / MultiPV settings
        # and report a real node count instead of the old zero placeholder.
        send("setoption name MultiPV value 3")
        until(lambda line: "MultiPV applied: 3" in line, "MultiPV before bench")
        send("bench 2 1")
        bench_output = until(lambda line: "bench done" in line, "bench completion", 60.0)
        bench_line = next(line for line in bench_output if "bench done" in line)
        node_match = re.search(r"\bnodes (\d+)", bench_line)
        if not node_match or int(node_match.group(1)) <= 0:
            raise RuntimeError(f"bench returned an empty node count: {bench_line}")
        send("setoption name MultiPV value 1")
        until(lambda line: "MultiPV applied: 1" in line, "reset MultiPV after bench")
        send("setoption name UseBook value false")
        until(lambda line: "UseBook applied: false" in line, "disable book after book test")

        # InfoInterval=0 means every root move can be reported immediately.
        send("setoption name InfoInterval value 0")
        until(lambda line: "InfoInterval applied: 0 ms" in line, "InfoInterval")
        send("position startpos")
        send("go depth 1")
        live = until(lambda line: line.startswith("bestmove "), "live telemetry")
        currmoves = [line for line in live if " currmove " in line and " currmovenumber " in line]
        if len(currmoves) < 2:
            raise RuntimeError(f"expected multiple live currmove updates, got {currmoves}")

        # Node-limited searches must stop and still return a legal fallback move.
        send("go nodes 1")
        tiny_nodes = until(lambda line: line.startswith("bestmove "), "nodes=1 bestmove")
        tiny_best = tiny_nodes[-1].split()[1]
        if not MOVE_RE.match(tiny_best):
            raise RuntimeError(f"nodes=1 failed to return a legal UCI-shaped fallback: {tiny_best}")

        # Mate limits cap the search depth at two plies per requested move.
        send("position fen 7k/8/5KQ1/8/8/8/8/8 w - - 0 1")
        send("go mate 1")
        mate_output = until(lambda line: line.startswith("bestmove "), "mate-in-one search")
        if mate_output[-1].split()[1] != "g6g7" or not any(
            "score mate 1" in line for line in mate_output
        ):
            raise RuntimeError(f"mate limit / score regression: {mate_output}")

        # Move Overhead and build identification.
        send("setoption name Move Overhead value 37")
        until(lambda line: "Move Overhead applied: 37 ms (next search)" in line, "Move Overhead")
        send("buildinfo")
        build = until(lambda line: line.startswith("info string build "), "buildinfo")[-1]
        for field in ("compiler=", "architecture=", "features=", "evaluator=HCE"):
            if field not in build:
                raise RuntimeError(f"buildinfo omitted {field}: {build}")

        # Separate log file must capture protocol commands and lifecycle events.
        with tempfile.TemporaryDirectory(prefix="trishul-qol-") as temp_dir:
            log_path = Path(temp_dir) / "uci diagnostics.log"
            send("setoption name LogFile value " + str(log_path))
            until(lambda line: "LogFile applied:" in line, "LogFile")
            send("setoption name DebugLog value true")
            until(lambda line: "DebugLog applied: true" in line, "enable DebugLog")
            send("position startpos")
            send("go depth 2")
            until(lambda line: line.startswith("bestmove "), "logged search")
            send("setoption name DebugLog value false")
            until(lambda line: "DebugLog applied: false" in line, "disable DebugLog")
            log_contents = log_path.read_text(encoding="utf-8")
            for marker in ("IN go depth 2", "EVENT search_start", "EVENT search_result"):
                if marker not in log_contents:
                    raise RuntimeError(f"diagnostic log missing {marker!r}: {log_contents}")

        send("quit")
        proc.wait(timeout=10)
        if proc.returncode != 0:
            raise RuntimeError(f"engine exit code {proc.returncode}")

        print("UCI Batch 2 smoke test: PASS")
        print(" - MultiPV ranking / distinct root lines / two threads: PASS")
        print(" - searchmoves root restriction (including book bypass): PASS")
        print(" - live currmove telemetry / InfoInterval: PASS")
        print(" - nodes limit with legal fallback: PASS")
        print(" - Move Overhead / mate limit / buildinfo / isolated bench: PASS")
        print(" - separate diagnostic log: PASS")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
