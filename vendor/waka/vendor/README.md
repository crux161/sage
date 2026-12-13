# Vendored sources

Snapshots are copied without upstream Git history, matching SAGE's convention.
Retain upstream license files and update this table on every refresh.

| Directory | Upstream | Revision | License | Scope |
| --- | --- | --- | --- | --- |
| `luau/` | <https://github.com/luau-lang/luau> | `5d0e79e61d11ac01888802afabf2476d4e18a0f4` (0.749) | MIT | W0 VM, Compiler and Analysis evaluation |

Policy: [DR-W-0002](../docs/decisions/DR-W-0002.md).
The candidate's `Common/include/Luau/Bytecode.h` declares bytecode versions
3–14 (compiler target 14). These are upstream constants, not a qualified Waka
compatibility range; W0 stopped before a Waka loader or SDK contract existed.
`luau.sha256` records every upstream file in the extracted GitHub snapshot;
`scripts/check_vendor.py` rejects added, changed and deleted upstream files.
The source archive SHA-256 is recorded in the W0 evidence. No network is
required by CMake. Patch queue: W1 parser-only `0001-waka-syntax`; see `luau/PATCHES/README.md`.
The checker reconstructs the pristine snapshot and replays the queue.

