# DR-W-0001 — Waka Scripting Adoption Decision Record

- **Date:** 2026-12-12 (drafted 2026-12-10 in Waka W0)
- **Status:** Waka selected as SAGE gameplay direction in M36 (2026-12-14); production adoption review and hosted/platform sign-off remain pending
- **Reviewed Waka Revision:** `ebd19fe7991e9b8bd36a213eb540c4e927158313` (vendored snapshot at `vendor/waka/`)
- **Supersedes:** Historical negative W0 spike (`waka/docs/decisions/DR-W-0001.md`) per owner amendment `DR-W-0016`
- **Luau Pin Policy:** `DR-W-0002` — upstream Luau release `0.749`, commit `5d0e79e61d11ac01888802afabf2476d4e18a0f4`, zero upstream source patches

## M36 integration contract

The owner selected Waka as the M36 gameplay direction on 2026-12-14 and requested
a reusable specification for other language bindings. The normative SAGE-side
contract is [SAGE_SCRIPTING_CONTRACT.md](../SAGE_SCRIPTING_CONTRACT.md); the generated
catalog and Odin native candidate are described in
[M36_SCRIPTING_AND_GRAPHS.md](../M36_SCRIPTING_AND_GRAPHS.md). This selects the
direction without claiming the pending independent/platform qualification or
retiring M11. The W0 evidence below remains historical evidence at its pinned revision.

## Decision

Adopt **Waka** (和歌, compiler *fude* 筆) as SAGE's Luau-based scripting direction for engine integration under the approved host/runtime split and nonblocking KUMO policy (`DR-W-0016`), subject to outside review and hosted CI verification:

| Area | Approved Policy (`DR-W-0016`) |
| --- | --- |
| **Runtime (`Luau.VM`, `Luau.Common`, `waka_rt`, `sage_waka`)** | Exception-free and RTTI-free (`-fno-exceptions -fno-rtti`), `LUA_USE_LONGJMP=1`, `-ffp-contract=off`. Core runtime archives must contain zero C++ exception-handling (`__cxa_throw`, `__gxx_personality`, `_Unwind_`), RTTI (`_ZTI`/`_ZTS`), SDL, or ambient stdio symbols. |
| **Desktop host tools (`Luau.Ast`, `Luau.Bytecode`, `Luau.Compiler`, `Luau.Config`, `Luau.Analysis`, `libsage_waka_shared`, `fude`)** | Desktop-only (`NOT CMAKE_CROSSCOMPILING`). May compile with `-fexceptions` while retaining `-fno-rtti`. Never linked into shipping bytecode-only runtimes, `sage_player`, or cross-built targets. |
| **Host C99 ABI (`libsage_waka_shared`)** | All exported C99 entry points (`waka_host_*`, `waka_query_*`, `waka_bind_*`, `waka_assets_*`) catch both `const std::exception&` and `...` and translate failures to C status/diagnostic payloads. No C++ exception may unwind across the C ABI. |
| **KUMO** | Development integration is nonblocking: preserve existing KUMO evidence without claiming final KUMO qualification. Runtime exception/RTTI/allocator restrictions remain enforced. |

## Licensing and Upstream Pin

- **Waka-authored sources:** Apache-2.0 (`vendor/waka/LICENSE`).
- **Vendored Luau (`vendor/waka/vendor/luau/`):** MIT (`LICENSE.txt`, `lua_LICENSE.txt`), pinned to release `0.749` (`5d0e79e61d11ac01888802afabf2476d4e18a0f4`) with zero upstream patches.
- **Update policy (`DR-W-0002`):** Monthly bugfix updates, quarterly bytecode-version reviews, immediate security cherry-picks, and strict parser-patch discipline.

## Evaluation Summary and Limits

Retained evidence is indexed in [docs/evidence/W0/README.md](../evidence/W0/README.md):

- **Local macOS arm64 (AppleClang 21, Release):** Desktop host (8/8) and bytecode-only (`WAKA_BUILD_HOST=OFF`, 5/5) W0 gates passed; runtime archive boundary checks, C99 host exception-translation and restricted-export checks, 1,000 nested `lua_pcall`/`lua_error` longjmp recoveries, capped `SageAllocator` / 40 leak-free VM cycles, and `libsage_waka_shared` (~6.05 MB, warm-cache load median ~0.60 ms) all passed.
- **Limitations:** Hosted macOS/Linux Clang+GCC CI (`.github/workflows/w0.yml`) has not yet been executed on a remote runner, and exploratory QEMU raw coroutine wake cost was higher than M11. Subsequent W3–W6 milestones established Waka's structured concurrency scheduler, mission-demo parity, S4 reflective component pools, `SAGEPAK2`/`SAGEWAK1` headless player boot, and effect-checked rollback transactions locally.
- **Security boundary:** The Waka/Luau VM is a gameplay scripting runtime, **not** an untrusted-mod security sandbox (untrusted mods remain M55 scope).

## Fallback and M11 Coexistence

- M11 `sage_script` remains supported and tested in SAGE until W3 mission-demo parity is established inside SAGE and M11 retirement is explicitly scheduled.
- If a non-waived runtime portability, allocator, ABI, or determinism gate fails, SAGE will revisit adoption and fall back to hardening M11 `sage_script`.

## Review & Sign-Off

- **Outside Reviewer:** *Pending*
- **Review Date / Findings:** *Pending*
- **Hosted CI (`.github/workflows/w0.yml`):** *Pending (no remote runner executed yet)*
- **Accountable SAGE Owner Approval:** *Pending*
- **Final Disposition:** *Gameplay direction selected; production review/qualification pending*
