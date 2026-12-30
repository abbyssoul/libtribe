# Lessons for Production Distributed Systems (SWIM & Partial-View Membership)

This document captures practical, language-agnostic design and operational lessons learned while building and
field-testing `libtribe`, alongside proven patterns from production SWIM implementations (HashiCorp Memberlist/Serf +
Lifeguard, Uber Ringpop, Apple `swift-cluster-membership`, μSWIM, and HyParView/Cyclon).

It is intentionally written to transfer cleanly across implementations (C++, Rust, Go, Swift, etc.).

---

## 1. Never Confuse Bootstrap Seeds with the Ephemeral Passive View

**The failure mode (observed in live 3-node homelab testing):**
A node starts with `--seed <addr>`, joins the seed, and erases `<addr>` from its seed table upon promotion to active
member. Later, the seed leaves cleanly (`Leave`) and a second peer restarts (also sending `Leave`). The surviving
node drops to `0` active peers and `0` seeds. Even though its original bootstrap seed is back online on the LAN, the
surviving node is **permanently marooned alone** because it forgot its configured bootstrap list.

A related failure occurs when a seed is temporarily offline at startup for longer than `seedTtl * seedRetryMs` (e.g.,
4 seconds): if the node prunes configured seeds on retry exhaustion, boot ordering breaks cluster formation.

**The rule:**
- Keep **operator-configured bootstrap addresses** in a dedicated persistent table, separate from the **ephemeral
  passive view** (discovered/sampled/redirected seeds).
- **Never permanently forget** configured bootstrap addresses on join promotion or retry exhaustion.
- **Almost no noise when healthy:** while `activePeers.len() >= targetPeers`, send nothing to bootstraps but one small ping
  every few minutes. It finds nodes that only know each other: their views are full, so they would never ask again.
- **Ask one bootstrap at a time**, in random order. If each of 1,000,000 nodes asks all of them, each has to handle every
  join of the cluster.
- **Automatic healing when degraded or isolated:** while `activePeers.len() < targetPeers` (especially when
  `activePeers.is_empty()`), periodically ask the next bootstrap address with capped exponential backoff
  (e.g., `seedRetryMs` doubling up to 10–30s).
- **Symmetric deployment:** in clusters without an external discovery service, pass symmetric seed lists to *every*
  node (ignoring self-address) rather than designating one node with no seeds. Restarting any node then heals in a
  single RTT instead of waiting for backoff timers on other peers.

---

## 2. Restart Incarnation Numbers vs. Anti-Zombie Tombstones

**The failure mode (observed in live homelab testing):**
To prevent stale delayed gossip from resurrecting a dead node ("zombie nodes"), SWIM implementations cache
`(nodeId, gen)` tombstones for `Dead`/`Left` peers for `tombstoneTtlMs` (e.g., 30s). If a node process restarts
quickly with the same `nodeId` and a hardcoded `gen = 1`, its `ConnectRequest` hits the active tombstone on surviving
peers. If those peers silently drop `ConnectRequest`, the restarting node is locked out for the entire tombstone TTL —
or permanently if its join retries expire first.

**The rule (two-layer defense):**
1. **Driver layer — monotonic startup incarnation:** never hardcode `gen = 1` for production processes. Seed the
   initial incarnation from Unix wall-clock time (seconds or milliseconds) or a persisted monotonic counter so a
   restarted process naturally starts with `gen_new > gen_old`.
2. **Protocol layer — authenticated incarnation catch-up:** tombstones exist to block stale **third-party gossip**,
   not to lock out a cryptographically authenticated node rejoining directly. When an authenticated `ConnectRequest`
   carries `gen <= tombstone.gen`, **do not silently drop it** — reply with the `(nodeId, tombstone.gen)` `Dead`
   rumor. The restarting node's existing self-refutation logic immediately bumps `self.gen = tombstone.gen + 1` and
   succeeds on the next attempt, broadcasting `Alive(nodeId, tombstone.gen + 1)` to clear tombstones cluster-wide.
   Unauthenticated requests must still be rejected/dropped *before* touching tombstone state.

---

## 3. Lifeguard Buddy System Must Not Rely Solely on the Gossip Queue

**The failure mode (caught by deterministic simulation):**
Node C pauses (GC / CPU stall) for 1.8s while its suspicion timeout `T_max` is 4.8s. Nodes A and B detect the miss,
mark C `Suspected`, and enqueue `Suspect(C, gen=1)` with `maxTx = retransmitMult * ceil(log2(N + 1))`. While C is
still paused, A and B exhaust all `maxTx` transmissions on probes between themselves and dropped packets to C, pruning
`Suspect(C)` from their gossip queues. When C wakes up at `t = 2.8s` and exchanges probes with A, A no longer has
`Suspect(C)` in its gossip queue — so C **never learns it is suspected**, never bumps its incarnation, and gets
falsely declared `Dead` while actively communicating.

