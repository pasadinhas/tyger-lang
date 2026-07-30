# Mutability Redesign Plan ✓ IMPLEMENTED

## Goal

Cleanly separate two orthogonal concepts that are currently conflated:

- **Binding mutability** (`let`/`var`) — can you reassign the variable?
- **Value mutability** (`mut T`) — can you write to the value's fields?

## New Semantics

### Binding mutability: `let` vs `var`

| Declaration | Can rebind | 
|---|---|
| `let x: T = ...` | No |
| `var x: T = ...` | Yes |

Function parameters are always `let`-like — they cannot be rebound inside the function body.

### Value mutability: `mut T`

`mut` is a **type prefix** meaning "the fields of this value are writable". It is meaningful on:
- Struct types: `mut Point`, `mut Node`
- Reference types: `mut &Node`
- (Reserved for future use on primitives: `mut i64`)

Without `mut`, a value is read-only — its fields cannot be assigned to.

### Combined examples

```tyger
let x: Point = ...;        // can't rebind, can't write fields
let x: mut Point = ...;    // can't rebind, can write fields
var x: Point = ...;        // can rebind, can't write fields
var x: mut Point = ...;    // can rebind, can write fields

let x: &Node = ...;        // can't rebind, can't write through ref
let x: mut &Node = ...;    // can't rebind, can write through ref
var x: &Node = ...;        // can rebind, can't write through ref
var x: mut &Node = ...;    // can rebind, can write through ref
```

### Function parameters

Parameters are implicitly `let` (cannot be rebound). `mut` on the type controls write access:

```tyger
fn f(p: Point)      // read-only copy — cannot write p.x = ...
fn f(p: mut Point)  // writable copy — can write p.x = ...
fn f(p: &Node)      // read-only ref — cannot write p.value = ...
fn f(p: mut &Node)  // writable ref — can write p.value = ...
```

The old `fn f(mut p: Point)` syntax (mut before the name) is removed.

### `alloc` return type

`alloc T{...}` returns `mut &T` — the caller gets a writable reference by default. The caller can choose to bind it as `let` or `var` to control rebinding.

---

## Implementation Phases

### Phase A — Lexer: add `TK_VAR`

Add `var` as a keyword. `TK_MUT` stays (still used as a type prefix).
Update `TK_COUNT` static asserts.

**Commit:** `feat(lex): add var keyword`

---

### Phase B — Parser: `var` for mutable bindings, remove `mut` from param names

1. In `parse_var_decl`: accept `var` (→ `mutable_ = true`) in addition to `let` (→ `mutable_ = false`). Remove `let mut` parsing — `mut` after `let` is now a type prefix only.
2. In `parse_params`: remove the `mut` prefix before the parameter name. `mut` now only appears in the type (handled by `parse_type_name`).
3. `parse_type_name` already handles `mut` as a type prefix — no change needed.

**Commit:** `feat(parse): var for mutable bindings; mut is type-only`

---

### Phase C — Type system: track value mutability in TY_STRUCT and TY_REF

Currently `mut` is stripped by `resolve_type`. Instead:

1. Add a `bool mutable_` field to `TY_STRUCT` and `TY_REF` type representations (or use a wrapper `TY_MUT` kind — simpler to add `mutable_` to the existing struct/ref payload).
2. `mut &Node` → `TY_REF { inner=Node, mutable_=true }` 
3. `mut Point` → `TY_STRUCT { ..., mutable_=true }`
4. Update `type_to_string`, `types_equal`, `is_assignable` for the new field.
5. `is_assignable`: `mut T` is assignable to `T` (you can pass a writable value where a read-only is expected), but not the reverse.

**Commit:** `feat(types): track value mutability in TY_REF and TY_STRUCT`

---

### Phase D — Typechecker: enforce value mutability

1. **Field writes**: `tc_assignment_expr` and `is_mutable_lvalue` — reject writes to fields of a non-`mut` type, regardless of `let`/`var`.
2. **`mut` param check**: remove the old `mut_params` BoolList from `TY_FUNCTION` — it is no longer needed. Mutability is now on the type itself.
3. **`alloc`**: returns `mut &T` (already correct semantically, now needs the `mutable_=true` flag).
4. **Variable declarations**: `let`/`var` only controls `scope_declare(..., mutable_=...)` for rebinding checks. Field write checks use the type's `mutable_` flag.

**Commit:** `feat(tc): enforce value mutability via mut type flag`

---

### Phase E — Codegen: no functional changes needed

Codegen doesn't need to change — `mut` is purely a compile-time concept. The `mut_params` BoolList removal from `TY_FUNCTION` means `gen_function_decl` no longer reads it, but struct layout and IR are unaffected.

**Commit:** `chore(codegen): remove mut_params from function type codegen`

---

### Phase F — Update tests and examples

1. Replace all `let mut x` → `var x` in test strings and examples.
2. Replace all `fn f(mut p: T)` → `fn f(p: mut T)`.
3. Add new tests:
   - Writing to a `let x: mut Point` is allowed
   - Writing to a `let x: Point` is rejected
   - Passing `mut &Node` where `&Node` expected is allowed (downgrade)
   - Passing `&Node` where `mut &Node` expected is rejected

**Commit:** `test: update all tests and examples for new mut semantics`

---

## Open Questions (deferred)

- `mut` on primitive types (`mut i64`) — reserved for future reference-to-primitive use case
- `if let` safe unwrapping — already noted as future work
- Method syntax — `mut` self parameter would fit naturally: `fn (self: mut &Node) update()`
