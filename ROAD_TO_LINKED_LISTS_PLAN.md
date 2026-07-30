# Road to Linked Lists

This document describes the incremental language features needed to express a
linked list natively in Tyger. Each phase is a self-contained, committable
increment. At the end of all phases the following program should compile and run:

```tyger
struct Node {
  value: i64;
  next:  &Node?;
}

fn make_node(val: i64) -> mut &Node {
  return alloc Node{value=val, next=none};
}

fn prepend(head: &Node?, val: i64) -> mut &Node {
  return alloc Node{value=val, next=head};
}

fn sum(head: &Node?) -> i64 {
  let mut total: i64 = 0;
  let mut cur = head;
  while cur != none {
    total = total + cur!.value;
    cur = cur!.next;
  }
  return total;
}

fn main() -> i32 {
  let mut list: &Node? = none;
  list = prepend(list, 1);
  list = prepend(list, 2);
  list = prepend(list, 3);
  // sum = 6
  return 0;
}
```

---

## Phase 1 — Optional types (`T?`)

**Why first:** optionals are the foundation everything else builds on. `none`
needs a type to inhabit, and `&Node?` (the type of the `next` field) can't exist
without optionals. Getting `T?` right on plain value types like `i32?` first,
before heap references enter the picture, keeps each step testable in isolation.

**What changes:**
- Type system: add `TY_OPTIONAL` wrapping an inner `Type *inner`. Add
  `make_optional_type(arena, inner)`. Update `type_to_string` (renders as
  `"i32?"`), `types_equal`, `is_assignable` (`T` is assignable to `T?`; `T?`
  is not assignable to `T` without unwrapping).
- Lexer: add `TK_QUESTION` (`?`) and `TK_NONE` keyword.
- Parser: parse `T?` in all type-name positions (variable declarations,
  parameter types, return types). Parse `none` as `NK_NONE_LITERAL`.
- Typechecker: `none` is assigned the type `T?` inferred from context (similar
  to untyped literal pinning); error if no context available. `T` is assignable
  to `T?` but not the reverse.
- Codegen: for now, `T?` over a value type is a tagged struct
  `{ i1 has_value; T value }`. This will be revisited in Phase 2 for reference
  optionals (where the pointer itself is the discriminant).

**Commit message:** `feat: add optional types (T?) and none literal`

---

## Phase 2 — Reference types (`&T`)

**Why here:** with optionals in place, `&T` and `&T?` can be added cleanly.
This phase introduces the reference type concept and wires up the type system
and typechecker — but no allocation syntax yet. You can write `&Node` in type
positions and pass references around, but you cannot create one until Phase 4.
Keeping type system changes separate from codegen changes makes each commit
easier to review and bisect.

**What changes:**
- Type system: add `TY_REF` wrapping `Type *inner`. Add
  `make_ref_type(arena, inner)`. Update `type_to_string` (renders as `"&Node"`),
  `types_equal`, `is_assignable` (`mut &T` downgrades to `&T`; `&T` is
  assignable to `&T?`). Revisit optional codegen: `&T?` is a nullable pointer
  (null = none), not a tagged struct.
- Lexer: add `TK_AMPERSAND` (`&`).
- Parser: parse `&T`, `&T?`, and `mut &T` in all type-name positions. Accept
  `mut` as a qualifier on return types (`-> mut &Node`).
- Typechecker: field access on `&T` auto-derefs (behaves like `T`). Field
  access on `&T?` is a type error — must unwrap first (see Phase 3).
- Codegen: `&T` is represented as an LLVM opaque pointer. `mut` is a
  typechecker-only concept with no codegen difference.

**Commit message:** `feat: add reference types (&T)`

---

## Phase 3 — Force-unwrap operator (`expr!`)

**Why here:** before any useful code with `&T?` values can be written, we need
a way to assert "I know this is not none" and extract the inner value. This is
intentionally a temporary, unsafe escape hatch — the ergonomic replacement
(`if let`) is listed as future work below.

**What changes:**
- Lexer: add `TK_BANG` (`!`).
- AST: add `NK_UNWRAP_EXPR` with a single `expr` child.
- Parser: parse postfix `!` in `parse_postfix` (same precedence level as `.`
  and `()`), so `cur!.value` parses as `(cur!).value`.
- Typechecker: `expr!` where `expr : T?` produces type `T`. `expr!` where
  `expr` is not an optional is a type error.
- Codegen: emit a null-check + `abort()` trap, then return the unwrapped value.

**Commit message:** `feat: add force-unwrap operator (!) for optional types`

---

## Phase 4 — Heap allocation (`alloc T` / `alloc T{...}`) and `free`

**Why last:** with the full type system in place (`&T`, `T?`, `none`, `!`),
`alloc` and `free` are straightforward codegen work. Separating them from the
type system changes keeps each commit focused.

**What changes:**
- Lexer: add `TK_ALLOC` and `TK_FREE` keywords.
- AST: add `NK_ALLOC_EXPR` with fields: `type_name: SV` and an optional
  `AstStructLiteral *init`. Add `NK_FREE_STMT` with a single `Node *expr`.
- Parser: parse `alloc TypeName` and `alloc TypeName{field=expr, ...}` as
  primary expressions. Parse `free expr;` as a statement.
- Typechecker: `alloc T` returns `mut &T`. `alloc T{...}` validates field
  initialisers against the struct definition (reuse struct-literal checking
  logic). `free expr` requires `expr : &T` for some `T`.
- Codegen: `alloc T` emits `malloc(sizeof(T))` cast to `T*`. Struct field
  initialisers emit `store` instructions. `free expr` emits `free(ptr)`.

**Commit message:** `feat: add heap allocation (alloc / free)`

---

## Future work (out of scope for this plan)

- `if let node = expr { ... }` — safe optional unwrapping without `!`.
- Custom allocators: `alloc T in arena` — swap the allocator per call site.
- `drop` / destructors — run cleanup when a reference goes out of scope.
- Ownership / borrow checker — prevent use-after-free and double-free.
