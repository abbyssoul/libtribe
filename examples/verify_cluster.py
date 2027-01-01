#!/usr/bin/env python3
"""End-to-end multi-process UDP cluster test for the Asio + libkvic + HMAC tribe_peer example.

Verifies:
1. Peer 1 loads its configuration via libkvic (.cfg file) with HMAC-SHA256 cluster authentication.
2. Peer 2 joins Peer 1 over authenticated UDP.
3. Peer 1 is at maxPeers=1 with redirects enabled; Peer 3 contacts Peer 1, receives a
   ConnectResponseRedirect to Peer 2, and joins Peer 2 automatically.
4. Peer 3 exits without LeaveMessage (--no-leave), and Peer 2 detects the crash via SWIM + Lifeguard
   (Alive -> Suspected -> Dead -> removed).
5. Peer 2 exits gracefully with LeaveMessage, and Peer 1 records PeerLeft + PeerRemoved immediately.
6. Peer 1 uses one system call for each datagram, the others batches. None of them loses datagrams.
7. A peer whose log nobody reads stays a healthy member, and still ends in time.
8. Peer 2 sends its metrics to a collector, which has the last ones when it ends. Peer 3 has a collector that takes
   connections but never answers: that changes nothing for its peers, and it still ends in time.
"""
import http.server
import json
import os
import re
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time


def pick_free_udp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Collector(http.server.ThreadingHTTPServer):
    """Takes metrics as a collector for OpenTelemetry does."""

    def __init__(self):
        super().__init__(("127.0.0.1", 0), CollectorHandler)
        self.requests = []
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def server_bind(self):
        # HTTPServer also looks for the name of this computer, which takes more than 30 s on macOS in CI.
        socketserver.TCPServer.server_bind(self)
        self.server_name, self.server_port = self.server_address[:2]

    @property
    def url(self) -> str:
        return f"http://127.0.0.1:{self.server_address[1]}"

    def numbers(self, index: int) -> dict:
        """All numbers of a request, such as numbers["peers", "died"]."""
        result = {}
        for metric in self.requests[index]["resourceMetrics"][0]["scopeMetrics"][0]["metrics"]:
            kind = next(kind for kind in ("sum", "gauge", "histogram") if kind in metric)
            for point in metric[kind]["dataPoints"]:
                labels = [label["value"]["stringValue"] for label in point["attributes"]]
                value = point.get("asInt", point.get("asDouble", point.get("count")))
                result[(metric["name"].removeprefix("tribe_peer."), *labels)] = float(value)
        return result


