# TES3MP vNext

TES3MP vNext builds cooperative multiplayer modded OpenMW: explore content such
as Tamriel Rebuilt, fight and quest together, and share actors, objects, time,
weather, and persistent world consequences while retaining OpenMW graphics.

An OpenMW-backed authoritative server (`native-runtime-1`) runs open-world
exploration (`areas auto`), sparse cell-keyed persistence (`TS3WLD01`, format
v7), M4 combat/physics/AI/magic, M5 shared scripting/independent quests/opt-in
parties/server Lua, and Protocol v2.0 compact scalable replication. M4, M5, and
M6 are closed; M7 (supported modded release, Tamriel Rebuilt proof, resource
classification, and scaling limits) is active.

## Start here

- [Overview](docs/vnext/README.md)
- [Current implementation and unfinished work](docs/vnext/CURRENT.md)
- [Development and verification workflow](docs/vnext/DEVELOPMENT.md)
- [Durable engineering decisions](docs/vnext/DECISIONS.md)
- [Implementation milestones](docs/vnext/PLAN.md)
- [Engine-independent libraries](components/tes3mp/README.md)

## Building and testing

- **macOS / Linux:** `./build.sh product` (targets: `product`, `client`, `server`,
  `tests`, `checks`, `standalone`, `protocol`, `server-logic`, `adapter-tests`,
  `desktop-evidence`, `doctor`, `baseline`)
- **Windows:** `build_windows.bat -Target product` (or
  [`build_windows.ps1`](build_windows.ps1) with the same target names)
- **CMake Presets / VSCode:** select `vnext-product-{macos,linux,windows}` in
  [`CMakePresets.json`](CMakePresets.json) or `tes3mp-standalone` in
  [`components/tes3mp/CMakePresets.json`](components/tes3mp/CMakePresets.json);
  [`cmake/TES3MPPlatformDefaults.cmake`](cmake/TES3MPPlatformDefaults.cmake)
  resolves local `deps/openmw-deps` and cached source trees automatically.
- **Tests (CTest):** enabled by `-DTES3MP_BUILD_TESTS=ON` (default `ON`). Run
  presets with `ctest --preset <name>` or by label (`protocol`, `corpus`,
  `transport`, `transport-gns`, `client-session`, `server-core`, `server-app`,
  `adapter`, `native-unit`, `native-integration`).

The source baseline is OpenMW 0.51.0 at
`f4bec41444214a7903bebd178389ca22ca13f646`. Intentional differences are recorded
in [`docs/vnext/BASELINE_PROVENANCE.json`](docs/vnext/BASELINE_PROVENANCE.json).
TES3MP vNext is GPLv3; see [LICENSE](LICENSE).
