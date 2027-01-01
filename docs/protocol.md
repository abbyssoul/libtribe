# libtribe Protocol Specification (v2)

This document specifies the **Partial-View SWIM + Lifeguard** group membership and failure detection protocol
implemented by `libtribe`.

## 1. Motivation and Core Design

In dynamic distributed systems, the set of participating nodes is not fixed: nodes join, crash, restart, or leave
continuously. Tracking every node in a large cluster at every member creates unbounded memory growth and turns
membership maintenance into significant network overhead. On resource-constrained deployments or large dynamic
clusters, keeping a global membership table on every node is undesirable.

`libtribe` therefore adopts a **partial-view** architecture as a first-class invariant:

- Every node maintains a strictly bounded **active view** of at most `maxPeers` peers and a bounded **passive view**
  of at most `maxSeeds` candidate peers (plus bounded tombstone and gossip queues).
- Except for trivial single-node or tiny clusters, every node's view is assumed to be **partial**. Nodes sample for
  presence and health rather than attempting to probe or store the entire cluster.
- Membership connections are explicit and capacity-governed. A node is part of the cluster when it holds active-view
  edges into the connected overlay; continuous peer sampling repairs the overlay as peers churn.

### 1.1 Two-Tier Partial View and Active-View Headroom

Inspired by HyParView, Cyclon, and SWIM, each node separates known peers into two fixed-capacity tables:

1. **Active View (`members`, capacity `maxPeers`)**: peers actively probed for liveness and included in gossip and
   indirect probing.
2. **Passive View (`seeds`, capacity `maxSeeds`)**: ephemeral candidate peer addresses discovered from
   `ConnectResponseRedirect`, `Broadcast`, or piggybacked `SampleList` entries. Each seed carries a freshness `age`,
   a retry counter `ttl`, a `retryAfterMs` backoff timestamp, a random `token`, and a `rejected` flag.
