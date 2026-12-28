# C++ coding conventions

libtribe follows the conventions of its foundation library, [libSolace](https://github.com/abbyssoul/libsolace).
It implements partial-view SWIM group membership and failure detection as a Sans-IO library:

- **Explicit memory allocation.** Nothing allocates behind the caller's back. Tables (`TribeModel`,
  `BroadcastModel`) have a fixed capacity set at creation through `make*` factories taking a `MemoryManager&`
  and never grow. Hot-path operations (address parsing, message parsing/encoding, protocol handling) perform
  zero heap allocations.
- **Errors are values.** Expected failures return `Result<T, Error>` using `tribe::ErrorCategory`. Absent
  values return `Optional<T>`.
- **Views over copies.** Borrowed data is passed as `MemoryView`, `MutableMemoryView`, `StringView` or
  `ArrayView<T>`. Copying a view never copies the data.
- **Sans-IO & determinism.** The library performs no network I/O, spawns no threads, and reads no global
  clock or hidden RNG during state transitions. The caller supplies buffers, timestamps and tokens.
- **Few standard library dependencies.** Use libSolace's types and utilities (`Vector`, `InplaceVector`,
  `ArrayView`, `MemoryView`, `StringView`, `mv`, `fwd`) rather than STL containers in library code.

Project specifics:

- Public code lives in `namespace tribe`. Public headers go in `include/tribe/<name>.hpp` (and
  `include/tribe/protocol/<name>.hpp`) and use `#pragma once` plus a `TRIBE_<BASENAME>_HPP` include guard.
  Files end with `}  // End of namespace tribe` and `#endif  // TRIBE_<BASENAME>_HPP`.
- Include order: library headers as `"tribe/…"`, sibling libraries as `<textparse/…>` / `<clime/…>`,
  libSolace headers as `<solace/…>`, then standard library headers `<…>`.
- Require **C++23 or newer** (`cmake/compile_flags.cmake` enforces `CMAKE_CXX_STANDARD >= 23`).
- Run `make test` and `make codecheck` (`cpplint` + `cppcheck`) before submitting.

## Library design principles

1. **Make memory use explicit.** Borrow caller storage or take a `MemoryManager&` for upfront allocation.
   Use `Solace::Vector<T>` for runtime-configured fixed capacity and `Solace::InplaceVector<T, N>` for small
   compile-time-bounded collections (such as per-message outbound replies). Never grow storage implicitly.
2. **Let the driver own threads and I/O.** Never spawn background workers or open sockets from library code.
3. **Return control to the driver.** Report errors and stop conditions through `Result<T, Error>`. Never
   call `exit`, `abort` or `std::terminate` from library code.
4. **Let the driver choose where output goes.** Library code never writes to `stdout`, `stderr` or `std::clog`.
   Formatting helpers in `tribe/ostream.hpp` write only to the stream provided by the caller.
5. **Let the driver own configuration.** Library code never reads configuration files, environment variables,
   or command-line flags directly. The calling application parses configuration (for example with `libkvic` and
   `libclime`) and passes plain settings structs into library factories. No hidden file I/O.

## Formatting

[`.clang-format`](../.clang-format) is the authority on layout:

- Indent with **tabs** (width 4), keep lines within **120 columns**.
- Attach opening braces (`class X {`, `if (c) {`, `} else {`). Do not indent namespace contents.
- Pointer and reference symbols attach to the type (`T* p`, `T const& r`, `T&& rhs`).
- Space before parentheses on overloaded operator declarations/definitions: `operator== (...)`.
- Put `template <...>` on its own line; put the return type on its own line in top-level function definitions.
- Always brace `if`, `for` and `while` bodies.
- Separate a `return` from preceding statements with a blank line unless it is the only statement in the block.

## Naming, Const and Ownership

- Types and constants: `PascalCase` (no `k` prefix for new constants). Functions/locals: `lowerCamelCase`.
  Private data members: `_lowerCamelCase`.
- Use **east const** (`T const&`, `auto const`) everywhere.
- Mark observers `const`, and mark functions `constexpr` and `noexcept` wherever possible.
- Mark factories and fallible functions `[[nodiscard]]`.
- Resource-owning types (`TribeModel`, `BroadcastModel`) are **move-only** (deleted copy ctor/assign,
  `noexcept` move ctor/assign delegating to `swap`).
- Plain value types (`Address`, `NodeID`, `GroupID`, `NodeInfo`, `SeedToken`) are trivially copyable.
- Return outputs by value (`Result<T, Error>` or `Optional<T>`), never via raw pointer out-parameters.
- Use `Solace::mv` / `Solace::fwd` instead of `std::move` / `std::forward`.
