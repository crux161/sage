# Patch `0001-waka-string-requires`

**Budget:** +4 / -7 lines (max allowed for `vendor/react-lua/`: 25 lines; shims come first per DR-W-0014).

**Purpose:** Removes the 4 remaining Roblox-only global references (`game:GetService("HttpService")` and 3 `script.Parent.*` requires) in `jsdotlua/react-lua` v17.2.1 (`2e652e7ecf269b2611f5b58642c6740fc616f858`) so the entire 4-package core (`shared`, `scheduler`, `react`, `react-reconciler`) compiles cleanly in Waka package mode using literal string requires and zero Roblox engine globals.

**Upstreamability:** Pure cleanup of leftover Roblox instance requires in `jsdotlua/react-lua` (the remaining ~99% of the repo already uses Luau string requires).
