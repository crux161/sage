# 0003 — Defer scope-exit instrumentation

Decision: DR-W-0003. Upstream base: Luau 0.749,
`5d0e79e61d11ac01888802afabf2476d4e18a0f4` (applies on top of `0002-waka-components`).

Scope: Parser.cpp and Parser.h only. No lexer, AST-class, analyzer, compiler or
runtime changes. Active only when `options.wakaSyntax` is true and a function
or chunk contains at least one `defer` statement.

Instruments blocks containing `defer` with explicit scope frames:
- `__waka_scope_enter()` creates a lexical scope token at block entry.
- `__waka_defer(token, fn, ...)` attaches deferred callbacks to that token.
- Normal block fallthrough, `break`, `continue`, and `return` emit
  `__waka_scope_exit(token [, values...])` in innermost-to-outermost order
  (with `break`/`continue` unwinding only up to the enclosing loop boundary, and
  `return` evaluating return expressions before running defers while preserving
  multi-return values and types).
- Any function or chunk containing a `defer` wraps its instrumented body in
  `return __waka_scope_run(function(...) ... end, ...)` so runtime errors and
  cooperative cancellation unwind all open scopes in LIFO order before
  propagating. Inner local and function depths plus `AstExprLocal::upvalue`
  flags are adjusted to keep compiler upvalue invariants intact.

Rebase: apply after `0002-waka-components/patch.diff`, resolve any parser-context
hunks manually, regenerate `patch.diff`, and run `python3 scripts/check_vendor.py`.
