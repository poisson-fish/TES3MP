# TES3MP engine-independent components

This directory owns the reusable TES3MP vNext libraries. They are separate from
OpenMW's monolithic `components` target and must remain buildable without OpenMW,
rendering, SDL, OSG, OpenXR, OS, or public GameNetworkingSockets types.

Application composition lives outside this directory:

- `apps/tes3mp-server` owns the dedicated-server process (`tes3mp_server`),
  configuration, persistence file I/O, and the OpenMW-backed authoritative
  native runtime (`apps/tes3mp-server/native`, `tes3mp_native_bootstrap`).
- `apps/openmw/tes3mp` owns the engine-independent OpenMW adapter
  (`openmw_tes3mp_adapter`) and the OpenMW-linked desktop providers
  (`openmw_tes3mp_desktop_providers`).

Legacy non-native gameplay worlds are retired; gameplay simulation lives in the
OpenMW-backed server runtime while this directory preserves the independent
Protocol v2.0, transport, deterministic server-core, and client-session layers.

## Target graph

```text
tes3mp_protocol
  ├──> tes3mp_transport ──> tes3mp_transport_gns (private GNS + c-ares + OpenSSL)
  ├──> tes3mp_server_core (optional private OpenSSL::Crypto)
  └──> tes3mp_client_session <── tes3mp_transport

tes3mp_test_support -> protocol + transport + server_core + client_session
openmw_tes3mp_adapter -> tes3mp_client_session (engine-independent)
openmw_tes3mp_desktop_providers -> openmw_tes3mp_adapter + openmw-lib
```

Arrows point from a dependency to a target that consumes it. `tes3mp_server_core`
depends on protocol contracts only (not transport). `tes3mp_test_support` may
depend on all four production libraries; production targets must never depend on
or include `tes3mp/test_support`.

## Responsibilities

- `protocol/` owns Protocol v2.0 bounded framing, version and optional VR pose
  capability negotiation, authentication, compact scalable wire codecs, reliable
  operations, snapshots, observations, generated FlatBuffers code, and
  verifier-first decoders.
- `transport/` owns the project-defined 4-lane lifecycle/channel boundary plus
  the private GameNetworkingSockets adapter (`TES3MP_ENABLE_GNS_TRANSPORT`).
- `server_core/` owns deterministic scheduling, authentication policy,
  canonical state, command intake and reduction, publication, lifecycle,
  checksums, resynchronization, persistence v7 codecs, and observability.
- `client_session/` owns the caller-pumped client session, locomotion helper,
  and scripted in-memory client façade.
- `test_support/` owns the zero-dependency C++20 test runner (`test_runner.hpp`),
  deterministic clocks, links, fault injection, scripted clients, and recorders.
- `tests/` owns consolidated per-layer test executables (`tes3mp_protocol_tests`,
  `tes3mp_transport_tests`, `tes3mp_transport_gns_tests`,
  `tes3mp_server_core_tests`, `tes3mp_client_session_tests`), 6 golden fuzz
  corpora, and 7 libFuzzer targets.

Library types from FlatBuffers, GameNetworkingSockets, OpenSSL, OpenMW, and
platform APIs stay behind private adapters; public headers expose project-owned
values only.

## Boundary enforcement and tests

`cmake/TES3MPVerifyTargetBoundaries.cmake` checks every direct link against each
target's allowlist and rejects forbidden include families.
`scripts/tests/test_tes3mp_target_boundaries.py` proves both checks fail closed.

The standalone presets in [`CMakePresets.json`](CMakePresets.json)
(`tes3mp-standalone`, `tes3mp-protocol-contracts`, `tes3mp-server-logic`,
`tes3mp-adapter-tests`) build and run the independent suites via CTest without
OpenMW (all executables support `--list`, `--filter <substr>`, and
`--verify-corpus <name> <dir>`). Runtime-safety entry points (Linux Clang 18):

```sh
python3 scripts/run_tes3mp_runtime_safety.py --profile asan-ubsan --fuzz-seconds 30
python3 scripts/run_tes3mp_runtime_safety.py --profile tsan
```

See [`docs/vnext/DEVELOPMENT.md`](../../docs/vnext/DEVELOPMENT.md) for the full
build/test workflow and [`docs/vnext/CURRENT.md`](../../docs/vnext/CURRENT.md)
for active status and verified evidence.
