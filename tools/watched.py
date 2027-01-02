#!/usr/bin/env python3
"""Run a long command and stop it when it hangs, not when it is slow.

    tools/watched.py [--stall SECONDS] COMMAND [ARGS...]

Once a second this looks for a sign of life: new output, or a change in the set of
processes the command has running, as a build or a test suite makes all the time.
After SECONDS without one (default 180, which is more than TEST_TIMEOUT in
tests/limit.sh) it says what was running and for how long, stops all of it and
exits with status 124. There is no limit on the whole run.

A single process that works for longer than that and prints nothing looks the same
as one that hangs: have it print how far it is, or give a longer --stall. Output
passes through as it comes, so do not pipe the command itself through tail.
"""
import argparse
import os
import signal
import subprocess
import sys
import threading
import time


def processes():
    """pid -> (parent's pid, age, CPU time, command line) of every process."""
    out = subprocess.run(["ps", "-A", "-o", "pid=,ppid=,etime=,time=,args="],
                         capture_output=True, text=True, errors="replace").stdout
    table = {}
    for line in out.splitlines():
        f = line.split(None, 4)
        if len(f) == 5:
            table[int(f[0])] = (int(f[1]), f[2], f[3], f[4])
    return table


def below(table, root):
    """The processes that `root` started, and those they did, parents first."""
    found = [root]
    for pid in found:
        found += [p for p, row in table.items() if row[0] == pid]
    return [p for p in found if p in table]


def main():
    ap = argparse.ArgumentParser(usage="watched.py [--stall SECONDS] COMMAND [ARGS...]")
    ap.add_argument("--stall", type=float, default=180)
    ap.add_argument("command", nargs=argparse.REMAINDER)
    args = ap.parse_args()
    if not args.command:
        ap.error("no command")

    child = subprocess.Popen(args.command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, start_new_session=True)
    alive = [time.monotonic()]

    def copy():
        while chunk := os.read(child.stdout.fileno(), 65536):
            alive[0] = time.monotonic()
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()

    reader = threading.Thread(target=copy, daemon=True)
    reader.start()

    def stop(table):
        for pid in reversed(below(table, child.pid)):
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass

    signal.signal(signal.SIGTERM, lambda *_: (stop(processes()), sys.exit(143)))
    running = None
    try:
        while child.poll() is None:
            time.sleep(1)
            table = processes()
            now = set(below(table, child.pid))
            if now != running:
                running, alive[0] = now, time.monotonic()
            quiet = time.monotonic() - alive[0]
            if quiet < args.stall:
                continue
            print(f"\nwatched: no sign of life for {quiet:.0f} s; stopping:", flush=True)
            for pid in below(table, child.pid):
                _, age, cpu, command = table[pid]
                print(f"  {pid}  running for {age}, CPU time {cpu}  {command[:200]}", flush=True)
            stop(table)
            child.wait()
            return 124
    except KeyboardInterrupt:
        stop(processes())
        return 130
    reader.join(5)
    return child.returncode if child.returncode >= 0 else 128 - child.returncode


if __name__ == "__main__":
    sys.exit(main())
