# libtribe Protocol Specification (v1)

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
3. **Persistent Bootstrap Table (`bootstraps`, capacity `MaxBootstraps`)**: operator-configured bootstrap endpoints
   registered via `TribeEngine::addBootstrap()`. Unlike ephemeral passive seeds, bootstrap endpoints are never
   permanently forgotten on join promotion or retry exhaustion. While `members.size() >= targetPeers`, they generate
   **zero** network traffic; whenever `members.size() < targetPeers` (including full isolation), missing bootstrap
   endpoints are re-probed with capped exponential backoff (`seedRetryMs` up to `maxBootstrapBackoffMs`). Self
   addresses are ignored automatically so all cluster nodes can share symmetric bootstrap lists.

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
  (`targetPeers == maxPeers`), or when joining is not allowed, it redirects (`ConnectResponseRedirect` pointing to the
  healthiest, least-loaded active peer when `allowedRedirect` is enabled) or rejects (`ConnectResponseRejected`).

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

A member that sends `ConnectRequest` again has missed the answer, and gets it again even if the node is full.

---

## 2. Membership Model and State Transitions

### 2.1 Node Identity and Incarnation

Each node is identified by `NodeInfo`:

- `id` (`NodeID`, `uint32`): logical identifier of the node (`0` is reserved / wildcard target).
- `gen` (`uint32`): monotonically increasing **incarnation number** owned solely by the node itself.

Only the node itself may increment its own `gen`. Higher `gen` always supersedes lower `gen` for the same `NodeID`.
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
   - If `T` replies with `AckMessage`, the relay forwards an `AckMessage` back to the originator.
   - If `T` does not reply before the relay's `effectiveAckTimeoutMs()`, the relay sends an explicit **`NackMessage`**
     back to the originator.
4. **End of indirect phase**: If no `AckMessage` arrives by the indirect deadline, the originator marks `T` as
   `Suspected`. If **fewer than all expected `NackMessage`s** arrived from healthy relays, the originator infers its
   own network or CPU may be congested and **increments its Local Health Multiplier (LHM)**.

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
T_min = suspicionMult * probeIntervalMs * ceil(log2(N + 1))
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

### 4.1 Transport-Layer `SenderTrust`

Consistent with the Sans-IO principle, cryptographic authentication (e.g., HMAC-SHA256 over a shared cluster secret,
AEAD, or DTLS) lives in the application driver's transport envelope rather than hardcoding a single cipher suite
inside `libtribe`. After verifying the datagram's authentication tag and cluster ID, the driver passes
`SenderTrust` into `TribeEngine::onMessage`:

- `SenderTrust::Untrusted`: sender did **not** present valid cryptographic proof of cluster membership (or transport
  authentication is disabled/unverified).
- `SenderTrust::ClusterMember`: driver cryptographically verified that the sender belongs to this cluster.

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

---

## 5. Wire Protocol (Version 1)

All protocol messages are framed inside a single datagram with a maximum payload budget of
**`Gossip::MaxMessageSize = 1200` bytes** (safe under standard IPv4 and IPv6 path MTUs without UDP fragmentation).
All multi-byte integers are encoded in **little-endian byte order**. Only the octets of an IP address are in network order.

### 5.1 Common 6-Byte Header

Every datagram begins with a fixed 6-byte header (`MessageHeader`):

```
 0               1               2               3               4               5
+---------------+---------------+---------------+---------------+---------------+---------------+
|  version (1B) |   type (1B)   |                     clusterId (4B, uint32)                    |
+---------------+---------------+---------------+---------------+---------------+---------------+
```

- `version`: must equal `Gossip::ProtocolVersion` (`1`). Any other value returns `TribeError::UnsupportedVersion`.
- `type`: message type code (`Gossip::MessageType`, `0x01`..`0x0A` and `0xFA`). Unknown codes return `TribeError::InvalidMessage`.
- `clusterId`: 32-bit cluster group identifier (`GroupID`). When `MessageParser::parse(src, expectedCluster)` is
  supplied a non-zero `expectedCluster`, mismatches return `TribeError::ClusterMismatch` before parsing the payload.

### 5.2 Primitive Encodings

