# libtribe [![C++ standard][c++-standard-shield]][c++-standard-link] [![License][license-shield]][license-link]

[c++-standard-shield]: https://img.shields.io/badge/c%2B%2B-23-blue.svg
[c++-standard-link]: https://en.wikipedia.org/wiki/C%2B%2B#Standardization
[license-shield]: https://img.shields.io/badge/License-Apache%202.0-blue.svg
[license-link]: https://opensource.org/licenses/Apache-2.0

Sans-IO C++23 library for **partial-view Group Membership** and **Failure Detection** using a SWIM-inspired
gossip protocol.

> library: a collection of types, functions, classes, etc. implementing a set of facilities (abstractions) meant
> to be potentially used as part of more than one program. From
> [C++ Core Guidelines Glossary](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#glossary)

This library implements a membership protocol inspired by
["SWIM: Scalable Weakly-consistent Infection-style Process Group Membership Protocol"](https://research.cs.cornell.edu/projects/Quicksilver/public_pdfs/SWIM.pdf)
with a **partial-view** core design: each node tracks at most `maxPeers` peers in its local view (and `maxSeeds`
candidate seeds), using redirects when at capacity and sampling for presence rather than assuming any single
node holds a complete cluster table.

See [docs/intro.md](docs/intro.md) for motivation, [docs/protocol.md](docs/protocol.md) for the protocol design,
and [docs/coding_convention.md](docs/coding_convention.md) for C++23 coding conventions.

## Usage

`libtribe` is strictly Sans-IO: it performs no network I/O, allocates no memory on the hot path, and owns no
threads or clocks. The application receives datagrams from its I/O layer (BSD sockets, Asio, io_uring, etc.),
parses them with `tribe::MessageParser`, passes them to `tribe::handleMessage`, and transmits any returned
outbound replies using `tribe::MessageWriter`.

```cpp
#include <tribe/protocol/messageParser.hpp>
#include <tribe/protocol/messageWriter.hpp>
#include <tribe/tribe.hpp>

Solace::Result<void, tribe::Error>
onDatagram(tribe::TribeModel& model,
           tribe::Address const& srcAddress,
           Solace::MemoryView datagram,
           auto&& sendDatagram) {
	Solace::ByteReader reader{datagram};
	auto maybeMessage = tribe::MessageParser{}.parse(reader);
	if (!maybeMessage) {
		return maybeMessage.moveError();
	}

	auto maybeEffect = tribe::handleMessage(model, *maybeMessage, srcAddress);
	if (!maybeEffect) {
		return maybeEffect.moveError();
	}

	Solace::byte outBuf[tribe::Gossip::MaxMessageSize]{};
	for (auto const& reply : (*maybeEffect).messages) {
		Solace::ByteWriter    writer{Solace::wrapMemory(outBuf)};
		tribe::MessageWriter  msgWriter{writer};
		if (auto const res = msgWriter.write(reply.message); !res) {
			return res;
		}
		sendDatagram(reply.address, writer.viewWritten());
	}

	return Solace::Ok();
}
```

## Dependencies

Dependencies are managed with **Conan 2** (`conanfile.py`):

- [libsolace](https://github.com/abbyssoul/libsolace) (`>= 0.5.1`) — fixed-capacity containers, views, `ByteReader`/`ByteWriter`, `Result`, `Error`
- [libtextparse](https://github.com/abbyssoul/libtextparse) (`>= 0.1.0`) — exact, allocation-free numeric/text parsing
- [libclime](https://github.com/abbyssoul/libclime) (`>= 0.6.0`, examples only) — zero-allocation CLI parsing
- GoogleTest (`1.18.0`, unit tests only)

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

# Build and run unit tests (including example checks):
make test

# Build examples:
make examples

# Run static analysis (cpplint + cppcheck):
make codecheck

# Build and verify Conan package:
conan create . -s compiler.cppstd=23
```

## Examples

Two examples are built by `make examples`:

- `message_decoder` — decodes a binary gossip datagram from a file or stdin using `libclime`.
- `tribe_peer` — a live UDP cluster node combining `libtribe`, standalone `Asio`, and `libclime` that joins seeds,
  maintains a partial view, follows redirects when peers are at `maxPeers`, detects crashed peers, and sends
  voluntary `LeaveMessage` on shutdown:

```shell
# Terminal 1: seed peer with partial-view capacity 1 and redirects enabled
./build/Debug/bin/tribe_peer --id 1 --bind 127.0.0.1:5670 --max-peers 1 --allow-redirect --promiscuous

# Terminal 2: peer 2 joins peer 1
./build/Debug/bin/tribe_peer --id 2 --bind 127.0.0.1:5671 --seed 127.0.0.1:5670 --promiscuous

# Terminal 3: peer 3 contacts peer 1, gets redirected to peer 2, and joins peer 2
./build/Debug/bin/tribe_peer --id 3 --bind 127.0.0.1:5672 --seed 127.0.0.1:5670 --promiscuous
```

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) and [docs/coding_convention.md](docs/coding_convention.md).

## Licensing

Apache License 2.0 — see [LICENSE](LICENSE).

## Authors

See [AUTHORS](AUTHORS).
