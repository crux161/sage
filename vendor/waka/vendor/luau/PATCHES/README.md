# Luau patch queue

W0's snapshot was unmodified. W1 maintains three opt-in, parser-only syntax
patches under DR-W-0003 and DR-W-0004:

1. `0001-waka-syntax/` — effect attributes on functions/declarations, `try`,
   `sync`/`race`/`rush`/`branch` and `defer` block syntax.
2. `0002-waka-components/` — top-level `component` declarations with typed
   fields, `var` markers and field attributes, plus effect attributes on
   function type annotations.
3. `0003-waka-defer-scopes/` — `defer` scope-exit instrumentation across
   fallthrough, `return`, `break`, `continue` and error unwinding.

Each patch's diff and rebase notes live alongside the patched source. The
original upstream manifest stays unchanged; `scripts/check_vendor.py` reverses
the queue before comparing upstream hashes and enforces the 3-patch / 500-line
parser-only budget.

Before adding or editing a patch, follow
[DR-W-0002](../../../docs/decisions/DR-W-0002.md). Compiler and VM portability
changes are not parser patches.
