# 0002 — Opt-in Waka components and effect-annotated function types

Decision: DR-W-0003, DR-W-0004, DR-W-0018. Upstream base: Luau 0.749,
`5d0e79e61d11ac01888802afabf2476d4e18a0f4` (applies on top of `0001-waka-syntax`).

Scope: Parser.cpp and Parser.h only. No lexer, AST-class, analyzer, compiler or
runtime changes. Active only when `options.wakaSyntax` is true.

Adds:
1. Top-level `component Name [extends Base[.Member]*] ... end` declarations with
   typed fields, optional `var` markers, default expressions and field metadata
   attributes (`@editable`, `@range(a, b)`, etc.). Lowers to
   `local Name = __waka_component({ field = __waka_field<<T>>(default, isVar, attrs), ... }, "Name" [, Base])`
   using existing Luau AST nodes so Luau strict type checking verifies default
   expressions, inherited fields/methods, and method `self` typing while
   `query/dialect.cpp` extracts flattened `SCHM`/`META` schemas and enforces
   `W-S8.1-1`/`W-S8.1-2`/`W-S8.1-3`/`W-S8.1-4` and component write rules.
2. Enables effect attributes (`@transacts`, `@decides`, `@suspends`) on function
   type annotations (`AstTypeFunction`) outside declaration contexts when
   `options.wakaSyntax` is true, supporting explicit higher-order effect
   signatures.

Rebase: apply after `0001-waka-syntax/patch.diff`, resolve any parser-context
hunks manually, regenerate `patch.diff`, and run `python3 scripts/check_vendor.py`.
