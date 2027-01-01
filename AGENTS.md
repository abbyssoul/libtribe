# Working on libtribe

libtribe is a Sans-IO C++23 library for partial-view SWIM group membership and failure detection.
It owns no sockets, no threads, no timers and no logging destinations: the calling application drives I/O,
clocks and randomness, feeding decoded datagrams and ticks into the state machine.

Read [the C++ coding conventions](docs/coding_convention.md) before writing or reviewing C++ in this repository.
They are [libsolace](https://github.com/abbyssoul/libsolace)'s conventions with this project's specifics.
Apply them to library code, examples and tests. Keep changes local and require C++23 or newer.

- **Partial-view membership is a core design choice.** Every node tracks at most `maxPeers` peers in its local
  view (proactively filling up to `targetPeers <= maxPeers` so headroom remains for incoming joins, with
  `maxSeeds` for passive/candidate endpoints and redirects when at capacity). Never assume any node holds a
  complete view of the cluster; sampling for presence is how membership scales in dynamic clusters.
- **Read [docs/lessons-for-prod-distributed-systems.md](docs/lessons-for-prod-distributed-systems.md)** before
  changing membership, probing, gossip, or rejoin logic. Key invariants learned from simulation and live testing:
  - Keep operator-configured **bootstrap addresses** separate from the ephemeral passive view (`seeds`): never
    permanently forget bootstrap addresses on join or retry exhaustion, send bootstraps nothing but the rare check
    `Ping` (`bootstrapCheckMs`) while `members.size() >= targetPeers`, and retry missing bootstraps with backoff when
    degraded or isolated.
  - Anti-zombie tombstones block stale third-party gossip, never authenticated direct rejoins: when an authenticated
    `ConnectRequest` hits a tombstone `(id, T_gen)`, send back the `Dead` rumor so the restarting peer bumps
    `self.gen = T_gen + 1` via self-refutation. Drivers should also seed initial `gen` monotonically (e.g., Unix time).
  - Lifeguard Buddy System must synthesize `Suspect(P, P.gen)` directly from `TribeModel`'s active peer state when
    packing gossip to a currently-suspected peer `P`, even after the rumor ages out of `_gossipQueue`.
  - Datagrams are signed and checked by `Seal` only, before anything but the header is read. Do not sign in a driver, and do
    not answer what it refuses. Change something in it on purpose to see that its tests notice: gaps were found that way
    each time.
  - Any datagram may be a recording. A handler that changes something takes the `Stamp` of the message and compares it with that
    of what it would undo, and a new answer needs a token or a known helper. Try it with `tribe_sim --replay 0.5`.
  - Untrusted packets are dropped in `TribeEngine::onMessage` before any handler, even with the id of a member: only
    `ConnectRequest` gets a rejection. Do not check trust in handlers instead: `Leave` was forgotten that way.
  - `Ping`/`PingReq` from authenticated non-members must never mutate the receiver's active view (no auto-join/auto-heal).
  - A full node with headroom splits an edge for a newcomer (`splitEdgeFor`). With redirects alone, a cluster stopped at
    `maxPeers + 1` nodes. Test growth with many times more nodes than `maxPeers`.
  - Only holders of a peer gossip its `Dead`/`Left`. Otherwise the rumor never ends, and tombstones do not stop it.
  - Holders of a peer tell its other holders directly of a suspicion or death (`tellOtherHolders`), except when they are slow
    themselves. Without that exception, healthy peers were declared dead. Compare such changes with loss (`--loss 0.2`) and
    overload (`--receive-rate 8 --receive-queue 30`) in the simulator: runs with deaths alone look fine.
  - `nextDeadlineMs()` must not name a time at which `onTick` can do nothing: drivers spin. The simulator checks it.
  - A step can be full. Whatever changes state and sends has to look for room first, and stay due otherwise: a probe that
    was not sent made a healthy peer a suspect. `StepOutput::lost` must stay 0, which tests and the fuzzer check.
- The goal is a cluster of 1,000,000 nodes with small views: read [docs/scaling-to-1m.md](docs/scaling-to-1m.md) for the plan
  and the baseline. The cost of a node may depend on the size of its view, never on that of the cluster.
- Follow the [library design principles](docs/coding_convention.md#library-design-principles). Prefer fixed-size
  storage for known counts. The application owns threads, sockets, clocks, RNG, configuration loading, process
  lifetime and logging. Never read config files, environment variables, or CLI flags from library code.
- Never allocate implicitly. Resource-owning types (`TribeEngine`, `TribeModel`, `BroadcastModel`) are move-only
  and are created by `make*` factories that take a `MemoryManager&` and return `Result<T, Error>`. Containers have a
  fixed capacity and never grow. Outbound protocol replies use fixed inline storage (`InplaceVector`).
- Return expected failures as `Result` (`Ok`, `makeError`), and absence as `Optional` (`none`). Exceptions are
  only for contract violations, raised through the `assert*` helpers.
- Return outputs by value. Use an output parameter only for caller-owned storage, as a writable view or `T& dest`,
  and never as a pointer. New constants are `PascalCase`.
- Use east const and default to `auto const` for initialised locals. Use `mv`/`fwd` rather than
  `std::move`/`std::forward`. Use libsolace views and containers rather than STL ones. Views are trivially
  copyable: pass them by value.
- Format with `.clang-format`: tabs, 120 columns, and the return type on its own line in top-level definitions.
- Export pinned `libsolace`, `libtextparse`, `libclime`, `libkvic`, `liblogq` and `libmetriq` recipes with
  `bash ci/export-deps.sh`, or use `DEPS_SOURCE=.. bash ci/export-deps.sh` for sibling checkouts. Re-export after changing a sibling.
  Run `./configure` after changing the wrapper. Each `make test` refreshes Conan and CMake configuration.
- `test/test_noAllocation.cpp` verifies that address parsing, message encoding/decoding, and protocol handling
  perform zero heap allocations: extend it whenever adding new hot-path operations.
- Changes of joining, probing or gossip can look fine with 30 nodes and fail with 10,000. Run `make scale-gates` after each (a
  minute, all cores), and do not loosen a limit before you know why it is missed: one was wrong because nodes also spend their
  capacity on probes, another showed that requests waited longer than `seedRetryMs`. For more, compare with the baseline in
  [the plan for 1,000,000 peers](docs/scaling-to-1m.md#baseline): `make simulator`, then `build/Release/bin/tribe_sim`.
  Try `--delay-ms 50` as well: with 10 ms, a storm of join requests and most one-sided links do not show.
  Run one at a time, it uses all cores. The order in which datagrams of one step arrive must stay random: sorted by
  sender, the cluster looked better at finding deaths than it is.
- A simulation test that passes with one seed may fail with the next: the one with 30 nodes failed with every fifth, in old
  code as well. Try a new one with some hundred seeds. Entry points belong into `addBootstrap()`: a seed is forgotten.
- To show that a change does not alter behaviour, compare the output of `tribe_sim` before and after with the same options. It
  has to be equal line by line, so draw as many random numbers as before.
- The driver in `examples/` gets copied, so it must never wait: not to receive, not to send, and not
  to log. Log through `logq::Log`, never to `std::cout`: a peer whose log nobody read was declared dead. Measure it with
  `make flood` and `build/Release/bin/tribe_flood`, in processor cycles for each ping (`perf stat`), as the clock changes.
  `DatagramSocket` has two ways, batched calls and one call for each datagram: test both, only Linux uses the first.
- A new number of `stats()` goes into `reportStats` of `tribe_peer.cpp`, and into `writeMetrics` of `peerTelemetry.cpp`. Never
  use the id of a peer as an attribute there: each value is a series of its own at the collector.
- `make swarm` builds `tribe_swarm`, for tests on several computers. Before you use it, read
  [what such a test needs](docs/scaling-to-1m.md#testing-on-several-computers): it can fill the connection table of a host that
  runs Docker, and what is left of one run spoils the next one.
- `cmake --build build/Debug` alone builds neither the tests nor the examples, and old ones then pass: name the target
  (`test_tribe` builds both), or use `make test`.
- Follow [CONTRIBUTING.md](CONTRIBUTING.md) for tests and checks: register new test files in `test/CMakeLists.txt`
  and run `make test` and `make codecheck`.
