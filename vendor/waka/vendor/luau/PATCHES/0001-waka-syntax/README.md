# 0001 — Opt-in Waka syntax using existing Luau AST nodes

Decision: DR-W-0003. Upstream base: Luau 0.749,
`5d0e79e61d11ac01888802afabf2476d4e18a0f4`. Upstream status: local dialect
extension; no upstream submission.

Scope: Parser.cpp, Parser.h and ParseOptions.h only. No lexer, AST-class,
analyzer, compiler or runtime changes. `wakaSyntax` defaults false. Package
mode and the existing W0 API continue to parse upstream Luau.

Effect attributes retain their names in existing AstAttr nodes. W7 adds
`@migrate(old_type)` as a function attribute taking exactly one type argument
(retained in `AstAttr.args`); the `@name` shorthand parses an optional argument
list for it. sync/race/rush
produce runtime calls with an ordered table of closures; branch/defer capture
one whole block. `try call` produces a protected-call closure. Synthetic
closures are parsed in new function/local scopes so captured locals retain
their correct identities and upvalue flags. Parent varargs are forwarded to
the callbacks so `...` remains usable. Original source locations are kept.
The host-side semantic checker validates effects; W3/W6 implement operations.

Rebase: extract the new pin into a fresh directory, run
`git apply /absolute/path/to/patch.diff` there, build the full host toolchain
and run conformance/fuzz tests. Resolve parser-context conflicts manually,
regenerate the diff against the new pristine files, and update the pin/hash
manifest together. `scripts/check_vendor.py` reverses this patch into a
temporary directory and verifies the original snapshot hashes. Compiler,
analyzer or VM changes must not be slipped into this queue.
