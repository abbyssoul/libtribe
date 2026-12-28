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
- Follow the [library design principles](docs/coding_convention.md#library-design-principles). Prefer fixed-size
  storage for known counts. The application owns threads, sockets, clocks, RNG, configuration loading, process
  lifetime and logging. Never read config files, environment variables, or CLI flags from library code.
- Never allocate implicitly. Resource-owning types (`TribeModel`, `BroadcastModel`) are move-only and are created
  by `make*` factories that take a `MemoryManager&` and return `Result<T, Error>`. Containers have a fixed capacity
  and never grow. Outbound protocol replies use fixed inline storage (`InplaceVector`).
- Return expected failures as `Result` (`Ok`, `makeError`), and absence as `Optional` (`none`). Exceptions are
  only for contract violations, raised through the `assert*` helpers.
- Return outputs by value. Use an output parameter only for caller-owned storage, as a writable view or `T& dest`,
  and never as a pointer. New constants are `PascalCase`.
- Use east const and default to `auto const` for initialised locals. Use `mv`/`fwd` rather than
  `std::move`/`std::forward`. Use libsolace views and containers rather than STL ones. Views are trivially
  copyable: pass them by value.
- Format with `.clang-format`: tabs, 120 columns, and the return type on its own line in top-level definitions.
- Export pinned `libsolace`, `libtextparse` and `libclime` recipes with `bash ci/export-deps.sh`, or use
  `DEPS_SOURCE=.. bash ci/export-deps.sh` for sibling checkouts. Re-export after changing a sibling.
  Run `./configure` after changing the wrapper. Each `make test` refreshes Conan and CMake configuration.
- `test/test_noAllocation.cpp` verifies that address parsing, message encoding/decoding, and protocol handling
  perform zero heap allocations: extend it whenever adding new hot-path operations.
- Follow [CONTRIBUTING.md](CONTRIBUTING.md) for tests and checks: register new test files in `test/CMakeLists.txt`
  and run `make test` and `make codecheck`.