**The rule:**
When packing gossip for a datagram destined to peer `P` (`Ping` or `Ack`), check `P`'s **current active-view state**
in addition to the gossip queue. If `P` is currently `Suspected`, **always** synthesize and prioritize a
`Suspect(P, P.gen)` item in slot 0 — even if the rumor already aged out of the general dissemination queue. Ensure
`applyGossip()` runs *before* building the `Ack` reply so `P`'s very first `Ack` already carries the bumped
incarnation and `Alive` refutation.

---

## 4. Partial-View Membership Requires Explicit Headroom (`targetPeers < maxPeers`)

**The failure mode:**
If every node aggressively initiates outbound joins until `activePeers == maxPeers`, the overlay saturates: every
node is full, incoming joins from new or healing nodes bounce across long chains of `Redirect` responses, and
converging a joining node becomes slow or fails under churn.

**The rule:**
- Separate hard capacity **`maxPeers`** from proactive outbound target **`targetPeers`** (`targetPeers < maxPeers`).
- Proactively dial passive seeds only while `activePeers < targetPeers`.
- Reserve `maxPeers - targetPeers` slots as **headroom for incoming `ConnectRequest`s**.
- **Headroom and redirects are not enough.** The first `maxPeers + 1` nodes join each other until all are full, and every
  redirect then leads to another of them. We saw 17 of 10,000 nodes join. A full node has to make room: let go of one
  peer, take the newcomer, and introduce the two to each other. The edge is split and nobody loses a link.
- A test with 30 nodes did not show this, and one with 100 did. Test with many times more nodes than a view holds.

---

## 5. Indirect `PingReq` Must Carry `targetAddress` in Partial-View Overlays

**The failure mode:**
Classical full-view SWIM assumes any relay peer `K` already knows target `T`'s network address because every node
holds the full cluster table. In a partial-view overlay (`maxPeers << N`), relay `K` frequently does **not** have `T`
in its own active view, causing indirect probing to silently fail.

**The rule:**
Include **`targetAddress`** inside `PingRequest` so relay `K` can probe `T` even when `T` is absent from `K`'s active
view. Keep relay state strictly bounded (fixed-capacity `PendingRelay` table with timeout) and emit explicit
Lifeguard **`Nack`** back to the originator if the relayed probe times out.

---

## 6. Unknown-Peer `Ping`: Authenticate Without Mutating Worldview

**The tension:**
In a partial-view UDP overlay, a node *will* receive `Ping` and `PingReq` datagrams from peers not in its active view
(e.g., indirect probe relays or asymmetric partial-view edges). Four requirements compete:
1. Bounded memory (`maxPeers` / `maxSeeds` caps).
2. Partial, dynamic topology (indirect probes must succeed across non-adjacent views).
3. Minimal network noise (preserve bandwidth for real workloads).
4. Security (ignore non-members; prevent UDP reflection/amplification).

**The rule:**
Authenticate the cluster boundary at the transport envelope layer (HMAC-SHA256 / AEAD / DTLS over a cluster secret +
`clusterId`) and pass `SenderTrust` (`Untrusted` vs `ClusterMember`) into the state machine:
- **Known active peer:** process normally (`Ack` + gossip/samples).
- **Unknown peer + `Untrusted`:** **silently drop** (0 replies, 0 relays, 0 state changes).
- **Unknown peer + `ClusterMember`:** reply `Ack` (and relay `PingReq`), **without modifying the receiver's active
  view** (no auto-join, no auto-heal, no slot eviction). Tracked membership always requires an explicit
  `ConnectRequest` subject to `maxPeers` and admission policy.

---

## 7. Lifeguard Self-Awareness Prevents Cascading False Positives

Naive fixed-timeout SWIM collapses when a single node experiences a CPU spike, GC pause, or local packet queue build-up:
that slow node times out probes to healthy peers and poisons the cluster with false `Suspect`/`Dead` rumors.

**The three Lifeguard defenses that actually matter in practice:**
1. **Local Health Multiplier (`LHM`, `0..8`):** scale both `probeInterval` and `ackTimeout` by `(1 + LHM)`. Increment
   on failed probes, **missing `Nack`s** from indirect relays (strong signal of local packet loss/stall), and
   self-refutation; decrement on successful `Ack`.
2. **Dogpile Suspicion Timeout:** start suspicion conservatively at `T_max` and shrink logarithmically toward `T_min`
   as independent peers corroborate the suspicion:
   `T_susp(C) = max(T_min, T_max - (T_max - T_min) * log(C + 1) / log(K + 1))`.
3. **Buddy System:** always tell a suspected peer directly that it is suspected (Lesson 3).

---

## 8. Advertise Routable Addresses, Not Wildcards (`0.0.0.0` / `::`)

