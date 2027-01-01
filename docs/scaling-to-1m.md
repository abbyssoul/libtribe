# Plan: a cluster of 1,000,000 peers

**Status:** plan of 28 December 2026. Steps 1, 2 and 3 are done, see [Baseline](#baseline) and [Step 3](#3-an-overlay-that-heals-done). [Step 4](#4-entry-points-that-survive-a-storm-done) is done. So is [step 5](#5-a-driver-for-production), but for 500,000
pings/s on one core. Steps 6 and 7 are open. `make scale-gates` checks that none of it gets lost, see [Gates](#gates).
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

### 4. Entry points that survive a storm (done)

With 1,000,000 nodes joining within 10 s through 4 bootstrap nodes, the busiest got 1,000,000 messages in 20 s, most of
them in the first 10. One `tribe_peer` answered 240,000 small pings/s without HMAC, so there is little room, and the
load grows with the cluster. apsiod showed what comes next: it accepted 163,857 connections, finished 11,513, and spent
most of its time on clients that had given up.

- **Newcomers ask one entry point at a time**, in random order, and all of them only while the cluster is young.
- **A full node takes in at most `maxSplitsPerSecond` (50) newcomers**, and sends the others on to a random peer.
- **Every node checks** about every 7 minutes that it is still in the cluster, with one small ping to an entry point.
- `maxBootstraps` is a setting. How it works is in the [protocol](protocol.md#15-entry-points).

**Done:** 1,000,000 simulated nodes joined within a minute, and the busiest node got 4,928 messages/s. The goal was 5,000.
All were in one cluster 5 s later. There is little room left with 4 entry points: with more nodes, or a shorter time, use
more of them. See [what was measured](#the-join-storm-at-the-entry-points).

Not built: an answer that says when to come back. It needs a new field, so it belongs to [version 2](#6-version-2-of-the-wire-format).
Newcomers without an answer wait longer each time already.

**The storm among the peers themselves**, which large views cause when they fill, needed three changes, see
[what they brought](#the-join-storm-of-large-views):

- Members are found by id and by address with an index, and the next suspicion that ends is known without a search.
- A node has at most `maxJoinsUnderWay` (4) requests that wait for an answer.
- A seed whose answer is due is not replaced by a fresher one.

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
- **Metrics (done):** `TribeEngine::stats()` tells of members, seeds, rumours that wait, probes that failed, local health and
  more, see [the protocol](protocol.md#61-metrics). The driver logs them every 10 s (`--stats-interval-ms`) as `name=value`,
  with what the socket lost. It can also send them to a collector as OTLP, through
  [libmetriq](https://github.com/abbyssoul/libmetriq), which apsiod uses too.
- **Output that does not fit waits for the next step (done).** Before, it was lost silently: when 100 peers died at once, the
  driver heard of 52, and `leave()` told 32 of 100. Now the engine stops when a step is full, and its next deadline is due
  at once. It keeps no list of what is left, so this takes no memory. The fuzzer checks that nothing is lost.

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

These break compatibility, so they come together and once. There is an agreed
[proposal](proposals/wire-version-2.md). It is built, and only the proof on
real computers is missing:

- **Wider node ids.** With random 32-bit ids, 1,000,000 nodes have about 116 pairs with the same id, and 100,000 have one.
  Two such nodes fight over one identity. Use 128 bits, or assign ids centrally and refuse duplicates.
- **Protection against replays (done).** A recorded datagram was valid for ever. It tells its receiver and its time now.
- **Limit jumps of the incarnation (done).** Any member could announce a peer with the highest possible `gen`. The peer's own
  one then wrapped to 0, and its holders turned it away for 30 s.
- **An answer that says when to come back.** A hop count is not needed: step 4 was done without.

### 7. Prove it

1. 1,000,000 simulated nodes: joining, 1% dying at once, churn, 1% loss.
   [Done](proposals/wire-version-2.md#step-6-first-half-a-million-simulated-nodes) with version 2 of the format.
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
| The same with [version 2](proposals/wire-version-2.md#after-step-1) of the format | 408 | not run | not run |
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

### Gates

```shell
make scale-gates
```

It runs the simulator for about two minutes and ends with an error if a limit is missed: growth from 1,000 to 100,000 nodes, more
joins than the nodes can handle, and recovery after that, 5% loss, 10% that die, 30% cut off, churn, clocks that differ,
somebody who records half of all messages and sends them again, and a [slow computer](#one-slow-computer) with 40% of the
nodes. Each with three seeds. Run it after each change of joining, probing or gossip. It is the first use of the
[test stages](https://github.com/abbyssoul/libsolace/blob/master/docs/million-clients.md#how-to-test) for all our services.

**With too many joins, the cluster does as much as it can, and not less.** 1 January 2027, 4 entry points, nodes that handle 40
datagrams a second and let 30 wait, medians of 3 seeds:

| Joins/s that start | 83 | 167 | 333 | 667 | 1,333 |
| --- | --- | --- | --- | --- | --- |
| Joins/s done, of 160 possible | 83 | 138 | 153 | 157 | 158 |

**But not if datagrams wait for longer than `seedRetryMs`** (2 s). Then all that is answered was asked again already. Nodes that
handle 10 datagrams a second, so 40 joins/s are possible:

| Datagrams that can wait | Joins/s done when 40 start | 320 start |
| --- | --- | --- |
| 4 (0.4 s) | 22 | 38 |
| 8 (0.8 s) | 20 | 38 |
| 15 (1.5 s) | 19 | 31 |
| 30 (3 s) | 10 | **14** |

A very short queue has a price too: with 320 joins/s, 42 healthy peers per 1,000 joined were declared dead with 4 places, 16 with 8 and
5 with 15. The driver's buffer of 4 MiB holds some 20 ms of work on a fast core. It holds seconds where a datagram takes long,
such as 270 µs with a very large view. The engine can not see how long a datagram has waited, and nothing was changed for this.

### The join storm at the entry points

This table is from the simulator, with 4 entry points and default settings. 100,000 nodes in 6 s bring as many newcomers
each second as 1,000,000 in a minute. "Busiest" is the node that gets the most messages.

| Nodes, joining within | | Before | Now |
| --- | --- | --- | --- |
| 100,000, 6 s | busiest, messages/s | 17,220 | 4,471 |
| 1,000,000, 60 s | busiest, messages/s | | 4,928 (4,907 with version 2) |
| 1,000,000, 60 s | busiest after joining, messages/s | | 340 |
| 100,000, 6 s, a node handles 5,000/s | lost datagrams | 797,000 | 0 |
| 100,000, 1 s, a node handles 5,000/s | lost datagrams | 1,239,000 | 116,000 |
| 100,000, 1 s, a node handles 5,000/s | joined after 10 s | 99,770 | 99,999 |

The 340 messages/s are the checks: they grow with the cluster, and get fewer with a longer `bootstrapCheckMs` or more entry
points.

**On real computers, too.** 100,000 real peers on the [five computers](#large-views-on-real-computers), 29 December 2026: two
entry points on the notebook, and one on each Pi, with buffers of 4 MiB. Values are for the busiest entry point.

| All start within | Joins/s | Messages/s in | Messages/s out | Mbit/s | Cores |
| --- | --- | --- | --- | --- | --- |
| 30 s | 3,300 | before 3,500, now 1,100 | 7,000, 1,000 | 7, 1 | 0.12, 0.05 |
| 10 s | 10,000 | before 10,200, now 3,000 | 20,400, 2,900 | 21, 4 | 0.37, 0.10 |
| 6 s, two runs | 16,700 | before 16,900, now 5,000 | 33,700, 4,700 | 35, 6 | 0.52, 0.11 |

- **No datagram was lost in any run, with both engines**, and all had joined 1 s to 3 s after the last one started. One core
  handles more than the 5,000 messages/s that the simulator was told. So the entry points have room to spare now, but
  were not the limit in this test before, with 4 MiB buffers.
- One of the four entry points got few requests with the engine before. The reason was not looked for.
- The whole cluster exchanged about 600,000 messages/s at the peak, with both engines.

What it costs:

- After 10% of 10,000 nodes died at once, 2.6% of the links led to dead nodes 30 s later, and 1.4% before (12 runs each).
  On real computers it was more: the [median](#why-deaths-are-found-late) went from 14 s to 17 s. Holders tell each other
  directly since then, and it is 7 s.
  The last ones are found as early as before. Peers of a node know each other less often now, 10% of them and not 17%,
  because newcomers are sent to random nodes. News of a death only goes from peer to peer. With 100,000 nodes, it is 1.6%
  and 1.1%.
- Views of 4 peers or fewer: 7 of 800 clusters of 16 and 30 nodes were in two parts at first, and none before. After 20
  minutes, all of them were whole. With views of 6 and more, none of 1,200 was in parts.

What did not work:

- **One entry point and no exception for young clusters:** with a limit of 10 newcomers, 100,000 nodes ended in two clusters.
- **One of eight newcomers asks a second entry point:** 1 of 200 clusters of 30 nodes stayed in two parts.
- **A limit of 2 or 10 newcomers:** joining took longer. 50 was as fast as no limit, with half of the messages sent.
- **To join an entry point again as the check:** it replaces its peers within seconds in a storm, so the link did not last.
- **Entry points that keep in touch with each other:** no difference.

With 5% loss, 17,000 nodes that joined within 1 s left groups of 13 to 32 nodes that only knew each other. 3 of 40 clusters
still have such a group at first. The checks found all of them within 8 minutes.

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

"Declared dead" counts each peer that did so. An engine reported 8 deaths in a step at most then, so deaths found are too few.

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
2. **Suspicions did not end soon. Fixed.** They went on for minutes after the storm, 600 to 1,100 each second in the
   cluster, see [why](#why-suspicions-go-on).
3. **The time for a datagram grows with the view.** 270 µs with 14,000 peers on a Pi and on the notebook, and 390 µs and 350 µs with
   27,000. A peer gets a ping from each of `n` peers every 12 s or so, so the load grows with the square:
   **one core is full at 27,000 to 29,000 peers**. 70,000 would need more than 6 cores, or tables with an index. They have
   one now, see [the size of a view](#size-of-a-view), but this was not measured again.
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

Measured on 29 December 2026 with a traced copy, in the simulator and on the five computers. The engine was not changed
for that.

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

#### After the fix

Since then, a peer passes on only a suspicion that its own probe found, and who knows a newer generation of a suspect answers
with `Alive`. On 29 December 2026, the same five computers ran it. All of them used Ethernet, and 1% of the peers were killed
(5% of 1,000). "Before" is the engine without these two changes. One run each, and three of the new engine with 1,024/768.

| Peers | View | Suspicions/s, 20 s before the kill: before, now | False deaths: before, now | Deaths found, median: before, now | Traffic of a peer now |
| --- | --- | --- | --- | --- | --- |
| 1,000 | 128/96 | 0, 0 | 0, 0 | 27 s, 28 s | 7 kbit/s |
| 1,000 | 800/600 | 0, 0 | 0, 0 | 29 s, 28 s | 8 kbit/s |
| 10,000 | 16/12 | 0, 0 | 0, 0 | 14 s, 13 s | 3 kbit/s |
| 10,000 | 128/96 | 0, 0 | 0, 0 | 44 s, 45 s | 5 kbit/s |
| 10,000 | 256/192 | -, 0 | -, 0 | -, 49 s | 7 kbit/s |
| 10,000 | 512/384 | 14, 9 | 0, 0 | 47 s, 50 s | 8 kbit/s |
| 10,000 | 1,024/768 | 566, **5 to 8** | 0, 0 | 42 s, 46 s to 48 s | 9 kbit/s |
| 10,000 | 2,048/1,536 | 500, **10** | 36,564, **13** | 44 s, 50 s | 10 kbit/s, 12 before |
| 10,000 | 256 on the Pis, 1,024 on the notebook, 16 on the servers | -, 0 | -, 0 | -, 35 s | 8 kbit/s |

- Deaths were watched for 70 s, so later ones are missing in the medians.
- **The price** is 2 s to 6 s in the median with views of 512 and more, as fewer peers confirm a suspicion. With up to 128 there
  is none. After 70 s about as many deaths were found as before.
- **Large views are slow to find deaths, with both engines.** With 10,000 peers and 128/96, 44% of the links to dead peers were
  left after 70 s, and none with 16/12. A peer looks at each other one only every `n` seconds. A rumor hardly
  helps, see [why](#why-deaths-are-found-late): it goes to a few peers, and with 128 of 10,000 only one in 85 of them holds the dead one. So `Dead` and `Suspect` reach those
  who need them only when the view is small and its peers know each other, or when it is a large part of the cluster.
- A view of 2,048 took 150 s to fill, with both Pis at full load, and lost 104,000 datagrams. The 13 false deaths are from then.

#### Why deaths are found late

Measured on 29 December 2026 on the five computers: 10,000 peers, 1% killed 40 s after the start (70 s with 1,024/768).
`tribe_swarm --list-deaths` tells how each holder of a dead peer found out.

| View | Engine | First suspicion | First declared dead | Median of all holders | Holders told by a rumor |
| --- | --- | --- | --- | --- | --- |
| 16/12 | without the limit for newcomers, two runs | 2 s | 9 s | 14 s | 42% to 44% |
| 16/12 | with it, two runs | 2 s | 11 s | 17 s and 18 s | 25% to 27% |
| 128/96 | with it | 2 s | 22 s | 63 s | 21% |
| 1,024/768 | with it | 2 s | 22 s | 46 s | 75% |

**A dead peer is suspected after 2 s in any view. All the time is lost after that**, for two reasons:

- **A suspicion waits for others to confirm it, who do not know of it.** With one confirmation, mostly the holder's own second
  probe, it takes 28 s with 128 peers. With three, it would be 8 s.
- **`Dead` does not reach the other holders.** Nobody knows who else holds a peer. Gossip goes to the own peers, and few of
  them hold it. So most holders have to find it themselves, when its turn comes in their round of probes. In small views
  peers often know each other, which helps. Sending newcomers to random peers made that rarer.

**Done: holders tell each other.** The samples in `Ping` and `Ack` name some of the sender's own peers, which are other holders of
the sender. Each peer remembers four of these for each of its peers, and tells them directly when it suspects or declares that
peer dead, see [the protocol](protocol.md#36-infection-style-gossip-and-cyclon-peer-sampling). The same computers, 1% killed:

| Peers | View | Killed after | Median: before, now | 90% found: before, now | Never found in the time watched |
| --- | --- | --- | --- | --- | --- |
| 10,000 | 16/12 | 40 s | 18 s, **7 s** in two runs each | 30 s, 9 s | 0%, 0% |
| 100,000 | 16/12 and 8/6 | 50 s | 15 s, **7 s** | 27 s, 9 s | 0%, 0% |
| 10,000 | 128/96 | 150 s | 62 s, **13 s** in two runs | more than 80 s, 20 s | 35%, 4% |
| 10,000 | 1,024/768 | 70 s | 46 s, **21 s to 24 s** in three runs | 64 s, 38 s to 42 s | 3%, 2% |
| 10,000 | 2,048/1,536 | 100 s | 37 s in two runs, **19 s to 20 s** in three | 49 s, 27 s to 33 s | 0.4%, 0.1% |

- Nobody was declared dead wrongly in any run, also not with 2,048/1,536, where the Pis lost 6,000 to 38,000 datagrams while
  the views filled (11,000 to 17,000 before). At rest the traffic is the same. In the 30 s after the deaths it is up to 5%
  higher with views up to 128, and 5% to 30% with larger ones, as hundreds of holders tell each other.
- **Holders are learned when joining**, as `ConnectResponseAck` names some peers of the one that sends it. From probes alone it
  takes a whole round, 2 minutes with 128 peers and 17 with 1,024, and the median was 43 s and 38 s with the two large views.
  This way only the side that asked learns, so half of the holders still depend on probes. Four minutes after joining, 0.02%
  of the links led to dead nodes 30 s after the deaths in the simulator, and 0.12% without this (5,000 nodes, 1,024/768).
- Two ways for the other half were tried and left out. The news of who took in whom names holders too, but one in ten nodes
  can use it with 10,000 nodes, and it changed nothing. Two to four more pings a second did help, but doubled or tripled the
  traffic at rest until all was learned.
- It takes memory: 88 bytes for each peer in a view.

**The first version was dangerous, and no run on real computers showed it.** False deaths in the simulator, 10,000 nodes with 20%
loss, and 5,000 nodes that handle 8 datagrams a second:

| Engine | 20% loss | Overload |
| --- | --- | --- |
| Before | 0 | 924 |
| All holders are told, and believe it | 108 | 6,415 |
| The same, but nodes that are slow themselves tell nobody, and doubtful deaths are checked | **0** | **857** |

- Mistakes spread as fast as real deaths. So a node whose local health is bad only gossips, and who heard from the peer shortly
  before, or is slow itself, asks the peer before believing that it is dead. That costs real deaths no time in a healthy cluster.
- Knowing holders sooner brought the problem back: with 1,000 nodes that handle 40 datagrams a second and join with 256/192,
  70 to 108 false deaths and not 13 to 21, all while the views filled. So a node also tells nobody until its view was full once,
  and the time for which deaths are doubted grows with the view, from 4 s to 12 s with 1,024 peers. Now it is 7 to 35 among
  240,000 links, 4 to 10 before holders told each other. Neither rule costs real deaths any time.
- In one of the overloads that were tried it is still worse: 2,000 nodes that join while each handles 12 datagrams a second had
  31 to 119 false deaths with five seeds, and 8 to 32 before. That cluster does not work with either engine: 1,100 to 1,700
  of the nodes find together.
- The price: after 30% of 10,000 nodes died at once, many are slow, and 13% of the links still led to dead nodes 30 s later. It
  was 21% before, and 0.6% with the dangerous version.

#### The join storm of large views

A link needs a `ConnectRequest` and its answer, so 2 datagrams. While views of 768 filled in the simulator, with nodes that
handle few datagrams a second, it took 5.9: half of the answers were ignored, because the seed that was asked had been
replaced meanwhile, and 43% of the requests were repeats. A limit of requests, and keeping the seeds that were asked, brought
2.3 there.

**On the real computers, these two changes alone made it worse:** three runs with 1,024/768 lost 157,000 to 252,000
datagrams, where the engine before lost 2,000 to 37,000, and declared 1 to 95 healthy peers dead. The simulator gives each
node a number of datagrams that it can handle, but does not count what each one costs. In a profile, half of the processor
time went into walks through all members, several for each datagram. Who falls behind collects suspects and repeats, which cost more time again, and stays behind.

So the index came first. Then the two changes help as well. 10,000 peers on the five computers, 29 December 2026:

| View | Engine | Runs | Datagrams lost | All views filled | Datagrams for a link | Suspicions | False deaths |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1,024/768 | before | 4 | 2,231 to 37,054 | 35 s to 40 s | 3.4 to 3.5 | 10,153 to 14,109 | 0 |
| 1,024/768 | index only | 2 | 46,292 and 103,484 | 25 s | 3.6 | 4,826 and 7,899 | 0 |
| 1,024/768 | index and kept seeds | 1 | 166,064 | 20 s | 3.1 | 9,357 | 0 |
| 1,024/768 | index and limit | 1 | 31,081 | 25 s | 3.6 | 2,961 | 0 |
| 1,024/768 | **all three** | 3 | **61 to 492** | **20 s** | 3.0 | **4 to 41** | 0 |
| 2,048/1,536 | before | 1 | 104,066 | 120 s | 3.2 | 155,310 | 13 |
| 2,048/1,536 | index only | 1 | 125,083 | 35 s | 3.3 | 12,680 | 0 |
| 2,048/1,536 | **all three** | 2 | **28,295 and 31,557** | **35 s to 40 s** | 2.6 | 716 and 2,339 | 0 |
| 4,096/3,072 | all three | 1 | 37,367 | 60 s | 2.3 | 2,257 | 0 |
| 512/384 | before, all three | 1 each | 5,946, **0** | 20 s, 15 s | 4.0, 3.3 | 5,398, 0 | 0 |
| 128/96 | before, all three | 1 each | 0, 0 | 15 s, 15 s | 4.7, 3.6 | 0, 0 | 0 |
| 16/12 | before, all three | 1 each | 0, 0 | 15 s, 15 s | 4.0, 4.0 | 0, 0 | 0 |

- All peers start within the first 10 s, and that time is part of "filled": 95% of the final size.
- The index alone does not save datagrams. The peers are faster, so the storm is shorter and stronger.
- From 2,048 on, both Pis are at full load while views fill, and lose datagrams still. Most of the time is now spent in the
  network code of the kernel.
- 4,096/3,072 never filled with the limit and the kept seeds but without the index: 2,197 peers on average after 260 s.
- On a slow network, 100 ms to 150 ms one way, the limit costs time: 18 s instead of 12 s to fill views of 768 in the
  simulator. Raise `maxJoinsUnderWay` there: 8 took 14 s.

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
- Look at the exit codes, and build everything anew after a change of a header. An object file with an old layout of `Peer`
  crashed one of five computers, and the results of the others still looked plausible.
- **Docker and firewalls track each pair of ports.** `tribe_swarm` stops at 200,000 entries, before other services lose
  their connections. Entries stay for 2 minutes: wait before the next run. One run lost 28,000 peers because of that. In the
  run with 12 large peers, tracking also stopped 28,000 peers after 85 s, so only what came before counts.
- A computer with cable and Wi-Fi may answer through Wi-Fi, whatever address the socket has. One Pi did: 30,000 pings/s
  instead of 161,000. Use `--device`.
- Bind a peer that is measured to a core that does not handle the interrupts of the network card.

#### One slow computer

On 1 January 2027 a build on one of five computers, which ran 40% of 100,000 peers, started a storm of suspicions in the
[run of version 2](proposals/wire-version-2.md#what-the-first-runs-showed). `tribe_sim` can do that now: `--shared 0.4` puts 40%
of the nodes on one computer, which handles `--shared-rate` datagrams each second for each of them, and `--slow-rate` while it is
slow. What it can not handle waits for `--shared-wait-ms` at most, and then is lost.

**The storm does not always end, and that is a fault of the engine.** With 10,000 nodes, of which each receives 2 and sends 2
each second at rest, and a computer that handles 3 for 20 s, and waits of up to 0.5 s:

| Datagrams/s it handles for a node afterwards | Messages of a node, 90 s after it is fast again | |
| --- | --- | --- |
| 9 or more, 2.3 times what it needs at rest | 2.0/s, as before | ends within 30 s |
| 8, twice what it needs | **4.7/s** | **never ends**: the same after 9 minutes, and if it was slow for only 3 s |
| 6 or 5 | 4.0/s, 3.7/s | starts without being slow, while all join |

With waits of 0.05 s to 0.2 s it ends with 8, so the time in queues matters as much as the capacity. Nobody knows
which of these is closest to the real notebook.

**Helpers feed it.** Half of the probes get no answer within 0.5 s, and each of them asks 3 helpers. So 2 messages become up to
14, just when a computer can not handle what it has. In the storm two thirds of all messages are for helpers.

**What ends it. Built on 1 January 2027.** To ask a helper is a request now that it may ignore, and nobody asks when it is known
to be useless, see [Helpers are asked, not told](protocol.md#helpers-are-asked-not-told):

1. **A late answer shows that no helper was needed.** The peer was slow, not gone, and its answer was not lost. So a node has 3
   asks. A direct answer that comes after its time, while helpers are at work, costs 3. One in time gives back 0.1, and so does
   an answer that only a helper could bring. Lost answers never come, so a bad network costs nothing.
2. **Who has no asks left waits** for the late answer as long as helpers would take, and only then suspects the peer.
3. **A helper ignores a request that is older than 250 ms, and says nothing.** With a `Nack` for each, the storm went on in two of
   four cases: an overloaded computer has no time to refuse either. Clocks may differ by 15 s, so the age is the difference between
   clock and `stamp`, less the smallest one seen from that peer. The smallest one rises slowly, for clocks that change.

10,000 nodes, 40% of them on a computer that is slow for 10 s. Messages of a node at the end, and healthy peers declared dead:

| Handles afterwards, longest wait | Before | Rules 1 and 2 | All three |
| --- | --- | --- | --- |
| 8 datagrams/s, 0.5 s | 4.7/s, 230 | 2.0/s, 35 | **2.0/s, 14** |
| 5.5, 0.5 s | 3.9/s, 638 | 2.0/s, 37 | **2.0/s, 19** |
| 5.5, 0.2 s | 3.6/s, 251 | 2.0/s, 34 | **2.0/s, 32** |
| 6, 1 s | 3.7/s, 862 | 2.0/s, 100 | **2.0/s, 46** |
| 20% loss everywhere, no slow computer | 4.5/s, 4 | the same | the same |
| 1% die with 5% loss: found after (median, 99%) | 7.5 s, 16.9 s | the same | the same |
| 20% die: links to the dead after 30 s | 2.3% | the same | the same |

Means of two seeds. 2.0/s is what a node sends at rest. With clocks up to 14 s apart, 5% loss in the storm, or views of 8/6, all
storms ended as well (one seed each). This and rules 1 and 2 alone were measured with the trial, "All three" with the
engine as built. `make scale-gates` checks two of these storms. A cluster at rest takes 0.15% more instructions than before, and
a peer 16 bytes more. With 100,000 nodes, 152 healthy peers were declared dead instead of 3,134, and the storm
ended. All gates were met.

**Where it is worse:** if the round trip takes longer than `ackTimeoutMs`, every answer is late. With 600 ms, 500 ms and 20% loss,
409 healthy peers were declared dead instead of 77, and deaths were found after 17.8 s instead of 13.2 s with 5% loss. Without loss
it is better than before, when three helpers were asked for each probe there. So `ackTimeoutMs` has to be above the round trip, as before.

**What did not work as well:**

- Rule 3 alone ends all four storms if the age is known exactly, but only one of four with the age as it can be known. A
  computer that is overloaded from the start never shows what is normal.
- A helper that looks at its own health instead of the age: one of four storms went on.
- A budget that every ask costs: ends the storms, but 20% loss then gives 130 to 218 false deaths instead of 3, as helpers are
  missing where they are needed.

## Lessons from apsiod

| Lesson | Here |
| --- | --- |
| Memory of an idle client was the first limit, not speed | 8 KiB for each engine with default settings. Keep it below 10 |
| Work is wasted in a storm of newcomers | Step 4 |
| A log that nobody reads stops the server | Step 5 |
| Anything that searches all sessions breaks at 100,000 | So did walks through a view, from about 1,000 peers on. Members have an index now, see below |
| Lost packets look like slow or dead peers | Buffers and batches in step 5, measured with loss in step 7 |
| Our own test tools were the limit more than once | Watch the load generators, and check results that are far off |
| A small test hides what a large one shows | The 30 nodes of our test joined. 100 did not |

## Size of a view

A member takes 280 bytes (224 before version 2 of the format), of which 88 name other holders, and 32 to 64 more in the index. Time for one `Ping` with 8 rumours and 3 samples, and its `Ack`, on
a notebook (i7-1370P):

| Peers in the view | 16 | 64 | 256 | 1,024 | 10,000 | 100,000 |
| --- | --- | --- | --- | --- | --- | --- |
| Engine with walks through the view | 0.8 µs | 1.0 µs | 1.5 µs | 3.8 µs | 40 µs | 1,769 µs |
| Engine with an index | 0.7 µs | 0.7 µs | 0.8 µs | 0.8 µs | 0.8 µs | 1.1 µs |

- Walks are left where they are rare: with each probe while there are suspects, and when the suspicion that ends first is
  over.
- `makeTribeEngine()` without a `MemoryManager` uses that of the system, which libsolace limits to 16 MiB for all its users.
  A view of 100,000 does not fit in there any more: pass a larger one.
- **A larger view finds deaths later:** one peer is probed in each `probeIntervalMs`. With 256 peers and 1 s, a round takes
  more than 4 minutes. Shorten the interval when raising `maxPeers`.
- `targetPeers` has to be below `maxPeers`. Without headroom, a full node can only redirect, and the cluster can stop
  growing.

## Not a goal

A node that holds 100,000 peers itself would need a timer wheel, many probes at once, and one shard for each core. That is another engine. Partial views exist so that nobody needs it.