class CollectorHandler(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        self.server.requests.append(json.loads(body))
        self.send_response(200)
        self.end_headers()

    def log_message(self, *args):
        pass


def verify_unread_log(exe: str) -> list:
    """Run a peer whose stdout is a full pipe that nobody reads. @return What went wrong."""
    if os.name != "posix":
        return []
    reader, writer = os.pipe()
    os.set_blocking(writer, False)
    try:
        while True:
            os.write(writer, b"x" * 512)
    except BlockingIOError:
        os.set_blocking(writer, True)

    port = pick_free_udp_port()
    common = ["--max-peers", "4", "--target-peers", "3", "--probe-interval-ms", "150", "--ack-timeout-ms", "60"]
    unread = subprocess.Popen([exe, "--id", "1", "--bind", f"127.0.0.1:{port}", *common, "--duration-ms", "3000"],
                              stdout=writer, stderr=subprocess.DEVNULL)
    os.close(writer)
    try:
        time.sleep(0.2)
        other = subprocess.run([exe, "--id", "2", "--seed", f"127.0.0.1:{port}", *common, "--duration-ms", "2000"],
                               stdout=subprocess.PIPE, text=True, timeout=15, check=False)
        problems = []
        if "[MEMBER+] node=2 peer=1" not in other.stdout:
            problems.append("could not join a peer whose log nobody reads")
        if "peer=1 Alive->Suspected" in other.stdout:
            problems.append("a peer whose log nobody reads did not answer in time")
        try:
            # It runs for 3 s, and the log may take 2 s more.
            if unread.wait(timeout=10) != 0:
                problems.append(f"a peer whose log nobody reads exited with {unread.returncode}")
        except subprocess.TimeoutExpired:
            problems.append("a peer whose log nobody reads did not end")
        return problems
    finally:
        unread.kill()
        unread.wait()
        os.close(reader)


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <path-to-tribe_peer>", file=sys.stderr)
        return 2

    exe = sys.argv[1]
    p1 = pick_free_udp_port()
    p2 = pick_free_udp_port()
    p3 = pick_free_udp_port()
    secret = "tribe-ci-shared-secret"

    with tempfile.NamedTemporaryFile("w", suffix=".cfg", delete=False) as cfg_file:
        cfg_path = cfg_file.name
        cfg_file.write(
            f"; Peer 1 config loaded via libkvic\n"
            f"cluster-id: 7\n"
            f"node-id: 1\n"
            f"bind: 127.0.0.1:{p1}\n"
            f"cluster-secret: {secret}\n"
            f"max-peers: 1\n"
            f"target-peers: 1\n"
            f"probe-interval-ms: 150\n"
            f"ack-timeout-ms: 60\n"
            f"suspicion-mult: 2\n"
            f"suspicion-max-mult: 2\n"
            f"allow-redirect: true\n"
            f"promiscuous: true\n"
            f"duration-ms: 4800\n"
            f"batch-calls: false\n"
        )

    collector = Collector()
    silent = socket.create_server(("127.0.0.1", 0))

    try:
        # Peer 1: configured from libkvic .cfg file.
        proc1 = subprocess.Popen(
            [exe, "--config", cfg_path],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        time.sleep(0.15)

        # Peer 2: joins Peer 1, has capacity for Peer 3, exits gracefully at 3.8s.
        proc2 = subprocess.Popen(
            [
                exe,
                "--cluster-id", "7",
                "--id", "2",
                "--bind", f"127.0.0.1:{p2}",
                "--cluster-secret", secret,
                "--seed", f"127.0.0.1:{p1}",
                "--max-peers", "4",
                "--target-peers", "3",
                "--probe-interval-ms", "150",
                "--ack-timeout-ms", "60",
                "--duration-ms", "3800",
                "--stats-interval-ms", "500",
                "--telemetry", collector.url,
                "--telemetry-interval", "1",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        time.sleep(0.4)

        # Peer 3: contacts Peer 1 (full -> redirected to Peer 2), joins Peer 2, crashes at 0.8s.
        proc3 = subprocess.Popen(
            [
                exe,
                "--cluster-id", "7",
                "--id", "3",
                "--bind", f"127.0.0.1:{p3}",
                "--cluster-secret", secret,
                "--seed", f"127.0.0.1:{p1}",
                "--max-peers", "4",
                "--target-peers", "3",
                "--probe-interval-ms", "150",
                "--ack-timeout-ms", "60",
                "--duration-ms", "800",
                "--no-leave",
                "--telemetry", f"http://127.0.0.1:{silent.getsockname()[1]}",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        out3, err3 = proc3.communicate(timeout=15)
        out2, err2 = proc2.communicate(timeout=15)
        out1, err1 = proc1.communicate(timeout=15)
    finally:
        os.unlink(cfg_path)

    all_ok = True

    def check(cond: bool, desc: str) -> None:
        nonlocal all_ok
        if not cond:
            print(f"FAIL: {desc}", file=sys.stderr)
            all_ok = False

    check(proc1.returncode == 0, f"peer1 exited with {proc1.returncode}: {err1}")
    check(proc2.returncode == 0, f"peer2 exited with {proc2.returncode}: {err2}")
    check(proc3.returncode == 0, f"peer3 exited with {proc3.returncode}: {err3}")

    # 1. Peer 1 loaded libkvic config with HMAC auth and accepted Peer 2.
    check("cluster=7" in out1 and "auth=hmac-sha256" in out1, "Peer 1 loaded libkvic config & HMAC auth")
    check("[MEMBER+] node=1 peer=2" in out1, "Peer 1 accepted Peer 2")
    check("[MEMBER+] node=2 peer=1" in out2, "Peer 2 joined Peer 1")

    # 2. Peer 3 received redirect from Peer 1 and joined Peer 2.
    check(re.search(r"\[REDIRECT\] node=3 .* alt='127\.0\.0\.1:" + str(p2) + r"'", out3) is not None,
          "Peer 3 received redirect from Peer 1 to Peer 2")
    check("[MEMBER+] node=3 peer=2" in out3, "Peer 3 joined Peer 2 after redirect")
    check("[MEMBER+] node=2 peer=3" in out2, "Peer 2 accepted redirected Peer 3")

    # 3. Peer 3 crashed without Leave -> Peer 2 suspected, declared Dead, and removed it.
    check("[STATE] node=2 peer=3 Alive->Suspected" in out2, "Peer 2 suspected crashed Peer 3")
    check("[STATE] node=2 peer=3 Suspected->Dead" in out2, "Peer 2 pronounced crashed Peer 3 dead")
    check("[MEMBER-] node=2 peer=3" in out2, "Peer 2 removed crashed Peer 3")

    # 4. Peer 2 left gracefully -> Peer 1 marked Peer 2 Left and removed it immediately.
    check("[LEAVE] node=2" in out2, "Peer 2 sent graceful Leave")
    check("[STATE] node=1 peer=2 Alive->Left" in out1, "Peer 1 received graceful Leave from Peer 2")
    check("[MEMBER-] node=1 peer=2" in out1, "Peer 1 removed gracefully departed Peer 2")

    # 5. Batched and single system calls work together, and nothing was lost.
    for name, out in (("Peer 1", out1), ("Peer 2", out2), ("Peer 3", out3)):
        net = re.search(r"\[NET\] .* received=(\d+) .* kernelDrops=(\w+) sent=(\d+) .* sendErrors=(\d+)", out)
        check(net is not None and int(net[1]) > 0 and int(net[3]) > 0, f"{name} reported its traffic")
        check(net is not None and net[2] in ("0", "unknown") and net[4] == "0", f"{name} lost no datagrams")

    # 6. The metrics tell the same story, also while the peer runs.
    reports = [dict(re.findall(r"(\w+)=(\d+)", line)) for line in out2.splitlines() if "[STATS]" in line]
    check(len(reports) >= 5, f"Peer 2 reported its metrics now and then, {len(reports)} times")
    if reports:
        last = {name: int(value) for name, value in reports[-1].items()}
        check(max(int(r["members"]) for r in reports) == 2, "Peer 2 counted both peers")
        check(last["joined"] == 2 and last["suspected"] >= 1 and last["died"] == 1, f"Peer 2 counted a death: {last}")
        check(last["probesFailed"] >= 1 and last["probes"] >= last["probesUnanswered"] >= last["probesFailed"],
              f"Peer 2 counted its probes: {last}")
        check(last["notSigned"] == 0 and last["wrongSignature"] == 0 and last["wrongTime"] == 0 and last["misdirected"] == 0 and last["fromFuture"] == 0 and last["undecodable"] == 0 and last["outputLost"] == 0,
              f"Peer 2 understood all, and lost nothing: {last}")

    # 7. The collector got the same numbers.
    check(len(collector.requests) >= 3, f"Peer 2 sent its metrics now and then, {len(collector.requests)} times")
    if collector.requests and reports:
        sent = collector.numbers(-1)
        same = {("peers", "joined"): "joined", ("peers", "died"): "died", ("probes",): "probes",
                ("probes.failed",): "probesFailed", ("members",): "members"}
        for name, logged in same.items():
            check(sent.get(name) == last[logged], f"Peer 2 sent {name}={sent.get(name)}, and logged {last[logged]}")
        check(sent["datagrams", "send"] > 0 and sent["loop.delay",] >= 2 and sent["loop.stalled",] < 1,
              f"Peer 2 answered its exporter: {sent}")
    check("it does not answer" in out3, "Peer 3 noticed that its collector is silent")

    # 8. Settings that would have no effect are refused.
    for args in (["--telemetry", "http://192.0.2.1"], ["--telemetry-interval", "5"],
                 ["--telemetry", "http://127.0.0.1", "--telemetry-interval", "3601"]):
        refused = subprocess.run([exe, *args, "--duration-ms", "1"], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                 text=True, timeout=15, check=False)
        check(refused.returncode != 0 and "Invalid --telemetry" in refused.stderr, f"{args} is refused")

    # 9. Nobody reads the log of a peer.
    for problem in verify_unread_log(exe):
        check(False, problem)

    if not all_ok:
        print("--- peer1 stdout ---\n" + out1, file=sys.stderr)
        print("--- peer2 stdout ---\n" + out2, file=sys.stderr)
        print("--- peer3 stdout ---\n" + out3, file=sys.stderr)
        return 1

    print("PASS: 3-node Asio + libkvic + HMAC-SHA256 SWIM cluster verified")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
