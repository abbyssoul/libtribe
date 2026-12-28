# Plan: a cluster of 1,000,000 peers

**Status:** plan of 28 December 2026. Steps 1 and 2 are done, see [Baseline](#baseline). Everything after them is open.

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

### 3. An overlay that heals

- **Seeds have to age.** Nothing increases `SeedPeer::age` over time. A full table of seeds with age 1 refuses every newer
  one, so when a node needs a replacement, its candidates can be long dead. Add rounds that age seeds, and replace the
  oldest or a random one.
- **Forget seeds of dead peers** when their `Dead` or `Left` arrives.
- **Exchange samples as Cyclon does.** Samples come mostly from the sender's active view, so they show the neighbourhood and
  not the cluster. Mix in the passive view, and swap entries instead of only adding.
- **Repair one-sided links:** a node holds a peer that does not hold it. 4% to 7% of the links are like that after joining,
  although nothing is lost, and it does not get better. The cause is not known yet. Lost messages add to it: 8% with 5%
  loss, and 12% after 30% of 10,000 nodes were cut off for 60 s.
- **Random delays for retries.** All delays are fixed now, so nodes that failed together come back together.
- **Give suspects time to answer.** With 5% loss, healthy peers are declared dead: about 210 times in 30 s among 10,000
  nodes. None were seen with 1%. The likely cause, not checked yet: a peer learns that it is suspected only from a datagram sent
  to it. With 15 peers and one probe a second, that can take 15 s, and the suspicion can end after 5. Tell the suspect at
  once, or probe it next.
- **Relays:** when all 16 places for `PingReq` are taken, the request is dropped silently. The sender then blames its own
  network. Answer with `Nack`.

**Done when** a cluster of 100,000 becomes one component again after a partition and after losing 30% of its nodes at
once, it keeps its degree with 1% of the nodes replaced each minute, and 5% loss causes no false deaths.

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

- **Batches:** one system call for each datagram now. Use `recvmmsg` and `sendmmsg`, and read until the socket is empty.
- **Buffers:** the default receive buffer is 208 KiB. A burst is lost, and lost probes look like dead peers. Set
  `SO_RCVBUF`, and report the drops the kernel counted.
- **Logging must not stop the protocol.** Events are written to stdout with `std::endl`. When nobody read apsiod's log, it
  stopped for all clients. Here the node would be declared dead. Use a queue that discards.
- **Sending must not wait** for a full socket.
- **HMAC** takes 1.6 µs for a full ping with libsolace's `Sha256`, in each direction. Keep the prepared key, and use the
  processor's SHA instructions.
- **Metrics:** members, seeds, rumours that wait, probes that failed, local health, and drops.
- **Output that does not fit is lost silently.** `StepOutput` holds 32 datagrams and 16 events. With more than 32 peers,
  `leave()` does not reach all of them, and the driver can miss `PeerDead`. Let the driver ask for the rest.

**Done when** a node takes 500,000 pings/s on one core, and a log that nobody reads changes nothing.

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
