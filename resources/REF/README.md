# SAGE Reference Research (`resources/REF/`)

This directory stores lightweight, permissively licensed documentation snapshots
and reference studies kept locally for quick lookup while designing SAGE's own
subsystems. None of these directories are Git submodules, none are linked into
SAGE binaries, and none contain game assets, executables, or keys.

SAGE is an original clean-room engine; these references inform architecture and
data-layout lessons (archive streaming, virtual/physical page splits, mip-tail
texture stores, multi-stream audio banks, self-describing binary schemas,
timecycle/weather blending, and VRAM budgeting).

| Directory | Upstream | Revision | License | How it informs SAGE |
| --- | --- | --- | --- | --- |
| `awesome-gta6-reverse-engineering/` | <https://github.com/Ahmet-Dedeler/awesome-gta6-reverse-engineering> | *(local checkout)* | CC0-1.0 | Curated index of open-source RAGE 9 research & runtime lessons |
| `0x52504639/` | <https://github.com/SentinelInteractive/0x52504639> | `4d6809e88cd92c5a254e04b9ed9b1918ad1fbac4` | MIT | RPF9 container geometry, Zstd compression ratios (3.26x), virtual/physical resource page split (`0DRPz`), placement block strides, RDS5/ETPF texture stores |
| `ttpf-spec/` | <https://github.com/BaptistSec/ttpf-spec> | `276dcea9f6792374da2af9c8bb11746e7d2c407a` | MIT | Separated texture descriptor table + chunked mip streaming store (`RDS5`/`ETPF`) |
| `forge9-docs/` | <https://github.com/nineforge0/forge9> | `4381033b41de3bcddb2ef2c267ceaa14a5ccf5e6` | MIT | Binary schema containers (`PSIN`), mip-level VRAM budget estimation (`texture_budget.md`), drawable/material bindings, hash-guarded patch/mod overlays (`mod_format.md`), shader compile cost analysis |
| `vicerpf-docs/` | <https://github.com/0x000NULL/vicerpf> | `582b5abee574c5a748728199322627dd7914d8ef` | MIT | Single upfront TOC read + cold trailer split, columnar TOC tables, nested archive linking, live overlay mounting |
| `rpf9-audio-docs/` | <https://github.com/jaylikesbunda/rpf9-audio> | `33c083971e2f38cc35748338f55018a7901a019a` | MIT | Multi-stream audio bank container (`ADAT`/`AWC`): per-stream format, loop points, headroom, seek tables, peak envelopes, and cue/beat markers |
| `weather-study/` | <https://github.com/Ahmet-Dedeler/weather-study> | `82934a573c0db5e8abad7ed9b338fe20db8c8d83` | MIT | Data-driven 24-hour timecycle, modifier stack, regional overrides (`GLOBAL`/`URBAN`), volumetric cloud passes, ocean wave bands, and lightning lighting (M5 reference) |

> **Licensing note:** Only permissive (`MIT` / `CC0-1.0` / `Apache-2.0` / `Unlicense`)
> reference documents are stored here. Copyleft (`GPL`/`AGPL`) projects indexed
> in `awesome-gta6-reverse-engineering` are never vendored or copied into SAGE.
