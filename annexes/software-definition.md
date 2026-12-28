# Software Definition

Binding architectural definitions for `micro`. This document is part of the
contract declared in `AGENTS.md`. Changing it is an architectural decision and
requires commander authorisation.

## 1. Distribution and header boundary

- `micro` is a **compiled library** (`libmicro.a` and `libmicro.so`) with thin
  public headers. It is not header-only.
- Implementation lives in `src/` and compiles once. Public headers declare
  stable surfaces; they do not drag the full framework tree into every
  translation unit.
- `micro/micro.hpp` is the thin umbrella: version and the memory contract only.
  Subsystems are opt-in includes (`micro/memory.hpp`, `micro/config.hpp`,
  `micro/net.hpp`, `micro/orm.hpp`, ...). No umbrella may pull heavy or
  template-deep subsystem headers.
- No public header may instantiate deep template chains (asio/beast-style).
  Heavy machinery lives in compiled translation units behind stable
  signatures.

## 2. Naming and namespaces

- Names follow `snake_case`; stateful types and value types introduced by the
  framework carry the `_t` suffix (`process_memory_t`,
  `thread_memory_t`, `scoped_memory_t`, `version_t`).
- Framework root namespace is `micro`; each subsystem owns a nested namespace
  (`micro::memory`, `micro::config`, `micro::net`, `micro::orm`).
- Call things by their exact name. A qualifier states the real relationship
  (ownership, lifetime, concurrency policy). If a name needs an explanation,
  the name is wrong.

## 3. Memory contract (root primitive)

- Three lifetime tiers, named by what they are: `process_memory_t` (process),
  `thread_memory_t` (one thread), `scoped_memory_t` (one phase).
- No singleton, no default resource, no implicit heap fallback.
- Every stateful type is constructed with an explicit resource reference, is
  non-copyable, and deletes copy assignment. Promotion to a longer lifetime is
  explicit via `copy_into` under a rebind protocol.
- Concurrency policy is a compile-time parameter of the type:
  `single_thread_t` (no lock, no atomic), `lock_free_t` (SPSC whole-chunk
  ownership transfer), `thread_safe_t` (mutex/shared_mutex). Policy is a
  correctness contract, not a performance hint.
- `do_is_equal` is strict instance identity: distinct resources never compare
  equal, so container moves never transfer deallocation across threads or
  budgets.
- Budgets and named regions are part of the contract from v1. Error precedence
  is `scope → region → root ceiling → handler`.
- Library is built with `-fno-exceptions`; the fallible API returns
  `std::expected`. `std::pmr::*` container paths are fatal-on-OOM and budget
  checks precede container operations.
- Secret allocations are marked with `secret_t` and wiped on release using an
  unoptimisable zeroing call. Debug instrumentation lives in an out-of-line
  side table so `sizeof` of public types is identical in Debug and Release.

## 4. Error convention

- Module-scoped error enums (`micro::memory::memory_error_t`) returned via
  `std::expected` on the fallible API; no exceptions, no errno, no global
  error state.
- Error precedence and `budget_left` semantics are declared per subsystem.

## 5. Build and compile-time discipline

- `-g1` plus compressed debug info in non-Release builds; full `-g` only when
  explicitly required.
- `-ffunction-sections` and `--gc-sections` on consolidated test TUs, not on
  `libmicro` archives.
- No `-rdynamic`; capture call sites with `std::source_location`.
- `mold` for linking except TSAN builds (`bfd`). TSAN on arm64 uses `add_test`
  instead of `gtest_discover_tests`.
- CI measures per-TU compile time and test binary size and fails when a budget
  is exceeded. Template bloat is caught at the commit that introduces it.

## 6. Test-suite economics

- One test binary per **component**, using a generated unity wrapper over leaf
  files; individual leaves run via `--gtest_filter`. Never one binary per leaf.
- A single precompiled header owner (`REUSE_FROM` shared by test targets) and a
  shared compiled fixtures target for heavy dependencies.
- Invariant/unit tests run on every push; contract tests compile against
  installed headers only; full sanitizer matrix runs on a targeted invariant
  suite on native amd64/arm64, with the full suite scheduled.
- UBSan runs on QEMU architectures; ASan/LSan/TSan do not (QEMU user-mode
  incompatibility).
