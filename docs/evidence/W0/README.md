# W0 Adoption Evidence Index (SAGE Retention Copy)

- **Decision Record:** [DR-W-0001-waka-adoption.md](../../decisions/DR-W-0001-waka-adoption.md)
- **Reviewed Waka Revision:** `ebd19fe7991e9b8bd36a213eb540c4e927158313` (vendored into `vendor/waka/`)
- **Upstream Luau Pin:** `0.749` (`5d0e79e61d11ac01888802afabf2476d4e18a0f4`, unmodified)

## Retained Artifacts

- [waka_reopened_report.md](waka_reopened_report.md) — Copy of Waka's reopened W0 evaluation report (`waka/docs/evidence/W0/reopened/README.md`) recording the post-`DR-W-0016` desktop host and bytecode-only gate runs.
- [measurements.json](measurements.json) — Copy of native reference-host measurements (`waka/docs/evidence/W0/reopened/measurements.json`).

## Qualification Status

| Gate | Status | Notes |
| --- | --- | --- |
| Local desktop host + bytecode-only W0 gates | Passed locally | macOS arm64, AppleClang 21, Release. |
| SAGE `sage_boundary_check` on vendored runtime | Verified in SAGE CTest | Confirms zero exceptions, RTTI, SDL, copyleft SPDX, or editor symbols in `Luau.Common`, `Luau.VM`, `waka_rt`, `sage_waka`. |
| Hosted macOS/Linux Clang+GCC CI (`w0.yml`) | Pending | Local passing runs are evidence but do not substitute for hosted CI. |
| Outside review & SAGE owner sign-off | Pending | See `DR-W-0001-waka-adoption.md`. |
| KUMO final qualification | Nonblocking (`DR-W-0016`) | Initial KUMO smoke evidence retained in Waka; final KUMO qualification is nonblocking for desktop integration. |