3. **Persistent Bootstrap Table (`bootstraps`, capacity `maxBootstraps`)**: operator-configured bootstrap endpoints
   registered via `TribeEngine::addBootstrap()`. Unlike ephemeral passive seeds, bootstrap endpoints are never
   permanently forgotten on join promotion or retry exhaustion. They are asked only as long as peers are missing, see
   [Entry points](#15-entry-points). Self addresses are ignored automatically so all cluster nodes can share symmetric
   bootstrap lists.

To prevent the overlay from saturating all nodes at `maxPeers` and causing join storms or redirects to dead-end,
`MembershipSettings` distinguishes **`targetPeers`** from **`maxPeers`** (`targetPeers <= maxPeers`):

- A node **proactively initiates outbound `ConnectRequest`s** from its passive view only while
  `members.size() < targetPeers`. Requests whose answer is still due count as members here, or a node asks for far more
  peers than it can take during one round trip.
- **At most `maxJoinsUnderWay` (4) requests wait for an answer at a time.** A node that does not keep up with the answers
  asks for no more. Otherwise they come so late that it asks again, and the storm feeds itself.
- **A seed whose answer is due keeps its place** in the passive view. If a fresher sample replaced it, the answer would be
  ignored: a wasted datagram, and a link that only the other side knows.
- The remaining `maxPeers - targetPeers` slots are preserved as **headroom for incoming `ConnectRequest`s** from
  newly joining or healing peers.
- Once a node reaches `maxPeers`, it [splits an edge](#14-joining-a-full-node) for the newcomer. Without headroom
  (`targetPeers == maxPeers`), above `maxSplitsPerSecond`, or when joining is not allowed, it redirects
  (`ConnectResponseRedirect` pointing to a random active peer when `allowedRedirect` is enabled) or rejects
  (`ConnectResponseRejected`).

### 1.2 Sans-IO and Driver-Owned Configuration

`libtribe` is strictly **Sans-IO**:

- The library performs **no network I/O**, starts **no threads**, reads **no system clocks**, and reads **no
  configuration files, environment variables, or CLI flags**.
- The application driver owns sockets, timers, cryptographic framing, logging, and configuration loading (for
  example via `libkvic` and `libclime`), passing plain `MembershipSettings` structs and monotonic millisecond
  timestamps (`TimestampMs`) into `TribeEngine`.
- Every hot-path operation (`onMessage`, `onTick`, `leave`, `MessageParser::parse`, `MessageWriter::write`) performs
  **zero dynamic heap allocations**. All buffers and tables are allocated once via `MemoryManager&` during
  `makeTribeEngine` or reside in fixed-capacity `Solace::InplaceVector` / `Solace::ByteBuffer` storage.

### 1.4 Joining a Full Node

Redirects alone can not grow a cluster: the first `maxPeers + 1` nodes fill each other's views, and every redirect then
leads to another full node of that group. So a full node `A` makes room for a newcomer `X`:

1. `A` picks a random `Alive` peer `P`, stops tracking it, and sends it `Disconnect(A, altAddress = X)`.
2. `A` takes `X` and answers `ConnectResponseAck`, whose sample contains `P`.
3. `X` still needs peers and connects to `P`. If `P` fell below its `targetPeers`, it connects to `X`.

The edge `A-P` becomes `A-X` and `X-P`. `P` is alive and stays in the cluster, so there is no tombstone and no rumor, and the
drivers of `A` and `P` only see `PeerRemoved`.

This needs `targetPeers < maxPeers`. Without headroom, `P` would fall below its target and take a place from somebody else,
without end. **A cluster whose nodes all have `targetPeers == maxPeers` can stop growing at `maxPeers + 1` nodes.**

**A full node does this at most `maxSplitsPerSecond` (50) times each second.** Above that, it sends newcomers on to a random
`Alive` peer with `ConnectResponseRedirect`. Always the healthiest peer would have to take them all.

A member that sends `ConnectRequest` again has missed the answer, and gets it again even if the node is full.

### 1.5 Entry Points

All nodes know the same few entry points, so what a node asks of them is multiplied by the size of the cluster.

- **One is asked at a time**, in a random order that differs between nodes. An isolated node asks the next one if no peer
  was found, after `seedRetryMs`, doubled each time up to `maxBootstrapBackoffMs`. If only some of the entry points run, it may
  take several tries to find one.
- **All are asked in a young cluster:** if the first one answers that it still has room. Otherwise the nodes that asked
  different entry points could become clusters of their own.
- **A node with peers finds others through them.** While it has fewer than `targetPeers`, it asks an entry point only every
  `maxBootstrapBackoffMs`. When it loses its last peer, or an entry point that is its peer dies or leaves, it asks soon.
- **Every node checks now and then that it is still in the cluster**, about twice in `bootstrapCheckMs` (15 minutes). It
  sends a `Ping` with target `0` to a random entry point that is not its peer, and connects to a peer that the `Ack` names,
  even if its own view is full. If that peer sends it on, it follows, with `seedTtl` requests in total. Without this, a few
  nodes that lost datagrams while they joined could fill each other's views and stay apart for ever.

Views of 4 peers or fewer are too small: some clusters of 16 to 30 nodes are in two parts until the first checks.

---

## 2. Membership Model and State Transitions

### 2.1 Node Identity and Incarnation

Each node is identified by `NodeInfo`:

- `id` (`NodeID`, 128 bits): identifier that the node chose for itself (`0` stands for a receiver that is not known). Choose it
  at random: with so many bits, two nodes never get the same one by chance.
- `gen` (`uint64`): monotonically increasing **incarnation number** owned solely by the node itself. It starts as the time
  of day in milliseconds since 1970.

Only the node itself may increment its own `gen`. Higher `gen` always supersedes lower `gen` for the same `NodeID`.

**A `gen` that lies in the future is ignored.** More than `maxClockSkewMs` (15 s) ahead of the own clock, it can not be true. A
message whose sender claims one is ignored as a whole, and so is each rumor, sample and relayed answer with one. Otherwise a
single wrong claim with a very high `gen` would leave its victim none to refute it with. The worst claim that is still
believed is 15 s ahead. The victim goes one further, and is believed as soon as the time has come.

- The application tells the time with `TribeEngine::setClock()`. Without it, only the highest possible `gen` is ignored.
- A newcomer from the future gets `Rejected` with `ClockSkew`. It can join when its `gen` has become true, without a restart.
- A node without peers whose clock was set back takes a new `gen`. With peers it keeps its own, as they ignore a lower one.
- **Keep clocks within 15 s of each other.** If they differ by more, a young node is ignored by some and not by others, and
  healthy nodes are declared dead until time has caught up: see
  [what was measured](proposals/wire-version-2.md#after-step-2).

For equal `gen`, state precedence is strictly ordered:

```
Alive (0) < Suspected (1) < Dead (2) < Left (3)
```

### 2.2 Peer States, Flap Dampening, and Tombstones

Each peer in the active view carries a liveness state (`Peer::State`):

- **`Alive`**: healthy, responding to probes.
- **`Suspected`**: missed direct and indirect probes (or suspected by another member); carries a `SuspicionState`
  with `startedAtMs`, `deadlineMs`, and a bounded set of independent `confirmers`.
- **`Dead`**: suspicion expired without refutation, or declared dead via gossip.
- **`Left`**: voluntarily departed via `LeaveMessage` or `Left` gossip.

Two anti-oscillation mechanisms inspired by Uber Ringpop harden state transitions:

- **Flap Dampening**: transitioning `Alive -> Suspected` within `flapDecayMs` of the previous state change
  increments `Peer::flapScore`.
- **Anti-Zombie Tombstones & Authenticated Incarnation Catch-Up**: whenever a peer transitions to `Dead` or `Left`
  at incarnation `g`, `(id, g)` is stored in the bounded `_tombstones` cache for `tombstoneTtlMs`. Stale third-party
  `Alive` or `Suspect` rumors with `gen <= g` are rejected so delayed packets cannot resurrect a dead node. A
  restarted node with `gen > g` supersedes and clears the tombstone immediately. If a cryptographically authenticated
  direct `ConnectRequest` or `ConnectResponseAck` (`SenderTrust::ClusterMember`) arrives with `gen <= g` (e.g., after
  a fast restart with a reset counter), the peer does not silently lock it out — it replies with a `Ping` carrying the
  `Dead(id, g)` rumor so the restarting node bumps `self.gen = g + 1` via self-refutation and rejoins on the next
  retry.

---

## 3. Failure Detection and Lifeguard Extensions

`libtribe` implements SWIM failure detection enhanced with all three core **HashiCorp Lifeguard** extensions plus
**Cyclon-style peer sampling**.

### 3.1 Shuffled Round-Robin Probing

Instead of picking purely random targets (which suffers long tail detection latencies), active peers are placed in
`_probeRing` and shuffled via a deterministic Fisher-Yates shuffle (`SplitMix64` PRNG seeded by the driver). Every
`effectiveProbeIntervalMs()`, `TribeEngine` pops the next live target and sends a direct `PingMessage` with a unique
monotonic `seqNo`.

**New suspects go first.** A round takes as many probes as there are peers, so with a large view a suspect would be declared
dead long before its turn. Each suspect is therefore probed once out of turn, the one whose time runs out first before the
others.

**Suspects are asked again.** The overload that made a healthy peer a suspect may have lost that probe too. With each probe,
up to `MaxRemindersPerProbe = 2` suspects therefore get another `Ping`, those that were asked least often first. It holds only
the `Suspect` item, and nobody waits for its `Ack`: a healthy peer answers with a higher incarnation, which ends the suspicion.

### 3.2 Direct Probe, Indirect `PingReq`, and Explicit `Nack`

1. **Direct phase**: Sender transmits `PingMessage` to target `T` and arms a deadline at `now + effectiveAckTimeoutMs()`.
2. **Indirect phase**: If no `AckMessage` arrives before the direct deadline, the sender selects up to
   `indirectProbeCount` (`k`) random active peers (excluding `T`) and sends each a `PingRequestMessage` containing
   `targetId` and **`targetAddress`**. Carrying `targetAddress` is essential in a partial-view overlay because a
   chosen relay may not have `T` in its own active view.
3. **Relay forwarding & `Nack`**: Each relay sends a `PingMessage` to `targetAddress` and tracks a `PendingRelay`.
   - If `T` replies with `AckMessage`, the relay tells the originator with a `RelayedAckMessage`.
   - If the request has waited for too long, the relay ignores it, see [below](#helpers-are-asked-not-told).
   - If `T` does not reply before the relay's `effectiveAckTimeoutMs()`, the relay sends an explicit **`NackMessage`**
     back to the originator.
4. **End of indirect phase**: If no `AckMessage` arrives by the indirect deadline, the originator marks `T` as
   `Suspected`. If **fewer than all expected `NackMessage`s** arrived from healthy relays, the originator infers its
   own network or CPU may be congested and **increments its Local Health Multiplier (LHM)**.

#### Helpers are asked, not told

With three helpers, a probe takes up to 14 messages instead of 2. If a computer with many nodes is overloaded, half of the probes
may get no answer in time, and the requests for help keep it overloaded for ever, also when whatever made it slow has ended.
Three rules prevent that. None of them changes a message, so nodes with and without them understand each other.

1. **A late answer shows that helpers were of no use.** A node starts with enough asks for one probe. When `T` itself answers
   during the indirect phase, it is slow, but not gone, and nothing was lost: all asks are gone then. Each answer in time, and
   each that only a relay could bring, gives back a tenth of an ask. A lost answer never comes late, so a network that loses
   messages costs no asks, and helpers stay where they are needed.
2. **Without asks, the node waits.** The indirect phase takes as long as always, but nobody is asked. If no `Ack` arrives, `T` is
   `Suspected`, and the LHM goes up, as nobody could tell which of both is slow.
3. **A relay ignores a request that has waited for more than `ackTimeoutMs / 2`,** and sends nothing, not even a `Nack`: an
   overloaded computer has no time to refuse. The originator takes that for a missing `Nack`. The rumors in the request count.

**How old is a request?** Clocks of nodes may differ by 15 s. So the relay takes the time from `stamp` to its own monotonic clock,
less the smallest such time that it has seen from that peer. The smallest one rises by 1/16 of the difference with each later
message, so that a corrected clock is forgotten after some 15 to 20 messages. Requests without a `stamp`, and those from nodes outside
the view, count as new.

`ackTimeoutMs` has to be longer than the round trip. If not, all answers are late, and no helpers are asked.

### 3.3 Local Health Multiplier (LHM)

Each node maintains an integer Local Health Multiplier `LHM` in `[0, 8]` (`MaxLhm = 8`):

- **Timeout scaling**: both the probe interval and ACK timeout scale as:
  ```
  effectiveProbeIntervalMs = probeIntervalMs * (1 + LHM)
  effectiveAckTimeoutMs    = ackTimeoutMs    * (1 + LHM)
  ```
- **Increment (`+1`)** when:
  - A direct + indirect probe cycle times out without an `Ack`.
  - Expected `Nack`s from indirect relays are missing (signals local packet loss or CPU stall).
  - The node receives a `Suspect` or `Dead` rumor about itself and must self-refute.
- **Decrement (`-1`)** when a direct or indirect probe succeeds with an `Ack`.

This prevents a temporarily overloaded or GC-paused node from falsely declaring healthy peers dead.

### 3.4 Dogpile Suspicion Timeout

When a peer enters `Suspected` state, its timeout starts conservatively at `T_max` and shrinks logarithmically as
independent peers confirm the suspicion (`C` = number of independent confirmers, `K = suspicionConfirmations`):

```
T_min = suspicionMult * probeIntervalMs * max(1, log10(N + 1)) * (1 + LHM / 2)
T_max = suspicionMaxMult * T_min
T_susp(C) = max(T_min, T_max - (T_max - T_min) * log(C + 1) / log(K + 1))
```

Single-node false suspicions wait longer (`T_max`), while genuine crashes corroborated by multiple peers converge
quickly toward `T_min`.

### 3.5 Buddy System and Self-Refutation

Whenever a node sends a `Ping` or `Ack` to a peer `P` that is currently marked `Suspected` in its active view,
`packGossip(buddyTarget = P)` **always** prioritizes a `Suspect(P, gen)` item in the datagram — even if the general
gossip item has already exhausted its broadcast retransmissions.

When `P` receives a `Suspect` or `Dead` item about itself with `item.gen >= self.gen`:

1. `P` bumps its own incarnation to `max(self.gen, item.gen) + 1`.
2. `P` increments its LHM by `+1`.
3. `P` enqueues an `Alive(self)` rumor and emits a `SelfRefuted` event.
4. Because `applyGossip` runs before crafting the `Ack`, `P`'s immediate `Ack` already carries the higher
   incarnation and refutation gossip back to the suspecting peer.

An item about an **earlier** incarnation (`item.gen < self.gen`) comes from somebody who missed that refutation. `P` only
enqueues `Alive(self)` with its current incarnation again. It bumps nothing, does not touch its LHM, and emits no event.
An `Alive(self)` that is still in the queue is not started anew, so many old rumors do not cause more gossip.

**Others answer for `P` too.** A node that holds `P` as alive with a newer incarnation than a `Suspect` or `Dead` item says
enqueues `Alive(P)` with the incarnation and address it knows. It never makes up a higher one: only `P` counts its own
incarnation, and its next refutation would look old otherwise. A node that suspects `P` itself does not answer.

### 3.6 Infection-Style Gossip and Cyclon Peer Sampling

- **Gossip Queue**: bounded `_gossipQueue` (capacity `maxGossipEntries`). Entries are piggybacked onto `Ping`,
  `PingReq`, and `Ack` packets in **fewest-transmissions-first** order (`MaxGossipPerPacket = 8`) and pruned once
  transmitted `retransmitMult * ceil(log2(N + 1))` times. When full, the most-transmitted entry is evicted.
- **Who passes on a suspicion**: only a node whose own probe of the peer failed. Who hears a `Suspect` item believes it, asks
  the suspect, and counts the accuser, but does not gossip it further. If all did, a suspicion that was refuted would start
  anew at each peer that missed the refutation, and hardly end in a large view, see
  [why suspicions go on](scaling-to-1m.md#why-suspicions-go-on).
- **Who passes on a death**: only a node that holds the peer in its active view gossips that it is `Dead` or `Left`. Others
  record the tombstone and stay silent. In a partial view nobody else needs the news, and if all passed it on, it would
  start anew each time it is heard and never end.
- **Other holders are told directly**: gossip goes to the own peers, and few of them hold the same peer. In `Ping`, `Ack`
  and `ConnectResponseAck`, a sample with an incarnation (`gen != 0`) names an active peer of the sender. Links have two
  sides, so that one holds the sender too. Each node remembers up to `Peer::MaxOtherHolders = 4` of them for each peer, and sends each a `Ping` with
  `targetId = 0`, no samples and one item: `Suspect` when its own probe is the first sign, and `Dead` or `Left` when it lets
  go of the peer. Receivers do the same with those they know, once. Four limits:
  - **A node with `LHM > 0` tells nobody.** It takes healthy peers for dead, and the others would believe it at once.
  - **A node whose view did not reach `targetPeers` yet tells nobody.** Joining may keep its peers too busy to answer. If the
    cluster is too small for that, everybody holds everybody, and gossip is enough. Once reached, it counts until the
    view is empty.
  - A step stops at `MaxDirectivesWithNews = 16` datagrams, so that many deaths can not push out an `Ack` or a probe.
  - A node with `isPromiscuous = false` does not learn other holders: it only talks to those it was told of.
- **Doubtful deaths are checked**: a node that hears `Dead` of a peer asks it before believing that, if it heard from the
  peer within the last `T_susp(K)`, the [shortest suspicion](#34-dogpile-suspicion-timeout) with its own view, or if its own
  `LHM > 0`. The peer becomes a suspect with at most `RoundsToCheckADeath = 3` probe intervals left. With a similar view,
  nobody is declared dead sooner than that after its last answer, so real deaths are not found later. `Left` is always
  believed.
- **Peer Sampling**: `ConnectResponseAck`, `Ping`, and `Ack` carry up to `MaxSamplesPerPacket = 4` `PeerSample`
  entries (`node`, `address`, `age`) selected from active peers (`age = 0`) and passive seeds (`age + 1`).
  Recipients merge unknown samples into their passive view (`seeds`), evicting rejected or oldest entries when at
  `maxSeeds` capacity.

---

## 4. Unknown-Peer `Ping` Security and Worldview Invariant

In a partial-view cluster listening on UDP, a node will inevitably receive `Ping` and `PingReq` datagrams from peers
that are **not** in its local active view — for example:

- Relay `K` forwarding an indirect `PingReq` to target `T`, where `T` does not track `K`.
- Another cluster member whose partial view includes `A` while `A`'s partial view does not include it.
- Unauthenticated scanners, misconfigured nodes from another environment, or spoofed UDP traffic.

Handling unknown-peer messages must balance four competing constraints:

1. **Bounded memory footprint**: a node must never grow its membership tables beyond `maxPeers` / `maxSeeds` in
   response to unsolicited traffic.
2. **Partial and dynamic network topology**: peers join, leave, and probe asynchronously across partial views;
   requiring symmetric active-view edges before answering an indirect probe would break indirect failure detection.
3. **Low network noise**: membership traffic is overhead that competes with the application's actual workload;
   unauthenticated packets must never trigger replies or gossip amplification.
4. **Cluster security**: non-members must be ignored completely; only peers that cryptographically prove they belong
   to the same cluster may interact with the membership protocol.

### 4.1 Signatures

All members of a cluster share a secret, and sign each datagram with it. `Seal` (`tribe/protocol/seal.hpp`) does that:

- **The signature is the first 16 bytes of HMAC-SHA256** over the whole datagram before it, header included. It follows after
  the message, and `key` in the header is the number of the secret, from 1 to 255.
- **The key of the HMAC is not the secret itself,** but `HMAC-SHA256(secret, "libtribe 2 sign")`. So another use of the secret
  later can not be confused with this one.
- **A node with a secret refuses** datagrams without a signature, with a number that it does not know, or with a wrong
  signature. Nothing but the header is read before that. It does not answer, and counts them: see `Seal::counters()`.
- **A node without a secret refuses signed datagrams,** as it could not check them.
- **The secret can be changed while the cluster runs,** as a node accepts two: `addKey()` on all nodes, then `signWith()` on
  all nodes, then `removeKey()`. Or replace both in each step with `setKeys()`. `tribe_peer` shows
  [how](../README.md#examples).

A signature tells that the sender is a member, but not which one, and members are believed. It does not hide the content. What
happens to datagrams that somebody records and sends again is [below](#44-recorded-datagrams).

**Other protection,** such as DTLS, can take the place of `Seal`. Then the driver reads messages with `MessageParser`, and tells
`TribeEngine::onMessage` what it found:

- `SenderTrust::Untrusted`: the sender did **not** prove that it belongs to the cluster.
- `SenderTrust::ClusterMember`: it did. This is the default.

Then that protection has to keep recordings away as well, as DTLS does.

### 4.2 Exact Handling Matrix

| Message from `src` | `src` in active view? | `SenderTrust` | Engine Action | Mutates Active View? |
| :--- | :--- | :--- | :--- | :--- |
| Any except `ConnectRequest` | Any | **`Untrusted`** | **Silently drop** (0 replies, 0 events) | **No** |
| `Ping` | Yes | `ClusterMember` | Update `lastHeardMs`, apply gossip/samples, reply `Ack` | Refreshes existing peer |
| `Ping` | **No** | **`ClusterMember`** | Reply `Ack` (with gossip/samples) | **No (strict invariant)** |
| `PingReq` | Yes | `ClusterMember` | Apply gossip, relay `Ping` to `targetAddress` | No |
| `PingReq` | **No** | **`ClusterMember`** | Apply gossip, relay `Ping` to `targetAddress` | **No** |
| `Leave`, `Disconnect` | Yes | `ClusterMember` | Stop tracking the sender | Removes the sender |
| `ConnectRequest` | Any | `Untrusted` | Reply `Rejected` | No |
| `ConnectRequest` | Any | `WrongTime` | Reply `Rejected` with `ClockSkew` | No |
| `Rejected` with `ClockSkew` | Any | `WrongTime` | If it answers a request under way, tell the driver: `ClockRefused` | No |
| Any other | Any | `WrongTime` | Silently drop | No |
| `ConnectRequest` | No | `ClusterMember` | Admit, [splitting an edge](#14-joining-a-full-node) if full; else `Redirect` or `Rejected` | Only via explicit Join |

An id or an address in a datagram proves nothing, as anybody can write those of a member into it. So being in the active
view does not replace authentication. A driver without authentication passes `ClusterMember` for everything, and then trusts
everybody who can reach its port.

### 4.3 No Auto-Join / No Auto-Heal on `Ping`

When node `A` receives a `Ping` from an authenticated unknown peer `B` (`SenderTrust::ClusterMember`), `A` happily
acknowledges liveness with an `Ack` — allowing indirect probes and cross-view health checks to succeed — **without
altering `A`'s worldview**:

- `A` does **not** add `B` to `A`'s active view (`members`), because `A` may already be at `maxPeers` or preserving
  headroom.
- `A` does **not** evict an existing member to make room for `B`.
- If `B` wishes to be actively tracked by `A`, `B` must send an explicit `ConnectRequest` and go through `A`'s normal
  capacity check (`maxPeers`), admission policy (`allowedToJoin`), and redirect flow (`ConnectResponseRedirect`).

### 4.4 Recorded Datagrams

Whoever can listen to the network can record a signed datagram, and send it again. Its signature is still right. So a message
that came through `Seal` only has an effect if all of this holds:

- **It was sent just now:** its `stamp` is at most `maxClockSkewMs` (15 s) away from the receiver's clock. As both clocks can be
  wrong, a recording is good for 30 s at most. Tombstones have to last as long, so `makeTribeEngine()` refuses settings where
  they do not.
- **It was sent to this node:** `to` is its id. Only a `ConnectRequest`, a `Broadcast` and the check of an entry point can leave it open.
- **A `ConnectRequest` was sent to one of its addresses.** `toAddress` has to be the own address, or one that was given to
  `addOwnAddress()`. A node behind a load balancer needs that. One that does not know its address can not check it.
- **A `ConnectRequest`, `Leave` or `Disconnect` is later than the message that made the link** to the peer. So it can not undo
  what came after it.
- **An answer was asked for:** the `token` is that of a request under way, a `RelayedAck` or `Nack` comes from a helper that was
  asked about this probe, and each counts once.

A newcomer is reached at the `address` that it has signed, and not at the one that the datagram came from. A `Ping` of a peer is
answered at the address of the peer. So whoever sends a recording does not even get an answer. A recorded `Ping` or `Ack` is no
sign of life, as it is not later than the last one.

**What is left:** within 30 s, a recorded `ConnectRequest` can bring back a link that both sides have given up since. The next
`Ping` ends it again.

**What it needs:** clocks that agree, and tokens that do not repeat. Seed the engine with real random numbers.

---

## 5. Wire Protocol (Version 2)

All protocol messages are framed inside a single datagram with a maximum payload budget of
**`Gossip::MaxMessageSize = 1200` bytes** (safe under standard IPv4 and IPv6 path MTUs without UDP fragmentation).
All multi-byte integers are encoded in **little-endian byte order**. Only the octets of an IP address are in network order.

This is the format of the [proposal for version 2](proposals/wire-version-2.md).

### 5.1 Common 48-Byte Header

| Offset | Field | Size | |
| ---: | :--- | ---: | :--- |
| 0 | `version` | 1 | `Gossip::ProtocolVersion` (`2`). Any other value returns `TribeError::UnsupportedVersion` |
| 1 | `type` | 1 | Message type code (`Gossip::MessageType`). Unknown codes return `TribeError::InvalidMessage` |
| 2 | `key` | 1 | Number of the secret that signed the message, or 0 if it is [not signed](#41-signatures) |
| 3 | `flags` | 1 | 0. Anything else returns `TribeError::InvalidMessage`, as a later version gives it a meaning |
| 4 | `clusterId` | 4 | Cluster group identifier (`GroupID`). `MessageParser::parse(src, expectedCluster)` returns `TribeError::ClusterMismatch` for another one |
| 8 | `from` | 16 | The sender |
| 24 | `to` | 16 | The receiver, or 0 if the sender does not know its id: in a `ConnectRequest`, a `Broadcast` and the check of an entry point |
| 40 | `stamp` | 8 | When it was sent: microseconds since 1970, or 0 if the sender does not tell |

The ids in the header are part of each message, and are not repeated in its fields.

### 5.2 Primitive Encodings

- **`NodeID`** (16 bytes): `low[8]` + `high[8]`. **`NodeInfo`** (24 bytes): `id[NodeID]` + `gen[8]` (`uint64`).
- **`Address`**: `family[1]` (`4` = IPv4, `6` = IPv6) + `port[2]` (`uint16`) + `addr[4 or 16]`.
- **`Address?`**: the same, or only `family[1]` = `0` for no address.
- **`token`**: 8 bytes. An answer repeats the one of the `ConnectRequest`.
- **`reason`**: 1 byte (`JoinRefusal`): `1=Unauthorized, 2=Overloaded, 3=Forbidden,
  4=ClockSkew`. Others may follow.
- **`GossipItem`**: `kind[1]` (`1=Alive, 2=Suspect, 3=Dead, 4=Left`) + `node[NodeInfo]` + `from[NodeID]` + `address[Address?]`.
  `from` tells who reports it, and is only there for `Suspect` and `Dead`.
- **`GossipList`**: `count[1]` (`<= 8`) + `count * GossipItem`.
- **`PeerSample`**: `node[NodeInfo]` + `age[2]` (`uint16`) + `address[Address]`.
- **`SampleList`**: `count[1]` (`<= 4`) + `count * PeerSample`.

**More bytes after the last field are ignored.** So a field can be added at the end without a new version.

### 5.3 Message Types

| Type | Code | Fields after the header | Purpose |
| :--- | :--- | :--- | :--- |
| `ConnectRequest` | `0x01` | `gen[8]`, `token[8]`, `address[Address?]`, `toAddress[Address?]` | Explicit request to join receiver's active view. `address` is where others reach the sender, `toAddress` where the request was sent |
| `ConnectResponseAck` | `0x02` | `token[8]`, `gen[8]`, `peerCount[4]`, `capacity[4]`, `sample[SampleList]` | Join accepted, with a peer sample |
| `ConnectResponseRedirect` | `0x03` | `token[8]`, `reason[1]`, `altAddress[Address]` | Receiver at capacity: suggests another peer |
| `ConnectResponseRejected` | `0x04` | `token[8]`, `reason[1]`, `retryAfterMs[4]` | Join rejected. `retryAfterMs` is 0 for now: not said |
| `Ping` | `0x05` | `seqNo[4]`, `gen[8]`, `gossip[GossipList]`, `sample[SampleList]` | Direct liveness probe + piggybacked gossip & peer samples |
| `PingRequest` | `0x06` | `seqNo[4]`, `gen[8]`, `targetId[NodeID]`, `targetAddress[Address]`, `gossip[GossipList]` | Asks a helper to probe `targetId` at `targetAddress` |
| `Ack` | `0x07` | `seqNo[4]`, `gen[8]`, `gossip[GossipList]`, `sample[SampleList]` | Probe acknowledgement + piggybacked gossip & peer samples |
| `Nack` | `0x08` | `seqNo[4]`, `targetId[NodeID]` | Lifeguard negative ack when relay's probe to target timed out |
| `Leave` | `0x09` | `gen[8]` | Graceful voluntary departure of the sender |
| `Disconnect` | `0x0A` | `gen[8]`, `altAddress[Address]` | Sender made room for `altAddress` and no longer tracks the receiver |
| `RelayedAck` | `0x0B` | `seqNo[4]`, `responder[NodeInfo]`, `gossip[GossipList]` | A helper tells that `responder` has answered its probe |
| `Broadcast` | `0xFA` | `gen[8]` | Optional LAN discovery seed announcement |

`gen` is the incarnation of the sender.

---

## 6. Engine Integration Loop

A driver integrates `TribeEngine` using a single wakeup timer and a single datagram receive handler:

1. Construct the engine once with `makeTribeEngine(memManager, selfInfo, selfAddr, settings, rngSeed)`.
2. Tell the time with `engine.setClock(nowMs, wallMs)`, now and with each batch of datagrams, and register the entry points with
   `engine.addBootstrap(address, nowMs)`.
3. On each received datagram:
   - Check its signature and read it with `seal.open(datagram, wallTimeUs)`.
   - Pass what it returns to `engine.onMessage(nowMs, srcAddr, opened)`.
   - Write emitted `StepOutput::directives` (`SendDatagram`) with `seal.close(message, wallTimeUs, buffer)`, send them, and handle `StepOutput::events` (`PeerJoined`,
     `PeerSuspected`, `PeerRefuted`, `PeerDead`, `PeerLeft`, `PeerRemoved`, `SelfRefuted`).
   - Re-arm the single timer to `engine.nextDeadlineMs()`.
4. When the timer fires at `nowMs`, call `engine.onTick(nowMs)`, process `StepOutput`, and re-arm to
   `engine.nextDeadlineMs()`.
5. On graceful shutdown, call `engine.leave(nowMs)` and transmit the returned `LeaveMessage` directives before
   closing the socket. One step tells 32 peers: while `engine.nextDeadlineMs()` is not `none`, call `engine.onTick(nowMs)`
   for the next ones.

A step has room for 32 datagrams and 18 events. **If there is more to do, the next deadline has already come**, and `onTick`
goes on with the rest, such as when many peers die at once. So call it again whenever the deadline is not in the future.

### 6.1 Metrics

`engine.stats()` returns numbers for monitoring. It looks at all members, so ask every few seconds and not in each step.
`tribe_peer` logs them as `[STATS]` every `--stats-interval-ms`, next to what the socket did (`[NET]`).

With `--telemetry http://127.0.0.1:4318` it also sends them to an OpenTelemetry collector on the same computer, through
[libmetriq](https://github.com/abbyssoul/libmetriq), every 15 s or `--telemetry-interval`. The names there begin with
`tribe_peer.`, such as `tribe_peer.members`, or `tribe_peer.peers` with the `event` `died`. `tribe_peer.loop.delay` and
`tribe_peer.loop.stalled` tell how long datagrams wait for the thread of the peer: if that nears the ACK timeout, others
suspect it. Each peer makes about 57 series, so let only some peers of a large cluster send them.

| Now | Meaning |
| --- | --- |
| `members`, `suspects`, `seeds` | Peers in the view, those of them that did not answer, and addresses that could become peers |
| `rumorsWaiting`, `tombstones` | Rumors that are still sent along, and peers that are remembered as gone |
| `localHealthMultiplier` | 0 is healthy. The higher, the slower this node itself is |

| Since the start | Meaning |
| --- | --- |
| `probes` | Peers that were probed in their turn |
| `probesUnanswered`, `probesFailed` | No answer in time, and no answer through other peers either |
| `probesLate` | The peer itself answered later. If it grows, a computer is overloaded, or `ackTimeoutMs` is below the round trip |
| `requestsIgnored` | Requests to probe for others that were too old to be of use. If it grows, this node or its computer is overloaded |
| `joined`, `died`, `left`, `released` | Changes of the view. `members` = `joined` - `died` - `left` - `released` |
| `suspected`, `refuted` | Peers that became suspects, and those that turned out to be alive |
| `selfRefuted` | How often others suspected this node. If it grows, this node or its network is too slow |
| `joinsSentOn` | Newcomers that were sent to another node, or turned away |
| `untrusted` | Messages that the driver passed on with `SenderTrust::Untrusted` |
| `fromFuture` | Claims that were ignored, as their `gen` lies in the future. If it grows, a clock is wrong, here or elsewhere |
| `misdirected` | Messages for another node. Somebody sends recordings, or others use an address that this node does not know: see `addOwnAddress()` |
| `notAsked` | Answers that nobody waits for. Some come late on a slow network |
| `rumorsDisplaced` | Rumors that made room for newer ones too early. If it grows, raise `maxGossipEntries` |
| `outputLost` | Output that did not fit into a step. Anything but 0 is a fault of the engine: please report it |

| `Seal::counters()` | Datagrams that were refused |
| --- | --- |
| `notSigned` | Somebody has no secret |
| `unknownKey` | Signed with a secret that this node does not have. If it grows after a change of the secret, a node was forgotten |
| `wrongSignature` | Changed on the way, or from somebody with another secret |
| `wrongTime` | Sent more than `maxClockSkewMs` ago, or in the future. A clock is wrong, or somebody sends recordings |
| `undecodable` | Not a message, or one of another version or cluster |