**The operational pitfall:**
Binding a UDP socket to `0.0.0.0:5670` and passing that wildcard address as `selfAddress` causes `GossipItem` and
`PeerSample` packets to advertise `0.0.0.0:5670` (or an unroutable Docker bridge IP like `172.17.0.1`). Other hosts
cannot dial it back.

**The rule:**
Separate **bind address** from **advertised address** (or bind directly to the routable LAN/overlay interface IP).
Reject or warn on unspecified/wildcard advertised addresses in drivers.

---

## 9. Sans-IO + Deterministic Discrete-Event Simulation Pays for Itself Immediately

Designing the protocol core as a pure, single-threaded, zero-allocation state machine (`onMessage`, `onTick`,
`nextDeadlineMs`, `leave` -> `StepOutput { directives, events }`) unlocked:
- **Zero-flakiness deterministic simulation** of 30+ node overlays, asymmetric partitions, CPU pauses, rolling
  restarts, and 20% simultaneous crashes executing in < 1 second of wall time.
- **Single-timer event loop** in any async runtime (C++ Asio, Rust Tokio/mio, io_uring) armed directly to
  `nextDeadlineMs()`.
- **Strict driver/library boundary:** the library never reads config files, env vars, CLI flags, sockets, or clocks;
  all configuration is passed as plain data structs.

---

## 10. In a Partial View, Only the Neighbours of a Dead Peer Pass on the News

**The failure mode (17 nodes, one crash):** every node that heard `Dead(P)` recorded a tombstone and queued the rumor, also
when it did not hold `P`. After a node had sent it often enough and dropped it, a neighbour sent it back and it started anew.
Minutes later the rumor still filled every packet, and each round renewed the tombstones.

**Ignoring what a tombstone already covers is not enough.** The cache is bounded: with more deaths than places, tombstones are
evicted, and the same news is new again.

**The rule:** a node gossips `Dead` or `Left` only for peers in its own active view. The others need no news of `P`.

The other half of this: few of a node's peers hold `P` as well, so gossip alone reaches few of those who do need the news.
Each node therefore remembers some of `P`'s other peers and tells them directly. **Fast news spreads mistakes just as fast.**
Our first version found deaths 6 times sooner, passed all tests, and ran on five computers without a false death. In the
simulator with 20% loss it declared 108 healthy peers dead where there had been none, and in an overloaded cluster 7 times more
than before. Two rules brought that back to the old numbers: a node that is slow itself (`LHM > 0`) tells nobody directly, and
who has just heard from `P` asks it before believing its death. Learning other holders sooner needed two more: a node tells
nobody before its view was full once, and "just" is longer in a large view. Test each change that makes detection faster with loss and
overload, not only with deaths.

---

## 11. The Next Deadline Must Be One at Which Something Can Be Done

A failed probe takes three ACK timeouts, which can be longer than the probe interval. The engine then reported the time of the
next probe, which could not start yet. The driver woke, did nothing, and woke again: one core at 100% for each failed probe.
Whatever blocks an action has to hide its deadline too. Let the simulator fail when time stands still.

---

## 12. Authenticate Before the State Machine, Not in Each Handler

`Ping` from strangers was checked, but `Leave` was not, and packets with a member's id were trusted without proof. With a
cluster secret set, one forged packet removed a healthy peer. Drop unproven packets at one place, before any handler runs, so
that a new message type can not forget it.

---

## 13. Wire Protocol Hygiene & Operational Checklist

- **Version + Cluster ID in the fixed header** (`version | type | clusterId`) so mismatched protocols or cross-cluster
  packets are rejected in O(1) before touching the parser or state machine.
- **Hard MTU cap (`<= 1200` bytes):** safe under IPv4/IPv6 paths and VPN/tunnel encapsulation without UDP
  fragmentation. Bound piggybacked gossip (`<= 8`) and peer samples (`<= 4`) per datagram.
- **Fewest-transmissions-first gossip queue** with strict state precedence `Alive < Suspect < Dead < Left` per
  incarnation; when full, evict the entry with the highest `txCount`.
- **Shuffled round-robin probing (Fisher-Yates)** instead of memoryless random selection so worst-case detection time
  is strictly bounded at `O(activePeers * T_probe)`.
- **Ringpop-style flap dampening:** track rapid `Alive <-> Suspected` oscillation (`flapScore`) so flapping links are
  observable and can be penalized in redirect/probe decisions.
- **Linux `nf_conntrack` & UDP receive buffers on real hardware (observed in 100k-peer homelab testing):**
  hosts running Docker/Kubernetes enable `nf_conntrack`, whose default table (`262,144`) overflows under high-fanout UDP
  gossip and fails outbound `sendto()` with `EPERM`, while default 212 KiB `SO_RCVBUF` drops tens of thousands of packets
  on bootstrap sockets during join storms. In production, bypass conntrack for gossip UDP ports (`raw` table `NOTRACK`)
  and raise `net.core.rmem_max` / `SO_RCVBUF` on entry-point sockets.
