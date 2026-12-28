#!/usr/bin/env python3
"""End-to-end multi-process UDP cluster test for the Asio tribe_peer example.

Verifies:
1. Peer 2 joins Peer 1 over UDP.
2. Peer 1 is at maxPeers=1 with redirects enabled; Peer 3 contacts Peer 1, receives a
   ConnectResponseRedirect to Peer 2, and joins Peer 2 automatically.
3. Peer 3 exits without LeaveMessage (--no-leave), and Peer 2 detects the crash
   (Alive -> Suspected -> Dead -> removed).
4. Peer 2 exits gracefully with LeaveMessage, and Peer 1 marks Peer 2 Dead immediately.
"""
import re
import socket
import subprocess
import sys
import time


def pick_free_udp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <path-to-tribe_peer>", file=sys.stderr)
        return 2

    exe = sys.argv[1]
    p1 = pick_free_udp_port()
    p2 = pick_free_udp_port()
    p3 = pick_free_udp_port()

    # Peer 1: seed with maxPeers=1 and redirects enabled.
    proc1 = subprocess.Popen(
        [
            exe,
            "--id", "1",
            "--bind", f"127.0.0.1:{p1}",
            "--max-peers", "1",
            "--allow-redirect",
            "--promiscuous",
            "--interval-ms", "150",
            "--decay-rate", "1.5",
            "--ttl", "4",
            "--duration-ms", "4500",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )

    time.sleep(0.15)

    # Peer 2: joins Peer 1, has capacity for Peer 3, exits gracefully at 3.5s.
    proc2 = subprocess.Popen(
        [
            exe,
            "--id", "2",
            "--bind", f"127.0.0.1:{p2}",
            "--seed", f"127.0.0.1:{p1}",
            "--max-peers", "4",
            "--promiscuous",
            "--interval-ms", "150",
            "--decay-rate", "1.5",
            "--ttl", "4",
            "--duration-ms", "3500",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )

    time.sleep(0.45)

    # Peer 3: contacts Peer 1 (full -> redirected to Peer 2), joins Peer 2, crashes at 0.9s.
    proc3 = subprocess.Popen(
        [
            exe,
            "--id", "3",
            "--bind", f"127.0.0.1:{p3}",
            "--seed", f"127.0.0.1:{p1}",
            "--max-peers", "4",
            "--promiscuous",
            "--interval-ms", "150",
            "--decay-rate", "1.5",
            "--ttl", "4",
            "--duration-ms", "900",
            "--no-leave",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )

    out3, err3 = proc3.communicate(timeout=15)
    out2, err2 = proc2.communicate(timeout=15)
    out1, err1 = proc1.communicate(timeout=15)

    all_ok = True

    def check(cond: bool, desc: str) -> None:
        nonlocal all_ok
        if not cond:
            print(f"FAIL: {desc}", file=sys.stderr)
            all_ok = False

    check(proc1.returncode == 0, f"peer1 exited with {proc1.returncode}: {err1}")
    check(proc2.returncode == 0, f"peer2 exited with {proc2.returncode}: {err2}")
    check(proc3.returncode == 0, f"peer3 exited with {proc3.returncode}: {err3}")

    # 1. Peer 1 and Peer 2 joined each other.
    check("[MEMBER+] node=1 peer=2" in out1, "Peer 1 accepted Peer 2")
    check("[MEMBER+] node=2 peer=1" in out2, "Peer 2 joined Peer 1")

    # 2. Peer 3 received redirect from Peer 1 and joined Peer 2.
    check(re.search(r"\[REDIRECT\] node=3 .* alt='127\.0\.0\.1:" + str(p2) + r"'", out3) is not None,
          "Peer 3 received redirect from Peer 1 to Peer 2")
    check("[MEMBER+] node=3 peer=2" in out3, "Peer 3 joined Peer 2 after redirect")
    check("[MEMBER+] node=2 peer=3" in out2, "Peer 2 accepted redirected Peer 3")

    # 3. Peer 3 crashed without Leave -> Peer 2 detected Suspected and pruned it once Dead/expired.
    check("[STATE] node=2 peer=3 Alive->Suspected" in out2, "Peer 2 suspected crashed Peer 3")
    check("[MEMBER-] node=2 peer=3" in out2, "Peer 2 pronounced crashed Peer 3 dead and pruned it")

    # 4. Peer 2 left gracefully -> Peer 1 marked Peer 2 Dead.
    check("[LEAVE] node=2" in out2, "Peer 2 sent graceful Leave")
    check("[STATE] node=1 peer=2 Alive->Dead" in out1 or "[MEMBER-] node=1 peer=2" in out1,
          "Peer 1 marked gracefully departed Peer 2 dead")

    if not all_ok:
        print("--- peer1 stdout ---\n" + out1, file=sys.stderr)
        print("--- peer2 stdout ---\n" + out2, file=sys.stderr)
        print("--- peer3 stdout ---\n" + out3, file=sys.stderr)
        return 1

    print("PASS: 3-node Asio UDP cluster verified (join, redirect, crash detection, graceful leave)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
