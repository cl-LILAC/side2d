"""Compare local gateway latency and S2F2 traffic in disposable workspaces.

Run python3 tests/terminal_benchmark.py <daemon> [<daemon> ...].
Results are descriptive. Scheduling, power policy and the Python client
all affect the absolute latencies.
"""
import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import statistics
import tempfile
import time

from ws_v2_test import UnixWsClient, decode_s2f2, start_daemon, stop_daemon


def measure_latency(client, pid, method, iterations):
    def ticks():
        return sum(map(int, Path(f"/proc/{pid}/stat").read_text().split()[13:15]))

    samples = []
    start = ticks()
    for _ in range(iterations):
        t = time.perf_counter_ns()
        result = client.call(method)
        samples.append((time.perf_counter_ns() - t) / 1000)
        assert result["ok"], result
    cpu = 1000 * (ticks() - start) / os.sysconf("SC_CLK_TCK")
    return {"p50_us": statistics.median(samples), "p95_us": sorted(samples)[int(.95 * iterations)],
            "cpu_ms": cpu, "requests": iterations}


def measure_frames(client, cwd):
    command = r'''stty -echo
printf ready
while read -r value; do printf '\r%s' "$value"; done'''
    args = dict(cwd=cwd, cols=128, rows=35, argv=["/bin/sh", "-c", command])
    sid = client.call("terminal.create", args)["payload"]["session_id"]
    assert client.call("terminal.attach", dict(session_id=sid, binary_frames=True))["ok"]
    client.wait_binary(lambda f: any("ready" in row for row in f["dirty_rows"].values()))
    lengths = []
    snapshots = 0
    for i in range(40):
        text = f"line{i:02d}"
        req = dict(id=f"line-{i}", type="terminal.input", session_id=sid, data=text + "\n")
        client.send_frame(1, json.dumps(req).encode())
        while True:
            op, payload = client.recv_frame()
            if op == 1:
                response = json.loads(payload)
                assert response.get("ok", True), response
            elif op == 2:
                frame = decode_s2f2(payload)
                assert frame["session_id"] == int(sid)
                lengths.append(len(payload))
                snapshots += int(frame["is_snapshot"])
                if any(text in line for line in frame["dirty_rows"].values()):
                    break
    return {"frames": len(lengths), "snapshots": snapshots, "s2f2_bytes": sum(lengths)}


def measure(binary):
    with tempfile.TemporaryDirectory(prefix="side2-bench-") as temp:
        root = Path(temp)
        env = dict(SIDE2_ACTIVITY="1", XDG_CONFIG_HOME=temp, XDG_RUNTIME_DIR=temp, XDG_STATE_HOME=temp)
        proc, _, path = start_daemon(str(binary.resolve()), root, env)
        try:
            with closing(UnixWsClient(path)) as client:
                assert client.recv_json()["type"] == "welcome"
                for _ in range(12):
                    args = dict(cwd=temp, cols=80, rows=24, argv=["/bin/sh", "-c", "read x"])
                    assert client.call("terminal.create", args)["ok"]
                for _ in range(20):
                    assert client.call("ping")["ok"]
                return {"binary": str(binary),
                        "ping": measure_latency(client, proc.pid, "ping", 1500),
                        "terminal.list": measure_latency(client, proc.pid, "terminal.list", 240),
                        "output": measure_frames(client, temp)}
        finally:
            stop_daemon(proc)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path, nargs="+")
    parser.add_argument("--rounds", type=int, default=3)
    options = parser.parse_args()
    order = options.binaries
    for _ in range(options.rounds):
        for daemon in order:
            print(json.dumps(measure(daemon)), flush=True)
        order = order[1:] + order[:1]
