# libtribe [![C++ standard][c++-standard-shield]][c++-standard-link] [![License][license-shield]][license-link]

[c++-standard-shield]: https://img.shields.io/badge/c%2B%2B-23-blue.svg
[c++-standard-link]: https://en.wikipedia.org/wiki/C%2B%2B#Standardization
[license-shield]: https://img.shields.io/badge/License-Apache%202.0-blue.svg
[license-link]: https://opensource.org/licenses/Apache-2.0

Sans-IO C++23 library for **Partial-View SWIM + Lifeguard** Group Membership and Failure Detection.

> library: a collection of types, functions, classes, etc. implementing a set of facilities (abstractions) meant
> to be potentially used as part of more than one program. From
> [C++ Core Guidelines Glossary](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#glossary)

`libtribe` implements a modern **partial-view** SWIM membership engine informed by
[SWIM](https://research.cs.cornell.edu/projects/Quicksilver/public_pdfs/SWIM.pdf),
[HashiCorp Lifeguard](https://arxiv.org/abs/1707.00788), Uber Ringpop, Apple `swift-cluster-membership`, and
HyParView/Cyclon:

- **Partial-view by design**: bounded active view (`maxPeers`) with outbound headroom (`targetPeers <= maxPeers`),
  bounded passive view (`maxSeeds`), edge splitting for newcomers, capacity redirects, and Cyclon-style peer sampling.
- **Lifeguard failure detection**: Local Health Multiplier (`LHM`), indirect `PingReq` relays with explicit `Nack`,
  Dogpile logarithmic suspicion timeouts, Buddy System fast refutation, and Ringpop anti-zombie tombstones.
- **Security-aware unknown-peer probing**: transport-verified `SenderTrust` allows authenticated non-member peers to
  receive `Ack` without mutating the receiver's active view, while silently dropping untrusted traffic.
- **Strictly Sans-IO & zero hot-path allocation**: no sockets, threads, clocks, or hidden config I/O inside the
  library; all containers are fixed-capacity and pre-allocated via `Solace::MemoryManager`.

See [docs/intro.md](docs/intro.md) for motivation, [docs/protocol.md](docs/protocol.md) for the full v1 protocol
specification, [docs/lessons-for-prod-distributed-systems.md](docs/lessons-for-prod-distributed-systems.md) for
field-tested SWIM lessons, [docs/scaling-to-1m.md](docs/scaling-to-1m.md) for the plan to reach 1,000,000 nodes, and
[docs/coding_convention.md](docs/coding_convention.md) for C++23 coding conventions.

## Usage

The driver owns networking, timers, clocks, secrets and configuration loading. Feed incoming datagrams to
`TribeEngine::onMessage`, advance timers with `TribeEngine::onTick` using `nextDeadlineMs()`, and transmit any returned
`SendDatagram` directives. Tell the engine the time of day with `setClock`, or it can not check
[generations](docs/protocol.md#21-node-identity-and-incarnation).

`Seal` turns messages into signed datagrams, and refuses those that nobody of the cluster has signed. Give it the secret
with `seal.addKey(1, secret)`. Recorded datagrams that somebody sends again have
[no effect](docs/protocol.md#44-recorded-datagrams), if the clocks of all nodes agree within 15 s. Messages are
[not encrypted](docs/protocol.md#41-signatures):

```cpp
#include <tribe/protocol/seal.hpp>
#include <tribe/tribe.hpp>

#include <cstdint>

Solace::Result<void, tribe::Error>
onDatagram(tribe::TribeEngine& engine,
           tribe::Seal& seal,
           tribe::TimestampMs nowMs,       // steady clock
           std::uint64_t wallTimeUs,       // microseconds since 1970
           tribe::Address const& srcAddress,
           Solace::MemoryView datagram,
           auto&& sendDatagram) {
	auto const maybeOpened = seal.open(datagram, wallTimeUs);
	if (!maybeOpened) {
		return Solace::Ok();  // From a stranger, or damaged: counted in seal.counters()
	}

	engine.setClock(nowMs, wallTimeUs / 1000);
	auto maybeOut = engine.onMessage(nowMs, srcAddress, *maybeOpened);
	if (!maybeOut) {
		return maybeOut.moveError();
	}

	Solace::byte buffer[tribe::Gossip::MaxMessageSize];
	for (auto const& directive : (*maybeOut).directives) {
		auto const& send   = std::get<tribe::SendDatagram>(directive);
		auto        closed = seal.close(send.message, wallTimeUs, Solace::wrapMemory(buffer));
		if (!closed) {
			return closed.moveError();
		}
		sendDatagram(send.destination, *closed);
	}

	return Solace::Ok();
}
```

## Dependencies

Dependencies are managed with **Conan 2** (`conanfile.py`):

- [libsolace](https://github.com/abbyssoul/libsolace) (`>= 0.5.1`) — fixed-capacity containers, views, `ByteReader`/`ByteWriter`, `Result`, `Error`
- [libtextparse](https://github.com/abbyssoul/libtextparse) (`>= 0.1.0`) — exact, allocation-free numeric/text parsing
- [libclime](https://github.com/abbyssoul/libclime) (`>= 0.6.0`, examples only) — zero-allocation CLI parsing
- [liblogq](https://github.com/abbyssoul/liblogq) (`>= 0.1.0`, examples only) — log that never waits for its reader
- [libmetriq](https://github.com/abbyssoul/libmetriq) (`>= 0.1.0`, examples only) — sends metrics to a collector
- [libkvic](https://github.com/abbyssoul/libkvic) (`>= 0.1.0`, examples only) — zero-allocation RFC 822 config parsing
- Standalone `asio` (`1.38.2`, examples only)
- GoogleTest (`1.18.0`, unit & deterministic simulator tests only)

Export unreleased dependencies to the local Conan cache before building:

```shell
# Export pinned upstream commits:
bash ci/export-deps.sh

# Or export sibling checkouts in the parent directory:
DEPS_SOURCE=.. bash ci/export-deps.sh
```

## Building

Requires C++23 or newer (GCC 13+, Clang 16+, MSVC 19.3+), CMake 3.15+, and Conan 2.

```shell
# Configure build wrapper (debug + sanitizers recommended for development):
./configure --enable-debug --enable-sanitizer

# Build the library:
make

# Build and run unit tests, deterministic simulator, and live Asio cluster test:
make test

# Build examples:
make examples

# Build the simulator of large clusters, always optimised, and run 100,000 nodes of which 1% die:
make simulator
build/Release/bin/tribe_sim --nodes 100000 --seconds 90 --kill 0.01

# Check growth, faults and overload in the simulator against limits, in about two minutes:
make scale-gates

# Run static analysis (cpplint + cppcheck):
make codecheck

# Build and run libFuzzer targets (requires Clang; 600s per target by default):
bash ci/fuzz.sh 60

# Build and verify Conan package:
conan create . -s compiler.cppstd=23
```

## Examples

Two examples are built by `make examples`:

- `message_decoder` — decodes a versioned binary gossip datagram from a file or stdin using `libclime`.
- `tribe_peer` — a live UDP cluster node combining `libtribe`, standalone `Asio`, `libkvic` (optional `.cfg`
  configuration file), `libclime` (CLI overrides), and optional RFC 2104 HMAC-SHA256 cluster authentication
  (`--cluster-secret`):

```shell
# Terminal 1: seed peer with partial-view capacity 1, redirects enabled, and HMAC auth
./build/Debug/bin/tribe_peer --id 1 --bind 127.0.0.1:5670 --max-peers 1 --target-peers 1 \
    --allow-redirect --promiscuous --cluster-secret demo-secret

# Terminal 2: peer 2 joins peer 1
./build/Debug/bin/tribe_peer --id 2 --bind 127.0.0.1:5671 --seed 127.0.0.1:5670 \
    --promiscuous --cluster-secret demo-secret

# Terminal 3: peer 3 contacts peer 1, gets redirected to peer 2, and joins peer 2
./build/Debug/bin/tribe_peer --id 3 --bind 127.0.0.1:5672 --seed 127.0.0.1:5670 \
    --promiscuous --cluster-secret demo-secret
```

Without `--id`, a peer takes a random id of 128 bits. Use that, except to try something: two nodes must never have the same.

**Put the secret into the config file** (`--config`), which only the user of the peer should be able to read. On the command line,
all users of the computer can see it. The file also lets you change it while the cluster runs. `tribe_peer` reads the secrets
again when it gets `SIGHUP` (not on Windows). Do each step on all nodes before the next one:

| Step | `cluster-secret` | `cluster-secret-number` | `accepted-secret` | `accepted-secret-number` |
| --- | --- | --- | --- | --- |
| Before | old | 1 | | |
| 1. All accept the new one | old | 1 | new | 2 |
| 2. All sign with it | new | 2 | old | 1 |
| 3. The old one is gone | new | 2 | | |

```shell
kill -HUP $(pidof tribe_peer)
```

The log tells `[SECRET] signs=... accepts=...`, or why the secrets stay as they are. Without step 1, nodes refuse each other and
are declared dead. Before step 3, `unknownKey` in `[STATS]` has to stand still everywhere. Otherwise a node was forgotten.

`tribe_peer` asks for a receive buffer of 4 MiB, as datagrams of a burst are lost when it is full. Linux grants no more than
`net.core.rmem_max`, which is 208 KiB by default. The peer warns about that when it starts:

```shell
sudo sysctl -w net.core.rmem_max=4194304
```

Every 10 s it logs [how it is doing](docs/protocol.md#61-metrics), see `--stats-interval-ms`.

`make flood` builds `tribe_flood` as well, which sends pings to a running peer and counts the answers.
`make swarm` builds `tribe_swarm` (Linux only): thousands of real peers in one process, to test a cluster on a few computers.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) and [docs/coding_convention.md](docs/coding_convention.md).

## Licensing

Apache License 2.0 — see [LICENSE](LICENSE).

## Authors

See [AUTHORS](AUTHORS).
