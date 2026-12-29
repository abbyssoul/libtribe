# Plan: a cluster of 1,000,000 peers

**Status:** plan of 28 December 2026. Steps 1, 2 and 3 are done, see [Baseline](#baseline) and [Step 3](#3-an-overlay-that-heals-done). [Step 5](#5-a-driver-for-production) has begun. Steps 4, 6 and 7 are open.
[Views of 60% to 80% of the cluster](#large-views-on-real-computers) were tested on real computers: they showed a fault, which
is fixed, and limits.

**The goal** is a cluster of 1,000,000 nodes in total, with 100,000 on the way. A node never holds the whole cluster. It
holds a partial view, whose size is set by the memory it can spare. So the cost of a node must depend on the size of its
view and not on the size of the cluster. Every change below is checked against that rule.

One node that holds 100,000 peers itself is [not a goal](#not-a-goal).

## What was found

The engine was reviewed at `bfe021f` and run in two ways: real `tribe_peer` processes on one computer, and a simulator
with up to 1,000,000 engines that exchange real datagrams.

Four faults stopped a cluster long before its size mattered:

| Fault | What was seen | Cause |
| --- | --- | --- |
| Joining jams | 9 of 60 real peers joined, and 17 of 10,000 simulated ones | The first `maxPeers + 1` nodes fill each other's views. Redirects then only lead to each other |
| News of a death never ends | 17 nodes, one death: 220 s later it still filled all gossip | Nodes passed on `Dead` and `Left` for peers they do not hold, and started anew each time they heard it |
| A forged `Leave` is accepted | A packet with a wrong HMAC removed a healthy member | `SenderTrust` was not checked for `Leave`, nor for members' `Ping` and `Ack` |
| The driver spins | 100% of a core while a probe fails, 0.5 s with default settings | `nextDeadlineMs()` returned the time of the next probe, which cannot start before the current one ends |

What the design already does well: 100,000 and 1,000,000 simulated nodes had the same traffic for each node, and finding a
death did not take longer in a larger cluster.

## Steps

Each step ends with a measurement. A step that changes the numbers of the baseline says so there.

### 1. Fix the four faults (done)

- A full node with headroom configured **splits an edge**: it lets go of one neighbour, takes the newcomer, and tells both
  about each other. The new `Disconnect` message does the telling. See the [protocol](protocol.md#14-joining-a-full-node).
- Only nodes that hold a peer pass on that it died or left. The others only keep a tombstone.
- Datagrams without proof of membership are dropped before they reach the state machine.
- `nextDeadlineMs()` never returns a time at which nothing can be done.

### 2. A simulator that scales, in this repository (done)

`test/test_simulator.cpp` asks every node for its deadline at every event, so its work grows with the square of the
cluster. All later steps need a tool that does not. It is in `test/scale`:

- It keeps the next deadline of each node, and only asks nodes that did something.
- It runs in steps of 10 ms on all cores. The same seed gives the same result with any number of threads.
- Loss, delays that vary, partitions, churn, and limits of a node: datagrams per second and datagrams that wait.
- It reports nodes that joined, size of the largest component, degree, links to dead nodes and one-sided ones, time to find
  a death, false deaths, messages and bytes for each node, and the load of the busiest node.
- Small runs belong to `make test`. Larger ones are started by hand:

```shell
make simulator
build/Release/bin/tribe_sim --help
build/Release/bin/tribe_sim --nodes 100000 --seconds 90 --kill 0.01
```

**Done:** on a notebook (i7-1370P), 90 s of 100,000 nodes take 26 s and 0.8 GiB. 40 s of 1,000,000 nodes take 98 s and
7.8 GiB.

### 3. An overlay that heals (done)

- **Seeds age every probe round** (`TribeModel::ageSeeds()`), so fresh samples always displace stale candidates.
- **Seeds of dead or departed peers are forgotten** (`TribeModel::forgetSeedById()`) as soon as `Dead` or `Left` arrives,
  even for peers not in the active view.
- **Cyclon-style sample exchange:** steady-state `Ping`/`Ack` samples mix 1 active peer with passive-view seeds and swap
  sent passive slots in-place (`TribeModel::replaceSeed()`) upon `Ack`.
- **Prevent and repair [one-sided links](#why-links-are-one-sided):**
  - `advanceSeedJoins` counts the `ConnectRequest`s under way against `targetPeers` (`countRequestsUnderWay()`), so a node
    does not ask for more peers than it can take.
  - `handleConnectAck` answers an unusable `Ack` (local view filled while in flight) with `Disconnect`.
  - `splitEdgeFor` prefers releasing established peers (`lastHeardMs < nowMs`) to avoid `ConnectAck`/`Disconnect` races.
  - Direct member `Ping`s (non-empty sample) from authenticated non-members receive `Ack` + `Disconnect` without mutating
    the receiver's active view, healing links left by lost `Disconnect`s, reordered messages, or partitions.
- **Equal Jitter** (`[delay/2, delay]`) on seed retries, bootstrap backoff, and initial probe offset breaks synchronized
  retry waves while respecting configured delay ceilings.
- **Give suspects time to answer:**
  - Gossip-relayed `Suspect` rumors preserve the original `accuserId` instead of overwriting `from = self`, eliminating
    Dogpile echo amplification that previously collapsed suspicion timeouts from `T_max` to `T_min` on a single missed probe.
  - Newly suspected peers are probed out of turn, so healthy targets learn and refute early, while truly dead targets gather
    independent confirmations faster. The first version did that only for the last of several suspects, see
    [large views](#large-views-on-real-computers).
  - `computeSuspicionTimeoutMs()` scales with `LHM` so stretched probe rounds under loss do not expire healthy suspects.
- **Relays:** when `_relays.full()`, `handlePingRequest` answers with `Nack` instead of dropping silently.

**Done (measured with `tribe_sim`, default seed 42):**
- **100,000 nodes, `--kill 0.01` (`90 s`):** all 99,000 survivors stay in one component; `1-side%` dropped from **6.1% -> 0.00%**;
  dead links left after 30 s dropped from **17% -> 0.04%** (0.00% after 60 s); steady-state traffic stayed **2.00 msg/s, 230 B/s**.
- **100,000 nodes, 30% simultaneous kill (`120 s`):** all 70,000 survivors stay in one component, degree recovers to **13.61**, `1-side%` **0.03%**.
- **100,000 nodes, 30% partition for 60 s (`150 s`):** all 100,000 heal back into one component, degree **13.98**, `1-side%` heals from 14.10% -> **0.28%**.
- **100,000 nodes, 1%/min churn (`150 s`):** one component, degree **14.31**, `1-side%` **0.00%**, **0** false deaths, p50/p99 death detection **13.9 s / 35.9 s**.
- **5% datagram loss:** **0** false deaths in 10,000 nodes over 60 s (down from 191–224 in 30 s), and **1** in 100,000 nodes over 60 s (6M probes, `1-side%` **0.00%**).
- **One-sided links 60 s after joining (`10,000` nodes):** **0.00%** at 10 ms, **0.00%** at 50 ms, and **0.00%** at 10–100 ms.

#### Real-hardware homelab load test (Step 3, 3 physical hosts over LAN)

Measured with a sharded `epoll` multi-peer harness (one real non-blocking kernel UDP socket and `TribeEngine` per peer,
HMAC-SHA256 enabled, 4 cross-host bootstrap endpoints) across `carbon-ghost` (20 cores, `rmem_max` 212 KiB),
`tiny-core-srv.local` (8 cores, Docker), and `mighty-core-srv.local` (28 cores, Docker):

| Real peers (total) | Partial views (`carbon` / `tiny` / `mighty`) | Joined | RSS/host | Steady LAN traffic (total) | False deaths | What broke / limited scaling |
| --- | --- | --- | --- | --- | --- | --- |
| **1,000** | `16/12`, `8/6`, `24/18` | 1,000 / 1,000 (< 10 s) | 7–8 MB | ~2k pkt/s (~0.22 MB/s) | **0** | Nothing (`0` drops, `0` suspects) |
| **10,000** | `16/12`, `8/6`, `32/24` | 10,000 / 10,000 (< 15 s) | 27–37 MB | ~20k pkt/s (~2.0 MB/s) | **0** | Default `Solace::getSystemHeapMemoryManager()` 16 MiB cap (~2k–3.2k engines); fixed by passing an explicitly budgeted `MemoryManager`. After that: `0` drops, `0` suspects |
| **100,000** | `16/12` on all 3 hosts (20 s join) | 100,000 / 100,000 (< 25 s) | 262 MB | ~225k pkt/s (~22 MB/s; ~300k peak) | **0** | 1) **44,205 kernel `RcvbufErrors`** on `carbon-ghost` during join storm (2 bootstrap sockets with 212 KiB `rmem_max`). 2) **`nf_conntrack` saturated (`262,144/262,144`)** on both Docker servers (~20k outbound `sendto` `EPERM` drops/host) |
| **100,000** | `16/12`, `8/6`, `8/6` (20 s join, pre-filled conntrack) | 100,000 / 100,000 (< 25 s) | 228–262 MB | ~238k pkt/s (~22 MB/s; ~319k peak) | **0** | >205k combined kernel drops (`55.8k` `RcvbufErrors` + `149.8k` conntrack `EPERM`); triggered 1,127 suspicions & 492 self-refutations, still **0** false deaths |

Key takeaways confirmed on real hardware:
- **Step 4 (join storm offloading) & Step 5 (`SO_RCVBUF` + batched `recvmmsg`/`sendmmsg`) are the real next bottlenecks**
  at 100k+: bootstrap sockets dropped 44k–56k datagrams in the kernel receive buffer during a 20 s ramp.
- **Linux `nf_conntrack` is a silent killer for high-fanout UDP gossip on Docker/Kubernetes hosts:** 33k peers × 15 links
  exhausted `nf_conntrack_max = 262,144`, causing kernel `sendto` `EPERM` drops. Production deployments must exempt the
  gossip UDP port range with `iptables -t raw -j NOTRACK` (or raise `nf_conntrack_max`).
- **Default `ulimit -Sn = 1024`** on Ubuntu servers must be raised (`ulimit -n`) for multi-socket harnesses, and callers
  hosting thousands of engines in one process must supply a sized `Solace::MemoryManager`.

#### Why links are one-sided

A node holds a peer that does not hold it. Before step 3 nothing repaired that: a `Ping` from a stranger got a normal `Ack`.
It got much worse with the delay, and the baseline only has 10 ms. 10,000 nodes, nothing lost:

| Delay | 10 ms | 20 ms | 30 ms | 50 ms | 100 ms | 10 to 100 ms |
| --- | --- | --- | --- | --- | --- | --- |
| One-sided links | 4% | 28% | 38% | 37% | 40% | 57% |

The last thing that each side did about the other was recorded in a copy of the engine:

1. **The `Ack` finds a full table** (98% of the cases with 10 ms, nearly all with 50 ms). `B` adds `A` when it gets the
   `ConnectRequest`. When the `Ack` arrives, `A` has 16 peers already, ignores it, and does not tell `B`. Two things fill
   the table during that round trip:
   - `advanceSeedJoins` compares only the peers it has with `targetPeers`, not the requests under way. Each tick sends 3
     more until the first answers arrive.
   - Others ask `A` meanwhile. With 50 ms, a node whose `Ack` came too late had 1.6 peers when it asked, and 16 more joined
     it before the answer.
2. **The seed is gone** (2%): `A` dropped the seed while its request was under way, mostly to make room for another one, so
   it does not know the token of the `Ack`.
3. **`Disconnect` overtakes the `Ack`** (only when delays vary): `B` takes `A` and soon splits that edge. The `Disconnect`
   arrives first and is ignored, as `A` does not hold `B` yet. Then the `Ack` adds `B`. With 10 to 100 ms, one node was held
   by 2,151 others this way. The simulator draws each delay on its own, so real networks reorder less.
4. **Lost messages** add the rest: with 5% loss, about a third are lost answers and a fifth lost `Disconnect`s.

It matters because the load is not even: a few nodes are held by fewer than 4 others, and some by more than 40. A node that
nobody holds would not be missed when it dies. That was not seen with the current engine.

Three changes were tried in the copy, 10,000 nodes, one run each:

| One-sided links after 60 s | 10 ms | 50 ms | 10 to 100 ms | 10 ms, 5% loss |
| --- | --- | --- | --- | --- |
| Now | 4.4% | 37% | 57% | 8.5% |
| Refuse with `Disconnect` | 0% | 0% | 7% | not run |
| Repair through `Ping` | 0% | 37%, and never settles | 15% | 0.06% |
| Both, and count requests under way | 0% | 0% | 0% | 0.04% |

Repair alone is not enough: with 50 ms, nodes that lost a peer asked too many again, and traffic stayed at twice the normal.
Never refuse or repair without counting the requests under way: with random delays for retries as well, that became a storm
of more than 200 messages/s for each node. And `Disconnect` can not be encoded without `altAddress`: a node with no other
peer to offer has to send something else, such as the address of the receiver.
With all three, views are smaller, 13.1 instead of 15.1 peers with 50 ms, because all links now count on both sides.

The first version of step 3 did not count requests. It put off the seeds that did not fit into a tick, which prevents the
storm as well. Counting was added after a comparison with 10,000 nodes, one run each:

| | Without counting | With counting |
| --- | --- | --- |
| 300 ms delay: one-sided links after 20 s | 2.8% | 0.03% |
| 300 ms delay: bytes/s for a node in these 20 s | 586 | 449 |
| 10 to 100 ms: join messages/s for a node in the first 20 s | 2.23 | 1.15 |
| 10 to 100 ms, 0.2% of the nodes fail or return each second: one-sided links | 0.21% | 0.06% |
| 50 ms: peers in a view | 14.5 | 14.2 |

With 100,000 nodes, 0.00% of the links were one-sided 20 s after joining, with 10 ms and with 50 ms.

### 4. Entry points that survive a storm

With 1,000,000 nodes joining within 10 s through 4 bootstrap nodes, the busiest got 1,000,000 messages in 20 s, most of
them in the first 10. One `tribe_peer` answered 240,000 small pings/s without HMAC, so there is little room, and the
load grows with the cluster. apsiod showed what comes next: it accepted 163,857 connections, finished 11,513, and spent
most of its time on clients that had given up.

- Choose a random few of the bootstrap addresses, and not all of them.
- Send newcomers on: a bootstrap node should pass a join to a random node a few hops away, instead of taking part in each.
- Let nodes in by budget: a limit of joins per second, and an answer that says when to come back.
- Make `MaxBootstraps` (16) a setting, or accept a DNS name in the driver that gives a different few each time.

**Done when** no node takes more than 5,000 messages/s while 1,000,000 nodes join within a minute.

### 5. A driver for production

`examples/tribe_peer.cpp` is the reference, so its limits get copied:

- **Batches (done):** `recvmmsg` and `sendmmsg` move up to 64 datagrams with one system call on Linux. Other systems still
  use one call for each. Timers and signals get their turn after 4 batches. See `examples/datagramSocket.hpp`.
- **Buffers (done):** the driver asks for 4 MiB to receive and 1 MiB to send (`--receive-buffer`, `--send-buffer`), and
  warns if the system grants less to receive. It reports what the kernel dropped every 10 s, and all counters at the end.
  **Raise `net.core.rmem_max`**, or the kernel silently keeps 208 KiB, see [below](#what-buffers-and-batches-changed).
- **Sending never waits (done):** what does not fit into a full socket is dropped and counted.
- **Logging does not stop the protocol (done):** the driver logs through [liblogq](https://github.com/abbyssoul/liblogq),
  which apsiod uses too. A thread writes, and new lines are dropped while nobody reads. `verify_cluster.py` runs a peer
  whose log nobody reads: before, nobody could join it, and it never ended.
- **HMAC (done):** libsolace's `HmacSha256` keeps the prepared key, and `Sha256` uses the instructions of x86 and ARM
  processors that have them. See [below](#what-buffers-and-batches-changed).
- **Metrics:** members, seeds, rumours that wait, probes that failed, local health, and drops.
- **Output that does not fit is lost silently.** `StepOutput` holds 32 datagrams and 16 events. With more than 32 peers,
  `leave()` does not reach all of them, and the driver can miss `PeerDead`. Let the driver ask for the rest.

**Done when** a node takes 500,000 pings/s on one core, and a log that nobody reads changes nothing.

#### What buffers and batches changed

One `tribe_peer` on one core, pings with 8 rumours and no HMAC through the loopback device, sent by `tribe_flood`. All pings
of a burst are sent at once, in a virtual machine with 4 processors. One run each:

| Pings answered of a burst | 3,000 | 9,000 | 30,000 |
| --- | --- | --- | --- |
| Before | 18% | 15% | 5% |
| Batches, `net.core.rmem_max` at its default of 208 KiB | 27% | 22% | 6% |
| Batches, and a buffer of 4 MiB | 100% | 100% | 45% |

- **The buffer is what helps in a storm**, not the batches. The kernel counts about 960 bytes for a small datagram and
  2,300 for the largest, so 208 KiB hold 444 of the small ones and 185 of the largest.
- **Batches save 10% to 20% of the processor cycles** for a ping and its `Ack`: about 8,500 instead of 10,000 at 100,000
  pings/s. With HMAC it is about 4%. Entering the kernel was the smaller part: about two thirds of the cycles are spent on
  the way of each datagram through the kernel, and none of its functions takes more than 6%.
- **500,000 pings/s are not reached.** One core answered 440,000 to 470,000/s at best, against 360,000 to 390,000/s before,
  and 110,000 to 230,000/s with HMAC, before the change below. Apart from the kernel, decoding costs most now.
- **Faster HMAC takes a third off a signed ping** and its `Ack`: about 10,200 cycles instead of 15,700, of which HMAC takes
  1,500 instead of 7,500 (three runs at 100,000 pings/s). At full load, 404,000 instead of 247,000/s were answered in one
  pair of runs, and 232,000 instead of 142,000/s in another, with a slower clock.
- Do not make the buffer much larger: pings that wait for longer than `ackTimeoutMs` are answered for nothing. 4 MiB hold
  about 8,700 small datagrams, or some 20 ms of work.
- Compare cycles, not pings/s: the clock of a notebook changes with its temperature, and results differed by a factor of 2.

```shell
sudo sysctl -w net.core.rmem_max=4194304
make flood
build/Release/bin/tribe_peer --bind 127.0.0.1:5670
build/Release/bin/tribe_flood --target 127.0.0.1:5670 --burst 9000
build/Release/bin/tribe_flood --target 127.0.0.1:5670 --seconds 5
```

### 6. Version 2 of the wire format

These break compatibility, so they come together and once:

- **Wider node ids.** With random 32-bit ids, 1,000,000 nodes have about 116 pairs with the same id, and 100,000 have one.
  Two such nodes fight over one identity. Use 128 bits, or assign ids centrally and refuse duplicates.
- **Protection against replays.** A recorded datagram is valid for ever. Put the sender, a time and a counter into what is
  authenticated.
- **Limit jumps of the incarnation.** Any member can announce a peer with the highest possible `gen`, and that peer can
  never refute it.
- **Room for a hop count** in `ConnectRequest`, which step 4 needs.

### 7. Prove it

1. 1,000,000 simulated nodes: joining, 1% dying at once, churn, 1% loss.
2. 100,000 real peers on the computers of the home lab. Many peers in one process, each with its own socket.
3. 1,000,000 real peers if memory and ports allow it. A default engine takes 8 KiB, so the engines need 8 GiB. The sockets
   need more.

## Baseline

The version with the four faults fixed is what later steps are compared with. Default settings, 4 bootstrap nodes, all
nodes join within 10 s, delay 10 ms. Then 1% of the nodes die at once, after 30 s (after 20 s with 1,000,000). One run
each with `tribe_sim` and its default seed: `--nodes 100000 --seconds 90 --kill 0.01`.

| Simulated nodes | 10,000 | 100,000 | 1,000,000 |
| --- | --- | --- | --- |
| Joined, in one component | all | all | all |
| Peers in a view | 15.0 | 15.3 | 15.3 |
| Messages each second for a node, afterwards | 2.0 | 2.0 | 2.1 |
| Bytes each second for a node, with UDP and Ethernet headers | 231 | 230 | 243, news still under way |
| Busiest node while joining, average of the first 30 s | 380/s | 3,485/s | 50,262/s, of 20 s |
| Links to dead nodes left after 30 s | 22% (17% to 22% with 12 seeds) | 17% | 39% after 20 s |
| Links to dead nodes left after 60 s | none | none | not run |
| Links that only one side has, after joining | 4.4% | 6.1% | 6.6% |
| The same with a delay of 50 ms | 37% | 38% | not run |

| 10,000 nodes | Healthy peers declared dead in 30 s | Bytes/s for a node |
| --- | --- | --- |
| 0.02% of the nodes fail or return each second | none | 234 |
| 1% of the datagrams lost | none | 247 |
| 5% of the datagrams lost | 191 to 224 | 312 |

Real processes on one computer: 60 of 60 `tribe_peer` joined, with 6 to 8 peers each. A `Leave` with a wrong HMAC changed
nothing. A peer used less than 10 ms of processor time in the 8 s after another one was killed.

**What else it showed:** 10,000 nodes became one component again after 30% of them were cut off for 60 s. When each node
handles at most 5,000 datagrams a second and lets 1,000 wait, 100,000 nodes still all joined within 30 s, but 420,000
datagrams were dropped.

**An earlier simulator was too optimistic.** It delivered the datagrams of each 10 ms in the order of their senders, and
had 12% (100,000) and 24% (1,000,000) of the links to dead nodes left where the table has 17% and 39%. With that order,
this one gets 10% for 100,000. Datagrams do not arrive sorted, so here the order is random.

**What the simulator leaves out:** the time that a processor needs, and sockets measured in bytes: its queue counts
datagrams.

### Large views on real computers

`tribe_swarm` ran on 28 and 29 December 2026 on two Raspberry Pi 5 (4 cores, 8 GB), two servers (8 and 28 cores) and a
notebook that also had other work, all with 1 Gb/s. Every peer had its own socket, and every datagram was signed. One run
each, except where it says so. At one moment, 1%, 2% or 10% of the peers were killed.

| Peers | View (`maxPeers`/`targetPeers`) | All views filled | Healthy peers declared dead | Deaths found, median and p99 |
| --- | --- | --- | --- | --- |
| 1,000 | 16/12 | 5 s after the last start | 0 | 16 s, 39 s |
| 1,000 | 128/96 | 5 s | 0 | 23 s, 42 s |
| 1,000 | 800/600 | 5 s | 0 | 18 s, more than 50 s |
| 1,000, 10% die | 16/12 | 5 s | 0 | 20 s, 54 s |
| 1,000, 10% die | 800/600 | 5 s | 0 | 33 s to 45 s, more than 90 s: 1% of the links were still dead then |
| 10,000 | 16/12 | 5 s | 0 | 14 s, 35 s |
| 10,000, before the fix | 1,024/768 | 35 s, both Pis at full load | **46,218** and **1,959** in two runs | 42 s, more than 60 s |
| 10,000, after the fix | 1,024/768 | 45 s | **0** in three runs | 35 s, more than 40 s |
| 10,000 | 8,000/7,000 | **Never**: 2,468 peers on average after 275 s | Not known, see below | The run ended too early |
| 100,000 | 16/12 and 8/6 | 5 s | 0 | 13 s, 35 s |
| 100,000 | the same, and 2 peers that want 70,000 | 5 s, but the two hardly grew after 27,000 | **44,842**, all of them the two large peers | 14 s to 18 s, 42 s |
| 100,000 | the same, and 12 that want 70,000 | the 12 stopped at 14,000 to 19,000 | the large ones first, then others | not comparable, see below |

"Declared dead" counts each peer that did so. An engine reports 8 deaths in a step at most, so deaths found are too few.

**Small views are ready for 100,000.** No datagram was lost, a Pi with 20,000 peers used one core, and a peer took 8 KiB.
1,000 peers can hold 80% of each other as well. What breaks with more than that:

1. **A healthy suspect was not asked, or only once. Fixed.** Any overload that causes many suspicions started it, and one
   wrong death was enough for many: `Dead` is believed at once by all who hold the peer with that generation.
   - Only the last of several suspects was probed soon. The others waited for their turn: 14 s with 14 peers, but 15 minutes
     with 900, and their time runs out after 71 s at most. Now each new suspect is probed once out of turn.
   - That was not enough: two runs still had 2,305 and 18,113 false deaths. In a traced run, 414 wrong timeouts led to about
     11,700. All 414 suspects had been asked once within 5 s, during the overload, and never again, although the network was
     idle for the 11 s to 60 s that they had left. Now suspects that did not answer are pinged again, two with each probe.
   - After that, three runs lost 29,114, 18,882 and 10,189 datagrams in the join storm, and **nobody was declared dead
     wrongly**. In the simulator, small views find deaths as fast as before. At rest the traffic is the same. It is 2% higher
     after 1% die, and up to 25% while 30% are dead.
2. **Suspicions do not end soon. Cause found, open.** They went on for minutes after the storm, 600 to 1,100 each second in
   the cluster, see [why](#why-suspicions-go-on). They cost gossip, but no peers any more.
3. **The time for a datagram grows with the view.** 270 µs with 14,000 peers on a Pi and on the notebook, and 390 µs and 350 µs with
   27,000. A peer gets a ping from each of `n` peers every 12 s or so, so the load grows with the square:
   **one core is full at 27,000 to 29,000 peers**. 70,000 would need more than 6 cores, or tables with an index.
4. **A full core turns a large peer into a dead one.** The two large peers just kept up, until 1% of the cluster died. The
   rumours and probes about that filled their 4 MiB receive buffers, they lost up to 110,000 datagrams in 5 s, and the small
   peers declared them dead. They lost two thirds of their links to them, which the large ones did not know.
5. **A view needs as many places on the other side.** Links have two ends. With 10,000 peers that want 7,000, 35 million
   links have to be made, each with two searches through a view. Peers with large views also take the places of the small ones:
   12 of them took 15% of all small views, when each had only 15% of the cluster. With 70% it would be 8 of 12 places.
6. **Filling a view is slow.** A large peer found 230 new ones each second: 70,000 take 5 minutes. 4,096 seeds instead of 32
   changed little. An `Ack` brings 3 addresses, and most are known already once the view is large.
7. **A round of probes takes `n` seconds.** With 800 peers, one-sided links stay for up to 13 minutes, and a death that
   gossip did not bring is noticed as late. Only 32 rumours and 32 tombstones fit, which 100 deaths at once exceed.
8. **Connection tracking.** On a host with Docker, 81 peers with 8,000/7,000 filled 200,000 entries of `nf_conntrack` in 25 s.
   14,000 peers with 8/6 needed 170,000. `tribe_swarm` then stops itself, and counted the 162 peers of the two hosts
   as healthy ones that were declared dead. They caused 93% of the timeouts in a traced run, so the number of false deaths
   with 8,000/7,000 is not known. Some were real: healthy suspects did not answer in time while three hosts were at full load.

**So** a view of 60% to 80% works while it has some hundred peers. For the goal nothing of it is needed, as the plan already
says: views below 256. The first fault was important nevertheless, because a view of 128 already had it.

#### Why suspicions go on

Measured on 29 December 2026 with a traced copy, in the simulator and on the five computers. The engine was not changed.

- **All of them are old news.** After the storm, no suspicion began with a probe that failed: all came from rumors. Where the
  true generation of the suspect was known, 16,538 of 16,538 were about one that it had left already.
- **Refutations do not reach everybody.** The storm caused 4,000 to 5,000 of them, and up to 900 peers hold each suspect. In
  the simulator, 85% to 98% of the queued refutations were pushed out of the 32 places before they were sent often enough.
  40% to 50% of all links then had an old generation. It heals with a direct ping or `Ack`, and a round takes 15 minutes.
- **Each holder of an old generation starts the rumor anew.** It believes the rumor, and queues it as unsent, so that it goes
  out before all else. The next holder with an old generation does the same. Peers that know better stay silent.

One factor at a time was changed, with 1,200 nodes, 768/576, an overload while joining, and two seeds:

| Change | New suspicions/s after the storm | False deaths, without entry points |
| --- | --- | --- |
| None | 2,024 and 2,104 | 4,839 and 5,150 |
| 128 places in the queue instead of 32 | 1,287 and 1,098 | 1,067 and 1,062 |
| Who knows a newer generation answers with `Alive` | 1,199 and 1,281 | 56 and 225 |
| **A suspicion that was only heard is not passed on** | **112 and 86** | **0 and 0** |

The entry points could handle only as many datagrams as all others there, and were overloaded all the time. Without the news
of joins in the queue, fewer links were old, but there were more suspicions and false deaths, in one run with 2,000 nodes.

With 10,000 real peers and 1,024/768, two runs each: 1,069 and 595 new suspicions/s as it is, **25 and 3** when they are not
passed on, although one of these runs had the worst storm of the four. Nobody was declared dead wrongly in any of them.

**The proposal** is to pass on only what a peer has found itself: its own probe that failed, and deaths. The price was measured
with views of 16 and 128, with 5% of the nodes killed, with and without 5% loss, and with churn: the median time to find a
death changed by less than 1 s, in both directions, and the 99th percentile by 5 s at most. Old generations stay as common as
before, but hardly anybody hears a rumor that makes them matter.

#### HMAC on ARM

The tests of libsolace pass on the Raspberry Pi 5, and its instructions give the same hashes as the portable code.

| | Before | Now |
| --- | --- | --- |
| A block of SHA-256 on the Pi | 281 ns | 57 ns |
| HMAC of 60, 250 and 1,200 bytes on the Pi | 1,649, 2,500 and 6,433 ns | 239, 400 and 1,209 ns |
| The same on a server without the instructions | 1,434, 2,222 and 5,647 ns | 849, 1,512 and 5,062 ns |
| Signed pings/s that `tribe_peer` answers on one core of the Pi, three runs | 110,000 | 161,000 |
| The same without a signature | 181,000 | 181,000 |

For a ping and its `Ack`, HMAC took 3.6 µs of 9.2 µs before, and takes 0.7 µs of 6.3 µs now, at full load.

#### Testing on several computers

```shell
make swarm
build/Release/bin/tribe_swarm --help
build/Release/bin/tribe_swarm --bind 127.0.0.1:20000 --bootstraps 127.0.0.1:20000 --first-id 999 --peers 1000 --kill 0.01
```

- Start all computers at the same time with `--start-at`, and give each its own `--first-id`. The clocks have to be right.
  All agree on who dies, so false deaths are counted without asking anybody.
- Raise `ulimit -n` and `net.core.rmem_max`.
- **Docker and firewalls track each pair of ports.** `tribe_swarm` stops at 200,000 entries, before other services lose
  their connections. Entries stay for 2 minutes: wait before the next run. One run lost 28,000 peers because of that. In the
  run with 12 large peers, tracking also stopped 28,000 peers after 85 s, so only what came before counts.
- A computer with cable and Wi-Fi may answer through Wi-Fi, whatever address the socket has. One Pi did: 30,000 pings/s
  instead of 161,000. Use `--device`.
- Bind a peer that is measured to a core that does not handle the interrupts of the network card.

## Lessons from apsiod

| Lesson | Here |
| --- | --- |
| Memory of an idle client was the first limit, not speed | 8 KiB for each engine with default settings. Keep it below 10 |
| Work is wasted in a storm of newcomers | Step 4 |
| A log that nobody reads stops the server | Step 5 |
| Anything that searches all sessions breaks at 100,000 | Views are searched linearly. That is fine up to about 256 peers, see below |
| Lost packets look like slow or dead peers | Buffers and batches in step 5, measured with loss in step 7 |
| Our own test tools were the limit more than once | Watch the load generators, and check results that are far off |
| A small test hides what a large one shows | The 30 nodes of our test joined. 100 did not |

## Size of a view

A member takes 132 bytes. Time for one `Ping` with 8 rumours and 3 samples, and its `Ack`, on a notebook (i7-1370P):

| Peers in the view | 16 | 64 | 256 | 1,024 | 10,000 | 100,000 |
| --- | --- | --- | --- | --- | --- | --- |
| Engine | 0.5 µs | 0.7 µs | 1.1 µs | 4 µs | 52 µs | 1,780 µs |

- Up to 256 peers the linear search costs little. Index the tables only if larger views are wanted.
- **A larger view finds deaths later:** one peer is probed in each `probeIntervalMs`. With 256 peers and 1 s, a round takes
  more than 4 minutes. Shorten the interval when raising `maxPeers`.
- `targetPeers` has to be below `maxPeers`. Without headroom, a full node can only redirect, and the cluster can stop
  growing.

## Not a goal

A node that holds 100,000 peers itself would need indexed tables, a timer wheel, many probes at once, and one shard for
each core. That is another engine. Partial views exist so that nobody needs it.
