#!/usr/bin/env python3
"""Run Trishul's fixed-position UCI benchmark (HCE)."""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--depth", type=int, default=6)
    parser.add_argument("--threads", type=int, default=1)
    parser.add_argument("--mode", choices=("HCE",), default="HCE")
    parser.add_argument("--timeout", type=int, default=900)
    args = parser.parse_args()
    if args.depth < 1 or args.threads < 1:
        parser.error("depth and threads must be positive integers")

    root = Path(__file__).resolve().parent
    exe = root / "Trishul" / "src" / ("trishul.exe" if sys.platform == "win32" else "trishul")
    if not exe.is_file():
        print(f"Engine not found: {exe}. Build first with ./build.sh or ./build.ps1.", file=sys.stderr)
        return 2

    commands = (
        "uci\n"
        "isready\n"
        "setoption name UseBook value false\n"
        f"setoption name Evaluation value {args.mode}\n"
        f"bench {args.depth} {args.threads}\n"
        "quit\n"
    )
    try:
        result = subprocess.run(
            [str(exe)], input=commands, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            timeout=args.timeout, check=False,
        )
    except subprocess.TimeoutExpired:
        print(f"Benchmark timed out after {args.timeout}s", file=sys.stderr)
        return 124

    log_path = root / f"bench_{args.mode.lower()}_d{args.depth}_t{args.threads}.log"
    log_path.write_text(result.stdout, encoding="utf-8")
    interesting = [line for line in result.stdout.splitlines()
                   if line.startswith(("id name ", "info string build ",
                                       "info string Evaluation applied:",
                                       "info string bench done"))]
    for line in interesting:
        print(line)

    summaries = re.findall(
        r"info string bench done nodes (\d+) time ([0-9.]+)s nps (\d+) depth (\d+) threads (\d+) eval ([\w-]+)",
        result.stdout,
    )
    if result.returncode != 0:
        print(f"Engine exited with code {result.returncode}; full log: {log_path}", file=sys.stderr)
        return result.returncode or 1
    if not summaries:
        print(f"No benchmark summary found; full log: {log_path}", file=sys.stderr)
        return 1
    nodes, seconds, nps, depth, threads, mode = summaries[-1]
    print(f"SUMMARY mode={mode} nodes={nodes} time={seconds}s nps={nps} depth={depth} threads={threads}")
    print(f"Full log: {log_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
