#!/usr/bin/env python3
"""UCI smoke test for current Trishul. Build pure UCI with `make GUI=1`."""
from __future__ import annotations
import queue, subprocess, sys, threading, time
from pathlib import Path

def main() -> int:
    if len(sys.argv)!=2: raise SystemExit('usage: python3 tests/uci_smoke.py ./trishul')
    proc=subprocess.Popen([str(Path(sys.argv[1]).resolve())],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,bufsize=1)
    assert proc.stdin is not None and proc.stdout is not None
    q: queue.Queue[str|None]=queue.Queue()
    def reader():
        for line in proc.stdout: q.put(line.rstrip('\r\n'))
        q.put(None)
    threading.Thread(target=reader,daemon=True).start()
    def send(s):
        if proc.poll() is not None: raise RuntimeError(f'engine exited early: {proc.returncode}')
        proc.stdin.write(s+'\n'); proc.stdin.flush()
    def until(pred,label,timeout=30):
        out=[]; end=time.monotonic()+timeout
        while time.monotonic()<end:
            try: line=q.get(timeout=max(.01,end-time.monotonic()))
            except queue.Empty: break
            if line is None: break
            out.append(line)
            if pred(line): return out
        raise RuntimeError(f'timeout waiting for {label}:\n'+'\n'.join(out[-30:]))
    try:
        send('uci'); uci=until(lambda x:x=='uciok','uciok')
        for opt in ('option name Threads','option name UseBook'):
            if not any(x.startswith(opt) for x in uci): raise RuntimeError(f'missing UCI option: {opt}')
        send('isready'); until(lambda x:x=='readyok','readyok')
        send('setoption name UseBook value false')
        send('position startpos')
        if any('UseNNUE' in x for x in uci):
            raise RuntimeError('NNUE option must not be advertised in the NNUE-free build')
        send('go depth 2')
        out=until(lambda x:x.startswith('bestmove '),'bestmove')
        if not any(x.startswith('info depth ') for x in out): raise RuntimeError('search returned no depth info')
        # A live search must still be interruptible after NNUE removal.
        send('go infinite')
        time.sleep(0.05)
        send('stop')
        until(lambda x:x.startswith('bestmove '),'bestmove after stop')
        send('isready'); until(lambda x:x=='readyok','readyok')
        send('quit'); proc.wait(timeout=10)
        if proc.returncode!=0: raise RuntimeError(f'engine exit code {proc.returncode}')
        print('UCI smoke test: PASS'); return 0
    finally:
        if proc.poll() is None: proc.kill()
if __name__=='__main__': raise SystemExit(main())
