# Proposal: version 2 of the wire format

**Status:** agreed on 1 January 2027, with all four [decisions](#decisions). The library part is built: the
[format](#after-step-1), [generations as times](#after-step-2), [signatures](#after-step-3) and [the rules against
recordings](#after-step-4). [The protocol](../protocol.md#5-wire-protocol-version-2) describes it, and
[`tribe_peer`](#after-step-5) uses all of it. [A million simulated nodes](#step-6-first-half-a-million-simulated-nodes) passed, and the
proof with real computers is [still to do](#steps). It is step 6 of the [plan for
1,000,000 peers](../scaling-to-1m.md#6-version-2-of-the-wire-format). [Encryption between
peers](#later-a-channel-for-each-pair) can follow without another break.

Version 1 finds dead peers and lets a cluster grow, but it believes too much: who a message is from, when it was sent,
and how new a claim is. Version 2 closes that in one change, as each of its parts breaks compatibility.

## In short

- **Ids have 128 bits** and are random. Nobody has to assign them.
- **The library signs messages.** Today each application has to copy that from our example.
- **Each message says who sent it, to whom, and when.** A recording is worth nothing after 15 s, and little before.
- **A generation is a time,** and one from the future is ignored. So no claim can lock a node out.
- **The secret can be changed** while the cluster runs.
- **The price:** 438 instead of 294 bytes/s for a node at rest, and clocks that agree within 15 s.

## What is wrong today

**All of it is fixed since.** Tried on 1 January 2027 with a throwaway program and the engine at 74a314a. Only the
number of pairs is calculated, and the last row comes from reading the code:

| Weakness | What happens | Who can do it |
| --- | --- | --- |
| Ids have 32 bits | 1,000,000 random ids have about 116 pairs. The node with the higher generation takes the place of the other | Chance |
| A recorded join request stays valid | A peer that is gone is held again, **at the address of whoever sent the recording**, as soon as its tombstone is over (30 s) | Anybody who can record one datagram |
| A recorded `Disconnect` stays valid | It cuts the link again after both peers have linked anew | The same |
| `Leave` names any node | Peer 3 says that peer 2 leaves, and peer 2 is removed | Any member |
| `Dead` with the highest generation ([fixed](#after-step-2)) | The victim's own generation wraps to 0. A holder turns it away for 30 s, and for 30 s more with each further message | Any member, also by mistake |
| Answers to a join request | `Redirect` and `Rejected` do not repeat its token, so old ones are believed. `tribe_peer` also makes the same tokens after each restart, as their seed is made from its id and port | Anybody who can record |

## What it protects against, and what not

| | Version 2 |
| --- | --- |
| Outsiders who send, change, record or repeat datagrams | Yes |
| Accidents: equal ids, a wrong clock, a copied virtual machine | Yes, or they are reported |
| Members that lie on purpose | **No.** All members share one secret, so each can sign for any other |
| Outsiders who read along | **No.** Messages are signed, not encrypted |
| Outsiders who send so much that the network or processor is full | No |

Keys for each node would change the last rows, but not all of it: see [A channel for each
pair](#later-a-channel-for-each-pair).

## The format

Little-endian, and at most 1,200 bytes, as now.

### Header, 48 bytes

| Field | Bytes | |
| --- | --- | --- |
| `version` | 1 | 2 |
| `type` | 1 | As now, and `RelayedAck` (`0x0B`) |
| `key` | 1 | Which secret signed it. 0: not signed |
| `flags` | 1 | 0. Whoever receives something else ignores the message |
| `clusterId` | 4 | |
| `from` | 16 | The sender. Never repeated in the message, so the two can not differ |
| `to` | 16 | The receiver. 0 if its id is not known yet: in a `ConnectRequest` and the check of an entry point |
| `stamp` | 8 | When it was sent: microseconds since 1970. Each message of a sender has a higher one than the last |

After the message follow the first **16 bytes of its HMAC-SHA256**, over all before them. RFC 2104 allows half of a tag,
and 128 bits can not be guessed.

### Messages

`gen` has 64 bits now. Only what changes:

| Message | Change |
| --- | --- |
| `ConnectRequest` | `gen`, `token[8]`, `address`, `toAddress`. `auth` was never used and goes |
| `ConnectResponseAck` | `token[8]`, `gen`, and the rest as now |
| `Redirect`, `Rejected` | Begin with the `token`. The reason is 1 byte and not an `Error` with text. `Rejected` also has `retryAfterMs[4]` |
| `Ping`, `Ack` | `origin`, `responder` and `targetId` become `gen`: the header has the ids |
| `RelayedAck` | For the answer that a relay passes on: an `Ack` with the `id` and `gen` of the peer that was asked |
| `Leave`, `Disconnect` | Only about the sender. So nobody can say it for another by mistake |
| `GossipItem` | `from` only for `Suspect` and `Dead`, where it counts as a confirmation |

**Bytes after the known fields are allowed and ignored.** So a later version can add a field without breaking this one.

### What it costs

Calculated from the format, with IPv4, 3 samples in each message, no rumours, and the headers of IP, UDP and Ethernet:

| | Now, signed | 64-bit ids | **128-bit ids** |
| --- | --- | --- | --- |
| `Ping` and `Ack` together | 294 | 358 | **438** |
| A node at rest, one probe a second | 294 bytes/s | +22% | **+49%** |
| The longest `Ping`, with IPv6 | 436 | | **about 750 of 1,200** |

The simulator does not sign, so its 230 bytes/s have to be compared with 406. A view takes more memory too: a member has
224 bytes now. That is measured when it is built. An engine should stay [below 10
KiB](../scaling-to-1m.md#lessons-from-apsiod).

## The rules

### 1. Ids

The application makes a random id from the system's source of random numbers, and may keep it or make a new one at each
start. A new one is simplest: then a restart is a new node. `tribe_peer` does that, and no longer has the id 1 by
default.

**Two nodes with the same id** can still happen, when a virtual machine is copied with its files. A node that hears of
its own id at another address, with a generation that it never had, reports the event `IdentityConflict`. The
application decides what to do. Today such a message is ignored silently.

### 2. Time instead of memory

A message is accepted if its `stamp` is at most `maxClockSkewMs` (15 s) away from the receiver's own clock. That alone
needs no memory for each sender, which matters because strangers ask too. A stamp can also lie in the future, so a
recording lasts for 30 s at most. That is as long as tombstones are kept, so a dead peer does not come back while its
tombstone is there. `makeTribeEngine` refuses settings where tombstones end earlier. Only 32 tombstones fit by default:
when more peers die at once, one may be held again until the next probe of it fails.

**If the clock is set back,** a sender does not go on with stamps from the future. It begins anew with the right time as
soon as the last stamp is further ahead than `maxClockSkewMs`, as nobody accepted those anyway.

**What is left for the recording within that time:**

- `Ping`, `Ack`, `Nack`: harmless. They cause one more answer, sent to wherever the recording came from, or nothing.
  They must no longer count as a sign of life unless they answer a probe, or are newer than the last one from that peer.
- `Leave`, `Disconnect`: only accepted if they are newer than the message that made the link. With the rule before, two
  stamps are kept for each member, 16 bytes.
- `ConnectRequest`: only accepted by the node that it was meant for. `toAddress` is what the newcomer dialled, and has
  to be an address of the receiver. Behind a load balancer or a translated address, the application tells the engine the
  additional ones.
- Answers to it: the `token` has to be that of a request under way.

**The address of a peer is the one that it signed,** and no longer the one that the datagram came from. That is why
`ConnectRequest` has an `address`. Each node has to know at which address others reach it, which it needs for gossip
already.

### 3. Generations are times

A node begins with the current time in milliseconds. To refute a claim, it takes the next number, or the one after the
claim.

**Each node ignores whatever has a generation that lies more than `maxClockSkewMs` in the future.** So the worst that a
wrong claim can do is to push a generation ahead by 15 s. Until time has caught up, others may ignore the victim and
take it for dead. Then it joins again. 64 bits do not wrap.

A node that started with a wrong clock has no peers, as nobody accepts it. So it may take a new generation once its
clock is right.

### 4. The secret can be changed

The library holds up to two secrets, each with a number from 1 to 255. It accepts both and signs with one. To change it:

1. Give all nodes the new one as well.
2. Let them sign with the new one.
3. Take the old one away.

The number in the header tells which one to check, so each datagram is checked once. A node that has a secret ignores
what is not signed. Today it answers such a join request with `Rejected`. That ends: the newcomer could not check the
answer, and the node counts the attempt.

### 5. Come back later

`Rejected` can say when to ask again. The newcomer waits for that time and a random part on top. The format gets the
field now, as adding behaviour later is easy. Whether a full entry point should use it instead of `Redirect` is for the
simulator to decide: [without it](../scaling-to-1m.md#the-join-storm-at-the-entry-points), 1,000,000 nodes join within a
minute already.

A newcomer whose clock is wrong gets `Rejected` with the reason `ClockSkew`, and can tell its user by how much, as the
header has the time. Otherwise it would only see silence.

### 6. Signing in the library

A new class, `tribe::Seal`, signs and checks datagrams. It uses `HmacSha256` of libsolace, never allocates, and gets the
time from the application, so the library still has no clock and no socket:

```cpp
// To send
auto const datagram = seal.close(message, to, wallTimeUs, buffer);

// To receive
auto const opened = seal.open(datagram, wallTimeUs);   // message, from, to, stamp, or why it is refused
auto const step   = engine.onMessage(nowMs, source, *opened);
```

**Whoever has other protection,** such as DTLS, can leave it out and say itself whom it trusts, as now. `stats()` counts
what was refused, and why: wrong signature, unknown key, wrong time, meant for somebody else.

The secret itself never signs. `Seal` makes a key from it for this one purpose: the HMAC of a fixed text such as
`libtribe 2 sign`. So another use of the same secret later can not be confused with this one.

libsolace's `verify` only takes a whole tag. It needs a way to check the first 16 bytes, still in constant time.

### 7. Only who was asked can answer

An `Ack` already counts only if it comes from the peer that was asked. A `RelayedAck` or `Nack` has to come from a
helper that was asked about this probe, and each helper counts once. Today any member can send a `Nack`, and as often as
it likes.

## Later: a channel for each pair

Two peers that hold each other could agree on a key that only they know, so that A and B use another one than B and C.
It is not part of version 2, but fits into it.

### What it would stop

| | One secret (version 2) | Keys for each pair, no identities | Keys for each pair, **and the id is made from a node's own key** |
| --- | --- | --- | --- |
| An outsider reads along | No | Yes | Yes |
| An outsider repeats recordings | Yes, by time | Yes, by counting | Yes, by counting |
| A member reads what two others send | No | Only if it does not interfere | Yes |
| A member speaks for another node | No | No | **Yes** |
| Old recordings are read once the secret is known | No | Yes | Yes |
| A member lies about others: "C is dead" | No | No | **No** |
| A member joins with a thousand ids | No | No | **No** |

"Yes" means that it is stopped.

- **Diffie-Hellman alone does not tell with whom one agreed on a key.** A member that sits between A and B can agree
  with both, as it knows the secret too. So each node needs a lasting key pair, and its id has to be the hash of the
  public key. That is why ids have 128 bits.
- **Encryption proves who speaks, not that it is true.** Against lies there are other means: a node says itself that it
  lives, leaves or moves, and signs that. Nobody can sign that another one is dead, so before believing it, a holder
  asks the peer. We do that already when there is [reason for doubt](../scaling-to-1m.md#why-deaths-are-found-late).
- **Against many ids, somebody has to let nodes in one by one,** with a certificate or an invitation for each. Only then
  can a hostile member be excluded as well. With a shared secret it comes back under a new id.

### How

- **Joining is the handshake.** `ConnectRequest` and its `Ack` are two messages, and Noise has a pattern with two in
  which both sides prove their lasting key and the shared secret: `IXpsk2`. So entry points get no more messages. The
  `stamp` stays: it keeps a recorded first message from being used again.
- **Only real links need it.** A node that sends a newcomer on does not calculate anything, and a full one takes in 50 a
  second at most.
- **A link costs four operations on each side,** of 30 µs each on a notebook (X25519, OpenSSL 3.5). So 50 newcomers a
  second take 0.6% of a core. Encrypting a `Ping` takes less than a microsecond.
- **Messages get shorter:** the key stands for both ids, and a counter for the stamp. Ping and `Ack` would take 374
  bytes and not 438.
- **Strangers still use the shared secret:** a helper that asks for somebody else, holders that tell each other, and the
  check of an entry point. These stay signed, and readable.
- **Memory:** two keys, counters and a list of the last ones seen, some 150 bytes for each member (estimated).
- **No cryptography of our own.** libsolace has hashes only. X25519 and ChaCha20-Poly1305 should come from a library
  that many have reviewed, and that does not allocate. libsodium is the first to look at.

### What version 2 does for it now

Ids of 128 bits, unknown message types that are ignored, room at the end of messages for the public keys, and a key for
each purpose. Nodes that demand channels must then refuse links without one, or an attacker simply asks for the old way.

### What QUIC does

QUIC needs **one round trip**, and not three messages before the first data: the client sends its keys, the server
answers with its own and its certificate, and the client sends data together with its last handshake message. Our join
takes one round trip as well, and both sides prove who they are in it.

With a server that it has talked to before, a client can send data **in its very first message** (0-RTT). But who
records that message can send it again, so RFC 9001 calls it the most effective defence to turn that off. Here, a first
message could carry encrypted data if the peer's public key is known already. We do not need it: only joining would be
faster.

| From QUIC | For channels |
| --- | --- |
| Before an address is proven, a server sends it at most 3 times as many bytes as it got | The longest `Ack` of a join is below 3 times the request. Keep that, or somebody can use us to flood others |
| A busy server can first send a token that the client has to repeat, and keeps nothing until then (`Retry`) | We [left out](#what-was-left-out) such a question, as it doubles the messages. **Only under load** it costs nothing else, and protects the processor from key exchanges |
| One bit in the header tells that the next key is used | `key` in our header does that |
| A connection has a number of its own, so it survives a new address | The number of a channel can do the same for a peer that moves |

## What we learned from others

**[orishu](https://github.com/abbyssoul/orishu-kagami)** has SWIM too, over QUIC with certificates on both sides. Each
worker knows all others, for clusters up to 10,000. **[libp2p](https://github.com/libp2p/specs)** is a collection of
parts for open networks: connections, identities, a distributed table to find peers, and messages to groups. It has no
detection of failures as SWIM has.

| From | Lesson | Here |
| --- | --- | --- |
| orishu | Only the node itself can say that it leaves | In version 2 |
| orishu | An answer counts only from who was asked, and once | In version 2, [rule 7](#7-only-who-was-asked-can-answer) |
| orishu | A generation must never wrap | In version 2, as a time |
| orishu | To die is not the same as to be excluded. An exclusion stays until somebody lifts it | Needs keys for each node |
| orishu | Who joins checks whom it talks to, before it shows its secret | Our secret is never sent, only used to sign |
| libp2p | The id is made from the public key, so no one has to vouch for it | With channels |
| libp2p | A node signs its own addresses, with a number that grows. The time will do as that number | The `stamp`. Passing signed addresses on needs keys for each node |
| libp2p | Some places in a view are kept for peers that one chose oneself, so that newcomers can not surround a node | **Open.** Newcomers can replace all our peers within a second. No change of the format, so it can be tried in the simulator |
| libp2p | Signatures name their purpose | In version 2, [a key for each purpose](#6-signing-in-the-library) |
| libp2p | Peers are scored by what they do | Not now. It is hard to tune, and pays off where anybody can join |

## What was left out

- **A hop count in `ConnectRequest`.** The plan said that step 4 needs it. Step 4 is done without.
- **A list of messages seen lately.** An entry point would need tens of thousands of places, and somebody could fill
  them.
- **Counters without a clock.** They have to survive a restart, and a receiver knows none of a stranger.
- **A question back to each newcomer,** to prove that it is there. It doubles the messages at the entry points, which
  are at 4,928 of 5,000 a second now.
- **Clocks that correct each other.** Nodes would follow each other anywhere, as none of them is right.
- **Both versions at the same time.** We know of nobody who runs version 1. A node ignores the other version, and counts
  it.

## Decisions

All agreed as proposed, on 1 January 2027.

1. **128 or 64 bits for ids?** *Proposed: 128.* For chance alone, 64 are enough: a cluster of 1,000,000 has an equal
   pair once in 37 million. They would save 80 bytes/s for each node. 128 can hold a UUID, or later the hash of a node's
   own key, which 64 can not do safely. To widen ids again would break everything once more.
2. **May we depend on clocks?** *Proposed: yes, within 15 s.* Servers have NTP. A small device without a clock has to
   ask for the time before it joins. Without clocks, we would need the question back to each newcomer.
3. **Does signing belong into the library?** *Proposed: yes, and optional.* It changes the rule that libtribe does no
   cryptography. But protection against recordings is made of both parts, and is too easy to get wrong when everybody
   copies it.
4. **Is one secret for all members enough for now?** *Proposed: yes.* Keys for each node [come
   later](#later-a-channel-for-each-pair).

## Steps

Each one ends with all tests, the fuzzers and `make scale-gates` passing:

1. **Format ([done](#after-step-1)):** wider ids and generations, the new header, no new rules. In the simulator, all
   but bytes and memory should stay as it is. Measure both.
2. **Generations as times ([done](#after-step-2)).** From here on, each row of [What is wrong
   today](#what-is-wrong-today) gets a test, in the step that closes it.
3. **`Seal` ([done](#after-step-3)),** with tests that change each byte of a datagram, and a fuzzer of its own.
4. **Who, to whom and when ([done](#after-step-4)):** the rules for stamps, tokens, addresses and helpers. The simulator
   gets clocks that differ, and a recorder that repeats datagrams. New gates: no dead peer comes back, and no link is
   cut by a recording.
5. **`tribe_peer` ([done](#after-step-5)):** random ids, two secrets, and the new counters in its metrics. A change of
   the secret while `verify_cluster.py` runs, without a false death.
6. **Prove it:** 1,000,000 simulated nodes again, with joining, deaths, churn and 1% loss. Then 100,000 on real
   computers, where signing and longer messages cost something. Accept it if the busiest entry point stays below 5,000
   messages/s, and a signed `Ping` takes at most 10% more processor cycles than now.
7. **Channels,** if wanted, as a proposal of their own.

### Step 6, first half: a million simulated nodes

Run on 1 January 2027 with `tribe_sim` and its default seed, one run each, 4 entry points. 5 and 3 minutes on a notebook, 12.4
GiB.

| | All join within 60 s, then 1% die at once | All join within 20 s, with 1% loss, a delay of 50 ms, and 0.02% that leave or return each second |
| --- | --- | --- |
| Healthy peers declared dead | **0** | **0** |
| Busiest entry point while joining | **4,907 messages/s** (limit: 5,000) | 13,339, as three times as many join each second |
| In the largest cluster at the end | all 990,000 | all but 16 of 993,036, and all but 42 twenty seconds earlier |
| A death is found after (median, 99%) | 7.0 s, 12.6 s | 7.0 s, 12.0 s to 13.1 s |
| Links to dead nodes | 0.01% after 15 s | 0.14%, as nodes die all the time |
| Traffic of a node at the end, not signed | 410 bytes/s | 450 bytes/s |

The few nodes outside had lost messages while they joined. Each node checks every few minutes that it is still in the cluster,
so they would find back later than these runs lasted.

**A signed `Ping` is within the limit, but only just.** Reading ids in one piece, and looking up the peer of each rumour once
instead of two or three times, made up for the checks of step 4. In three measurements, each the median of 5 runs, a `Ping`
with 8 rumours took 6.5%, 8.0% and 10.3% more cycles than in version 1, and 7.2% to 8.5% without rumours. 10% are allowed. The
behaviour did not change: seven scenarios give the same numbers as before.

**Still to do:** 100,000 peers on real computers. The simulator does not sign, and does not know what a message costs.

### Step 6, second half: the plan for 100,000 real peers

[Half of it has run](#what-the-first-runs-showed). These limits were written down before, so that the result can not choose them.

Five computers in one network of 1 Gb/s: two small ARM boards with 20,000 peers each, two servers with 10,000 each, which have
other work to do, and a notebook with 40,000. Every peer has its own UDP socket, and all messages are signed. `tribe_swarm` runs
them, with views of 16, or 8 on the servers. There are 4 entry points, and none of them on a server: connection
tracking would fill up there.

1. **Look first, change nothing:** clocks within 1 s and synchronized, free memory, socket buffers of 4 MiB, the wired
   network in use, and no old run. A computer that is not ready stops everything.
2. **1,000 and then 10,000 peers.** Go on only without a false death and with all joined.
3. **100,000 that join within 30 s,** then 100,000 within 10 s, which is the hardest part. 1% die at once 30 s to 40 s later.
4. **Version 1 in the same hour,** with the same numbers, then version 2 again. So the comparison does not depend on
   what else the computers do that day, and two runs of version 2 show how much results vary.

| Measured | Accepted if | Version 1 on 29 December 2026 |
| --- | --- | --- |
| Joined | all 100,000, at most 5 s after the last one started | all, at once |
| Healthy peers declared dead | 0 | 0 |
| A death is found after (median, 99%) | 8 s, 15 s | 6.6 s to 6.8 s, 11 s to 13.5 s |
| Datagrams lost in full sockets | 0 | 0 |
| Messages refused: signature, clock, or for another peer | 0 | not counted |
| Busiest entry point while joining | below 5,000 messages/s | not compared |
| Traffic at rest | at most 1.6 times that of version 1 in the same hour | 320 to 330 Mbit/s together |
| Processor time per message, on each computer | at most 10% more than version 1 in the same hour | |

**It stops by itself** when a computer has less than 2 to 4 GiB of free memory, or tracks 200,000 connections. Each program
also has a time limit, so it ends even if the notebook loses its connection. Nothing needs root, and no setting is changed.

**What it does not show:** other networks than a fast local one, losses, and computers that differ in time. The simulator and the
tests cover those.

### What the first runs showed

On 1 January 2027, 1,000, 10,000 and 100,000 peers that joined within 30 s passed. The first run that joined within 10 s was
disturbed after 51 s and stopped early, so version 1 and the second run of version 2 are missing. Step 6 is **not finished**.

| | Within 30 s | Within 10 s, until it was disturbed |
| --- | --- | --- |
| Joined | all 100,000 | all 100,000 |
| Healthy peers declared dead | 0 | 0 |
| A death is found after (median, 99%) | 6.7 s to 6.9 s, 11.5 s to 12.6 s | 6.6 s to 6.8 s, 12.4 s to 12.9 s (whole run) |
| Lost in full sockets, or refused | 0 | 0 |
| Busiest entry point while joining | 1,076 messages/s | 3,054 messages/s |
| Traffic at the end, sent and received | 562 Mbit/s together | |

- **Traffic is probably above the limit.** 562 Mbit/s is 1.7 times the 320 to 330 Mbit/s of version 1 in December. Only a run
  of version 1 in the same hour can decide that.
- **Processor time is undecided,** for the same reason.

**The disturbance:** most likely a build on the notebook, which ran 40% of all peers. It began 51 s after the start, and they
got up to 0.4 s late. The network adapter counted 33,676 missed packets that evening, but not when. Within 20 s the peers everywhere suspected about 110,000 healthy ones in 5 s, and
messages rose from 200,000/s to 480,000/s. 614 times a healthy peer was declared dead before the first program stopped.
It did not calm down while the build went on. 8% to 20% of all messages were lost then, before they got to a socket. The kernel
of the notebook counts such losses in `/proc/net/softnet_stat`, which `tribe_swarm` does not read. In the simulator such a storm
[can go on for ever](../scaling-to-1m.md#one-slow-computer), in version 1 most likely too, as the probes are the same.

**The stop was not enough.** The programs on the servers ended at 200,000 tracked connections, but the other computers still sent
to them. So both tables filled up (262,144) and dropped packets for some seconds. Whoever runs this again has to stop all
computers as soon as one stops, and needs a quiet notebook.

### After step 5

`tribe_peer` takes a random id, and reads and writes ids as hexadecimal numbers. It reads its secrets from the config
file, and again when it gets `SIGHUP`. So the secret can be [changed](../../README.md#examples) without a restart.
`verify_cluster.py --secret-change` does that with three real peers, one after the other, and nobody is declared dead or
misunderstood. If the first step is left out, two of the three lose peers, as the test notices.

A number that is used again for another secret is refused, because other nodes would take it for the old one.

### After step 4

All rules are built, as the protocol tells in [Recorded datagrams](../protocol.md#44-recorded-datagrams). Each of 22
faults that were put into them on purpose is found by a test.

**What a recorder can do to a cluster.** The simulator has one now (`--replay`), which needs no secret. 10,000 nodes,
10% die after 30 s, and half of all messages are sent again within 30 s. One run each:

| | Without the rules | With them | No recorder |
| --- | --- | --- | --- |
| Healthy peers declared dead in 120 s | **9,398** | **0** | 0 |
| Links to dead nodes, 30 s and 60 s after the deaths | 1.5%, 0.36% | 0.18%, 0% | 0.11%, 0% |
| One-sided links after 60 s and 90 s | 9.3%, 4.6% | 0.03%, 0% | 0%, 0% |
| Traffic of a node at the end | 526 bytes/s | 459 | 408 |

`make scale-gates` checks that, with three seeds.

**Clocks that differ too much do less harm than [after step 2](#after-step-2).** Nobody is declared dead wrongly any
more, as nobody accepts such a node in the first place. 5,000 nodes, of which 0.1% leave or return each second:

| Clocks differ by up to | 14 s | 20 s | 30 s | 60 s |
| --- | --- | --- | --- | --- |
| Healthy peers declared dead in 120 s | 0 | 0 | 0 | 0 |
| Can not join at the end | 0 | 0 | 2 of 4,592 | 48 of 4,592 |

A node that is refused gets the event `ClockRefused`, which tells by how much the clocks differ. It believes that answer
although its time is wrong too, as it has the token of its request.

**The checks cost something:** a signed `Ping` with 8 rumours and its `Ack` take 12,300 cycles, 14% more than in version
1, and 9,300 without rumours (6%). That is above the 10% that step 6 allows. An engine takes 13.1 KB.

Two things were found on the way. A refusal was believed twice. And a check against old `Leave` messages is only needed
when there are more departed nodes than tombstones, as who comes back has a higher generation. It stays for that case.

### After step 3

`tribe::Seal` signs and checks datagrams as described above, with two secrets. Its tests change each bit and each length
of a datagram, and compare one with what another implementation (Python) makes. Each of 13 faults that were put into it
on purpose is found by them. A new fuzzer checks that nothing gets past a member without the secret: 2.6 million runs
found nothing. `tribe_peer` and the load tools use it, and `tribe_peer` has one secret for now.

What is different from the plan: `Seal` compares the 16 bytes itself, so libsolace did not have to change. `open()` gets
no time yet, as the time of a datagram is checked with step 4.

| | Version 1 | After step 1 | Now |
| --- | --- | --- | --- |
| Cycles for a signed `Ping` with 8 rumours and its `Ack`, median of 3 | 10,800 | 13,000 | **11,900, 10% more than version 1** |
| The same without rumours | 8,700 | 9,700 | 9,100, 4% more |
| An engine with default settings | 10.0 KB | 13.9 KB | **12.6 KB** |
| A node at rest, signed (calculated) | 294 bytes/s | 472 | 440 |

- **Most of the time came from clearing memory:** each step began with 29 KB of zeros for its output, of which a `Ping`
  needs 1 KB. That was so in version 1 too, with 16 KB.
- **An engine is still above 10 KiB.** Of the 2.6 KB more than in version 1, half are in the table of 32 rumours, which
  grew from 40 to 80 bytes each.

### After step 2

Built on 1 January 2027. The application tells the engine the time with `setClock()`, which also works without
signatures. The lockout is gone, and a test for each way to believe a wrong generation fails if its check is taken out.
Without wrong claims nothing changed: the simulator gives the same numbers as after step 1.

**What happens if clocks differ by more than the 15 s?** 5,000 simulated nodes, of which 0.1% leave or return each
second, one run each:

| Clocks differ by up to | 14 s | 30 s | 60 s | 120 s |
| --- | --- | --- | --- | --- |
| Healthy peers declared dead in the first 40 s | 0 | 0 | 65 | 384 |
| From 80 to 120 s | 0 | 0 | 0 | 5 |
| Joined at the end | all | all but 2 | all but 1 | all but 1 |

A node that just started seems to come from the future for those whose clock is behind. They ignore it, and it declares
them dead. This ends by itself as its generation grows old. It will be stricter with step 4, as each message has a time
then.

### After step 1

Built on 1 January 2027. The cluster behaves exactly as before: in seven scenarios (joining, deaths, loss, a partition,
churn, too much load, and large views), the simulator gave the same numbers for the same seeds, except for bytes. All
tests and `make scale-gates` pass, and 4.6 million runs of the fuzzers found nothing.

| | Before | Now |
| --- | --- | --- |
| A node at rest, without signatures | 231 bytes/s | 408 (406 were calculated) |
| A member in the view | 224 bytes | 280 |
| An engine with default settings, all included | 10.0 KB | **13.9 KB** |
| Cycles for a signed `Ping` with 8 rumours and its `Ack`, median of 3 | 10,800 | **13,000, 20% more** |
| The same without rumours | 8,700 | 9,700, 12% more |

- **Both are above what we wanted:** an engine below 10 KiB, and 10% more cycles. Ids are stored more often than needed,
  such as in the lists of confirmations and rumours. 1,000,000 nodes in the simulator now need 14 GB.
- **A third of the added time in the program is hashing,** as there is more to sign. It gets less with a tag of 16
  instead of 32 bytes. The rest is mostly copying and clearing larger structures. That is for step 3, which changes how
  messages are written and read.

Ask somebody else to review `Seal` and the rules for stamps before a release.