- **`NodeInfo`** (8 bytes): `id[4]` (`uint32`) + `gen[4]` (`uint32`).
- **`Address`**: `family[1]` (`4` = IPv4, `6` = IPv6; an empty address is not valid) + `port[2]` (`uint16`) + `addr[4 or 16]`.
- **`Bytes` (`token`, `auth`, `etag`)**: `len[2]` (`uint16`) + `data[len]`.
- **`Error`**: `domain[8]` (`uint64`) + `code[8]` (`uint64`) + `tag[Bytes]`.
- **`GossipItem`**: `kind[1]` (`1=Alive, 2=Suspect, 3=Dead, 4=Left`) + `node[NodeInfo]` + `from[4]` (`NodeID`) +
  `address[Address]`.
- **`GossipList`**: `count[1]` (`<= 8`) + `count * GossipItem`.
- **`PeerSample`**: `node[NodeInfo]` + `address[Address]` + `age[2]` (`uint16`).
- **`SampleList`**: `count[1]` (`<= 4`) + `count * PeerSample`.

### 5.3 Message Types

| Type | Code | Payload Fields (after 6-byte header) | Purpose |
| :--- | :--- | :--- | :--- |
| `ConnectRequest` | `0x01` | `nodeInfo[NodeInfo]`, `token[Bytes]`, `auth[Bytes]` | Explicit request to join receiver's active view |
| `ConnectResponseAck` | `0x02` | `token[Bytes]`, `self[NodeInfo]`, `peerCount[4]`, `capacity[4]`, `sample[SampleList]` | Join accepted; echoes `token` + peer sample |
| `ConnectResponseRedirect` | `0x03` | `altAddress[Address]`, `reason[Error]` | Receiver at capacity; suggests healthier/less-loaded peer |
| `ConnectResponseRejected` | `0x04` | `reason[Error]` | Join rejected with structured error |
| `Ping` | `0x05` | `seqNo[4]`, `origin[NodeInfo]`, `targetId[4]`, `gossip[GossipList]`, `sample[SampleList]` | Direct liveness probe + piggybacked gossip & peer samples |
| `PingRequest` | `0x06` | `seqNo[4]`, `origin[NodeInfo]`, `targetId[4]`, `targetAddress[Address]`, `gossip[GossipList]` | Indirect probe request routed via relay to `targetAddress` |
| `Ack` | `0x07` | `seqNo[4]`, `responder[NodeInfo]`, `gossip[GossipList]`, `sample[SampleList]` | Probe acknowledgement + piggybacked gossip & peer samples |
| `Nack` | `0x08` | `seqNo[4]`, `targetId[4]` | Lifeguard negative ack when relay's probe to target timed out |
| `Leave` | `0x09` | `nodeInfo[NodeInfo]`, `token[Bytes]` | Graceful voluntary departure notification |
| `Disconnect` | `0x0A` | `nodeInfo[NodeInfo]`, `altAddress[Address]` | Sender made room for `altAddress` and no longer tracks the receiver |
| `Broadcast` | `0xFA` | `nodeInfo[NodeInfo]` | Optional LAN discovery seed announcement |

---

## 6. Engine Integration Loop

A driver integrates `TribeEngine` using a single wakeup timer and a single datagram receive handler:

1. Construct the engine once with `makeTribeEngine(memManager, selfInfo, selfAddr, settings, rngSeed)`.
2. Register initial bootstrap seeds with `engine.addSeed(seedAddr, nowMs)`.
3. On each received datagram:
   - Verify transport framing / HMAC (if configured) to obtain `SenderTrust` and inner payload.
   - Parse the payload with `MessageParser::parse(reader, clusterId)`.
   - Call `engine.onMessage(nowMs, srcAddr, msg, trust)`.
   - Execute emitted `StepOutput::directives` (`SendDatagram`) and handle `StepOutput::events` (`PeerJoined`,
     `PeerSuspected`, `PeerRefuted`, `PeerDead`, `PeerLeft`, `PeerRemoved`, `SelfRefuted`).
   - Re-arm the single timer to `engine.nextDeadlineMs()`.
4. When the timer fires at `nowMs`, call `engine.onTick(nowMs)`, process `StepOutput`, and re-arm to
   `engine.nextDeadlineMs()`.
5. On graceful shutdown, call `engine.leave(nowMs)` and transmit the returned `LeaveMessage` directives before
   closing the socket.
