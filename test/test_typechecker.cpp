#include "test_runner.h"
#include "lexer.h"
#include "parser.h"
#include "typechecker.h"
#include "arena.h"
#include <cstring>

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static Arena g_arena;

// Parse and typecheck a source string. Returns true on success.
// On failure, writes the error to `err_out` if non-NULL.
static bool must_typecheck(const char *src, const char **err_out) {
    LexResult lr = lex(sv_from_cstr(src), &g_arena);
    if (lr.error) { if (err_out) *err_out = lr.error; return false; }

    ParseResult pr = parse(&lr.tokens, &g_arena);
    if (pr.error) { if (err_out) *err_out = pr.error; return false; }

    Context ctx;
    context_init(&ctx, &g_arena);
    bool ok = typecheck((Node *)pr.program, &ctx);
    if (!ok && err_out) *err_out = arena_copy_str(&g_arena, ctx.errbuf, strlen(ctx.errbuf));
    return ok;
}

static bool tc_ok(const char *src) {
    return must_typecheck(src, NULL);
}

static bool tc_fails(const char *src) {
    return !must_typecheck(src, NULL);
}

// ---------------------------------------------------------------------------
// Valid programs — must typecheck without error
// ---------------------------------------------------------------------------

static void test_empty_program() {
    ASSERT(tc_ok(""));
}

static void test_numeric_literal() {
    ASSERT(tc_ok("let x = 42;"));
}

static void test_var_decl_with_type_hint() {
    ASSERT(tc_ok("let x: i64 = 42;"));
}

static void test_var_decl_boolean() {
    ASSERT(tc_ok("let b = true;"));
}

static void test_var_decl_string() {
    ASSERT(tc_ok("let s = \"hello\";"));
}

static void test_binary_arithmetic() {
    ASSERT(tc_ok("let x = 1 + 2;"));
    ASSERT(tc_ok("let x = 10 - 3 * 2;"));
}

static void test_comparison() {
    ASSERT(tc_ok("let b = 1 < 2;"));
    ASSERT(tc_ok("let b = 1 == 1;"));
}

static void test_function_decl() {
    ASSERT(tc_ok("fn add(a: i64, b: i64) -> i64 { return a; }"));
}

static void test_function_with_call() {
    ASSERT(tc_ok(
        "fn square(n: i64) -> i64 { return n * n; }\n"
        "fn main() -> i64 { return square(5); }\n"
    ));
}

static void test_extern_function() {
    ASSERT(tc_ok("extern fn puts(s: ptr) -> i32;"));
}

static void test_factorial() {
    ASSERT(tc_ok(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn factorial(n: i64) -> i64 {\n"
        "  if n < 2 return 1;\n"
        "  else return n * factorial(n - 1);\n"
        "}\n"
        "fn main() -> i32 {\n"
        "  printf(\"factorial(5) = %d\\n\", factorial(5));\n"
        "}\n"
    ));
}

static void test_if_statement() {
    ASSERT(tc_ok(
        "fn f(x: i64) -> i64 {\n"
        "  if x < 0 return 0;\n"
        "  else return x;\n"
        "}\n"
    ));
}

static void test_assignment() {
    ASSERT(tc_ok(
        "fn f() -> i64 {\n"
        "  var x = 1;\n"
        "  x = 2;\n"
        "  return x;\n"
        "}\n"
    ));
}

static void test_mutual_recursion() {
    // Both functions can call each other because of the two-pass hoisting
    ASSERT(tc_ok(
        "fn is_even(n: i64) -> boolean { return is_odd(n); }\n"
        "fn is_odd(n: i64) -> boolean  { return is_even(n); }\n"
    ));
}

// ---------------------------------------------------------------------------
// Type annotation check — verify the typechecker annotates node->type
// ---------------------------------------------------------------------------

static void test_node_type_annotated() {
    LexResult lr = lex(sv_from_cstr("let x = 42;"), &g_arena);
    ASSERT_NULL(lr.error);
    ParseResult pr = parse(&lr.tokens, &g_arena);
    ASSERT_NULL(pr.error);

    Context ctx;
    context_init(&ctx, &g_arena);
    ASSERT(typecheck((Node *)pr.program, &ctx));

    // The initialiser of the var decl should be annotated as i64
    AstVarDecl *decl = (AstVarDecl *)pr.program->body.data[0];
    ASSERT_NOT_NULL(decl->init->type);
    ASSERT(decl->init->type == TY_I64);
}

static void test_while_loop() {
    ASSERT(tc_ok(
        "fn f() -> i64 {\n"
        "  var n = 10;\n"
        "  while n > 0 { n = n - 1; }\n"
        "  return n;\n"
        "}\n"
    ));
}

static void test_while_with_break_continue() {
    ASSERT(tc_ok(
        "fn f() -> i64 {\n"
        "  var n = 10;\n"
        "  while n > 0 {\n"
        "    if n == 5 break;\n"
        "    if n == 8 continue;\n"
        "    n = n - 1;\n"
        "  }\n"
        "  return n;\n"
        "}\n"
    ));
}

// ---------------------------------------------------------------------------
// Structs
// ---------------------------------------------------------------------------

static void test_struct_decl_and_use() {
    ASSERT(tc_ok(
        "struct Point { x: f64; y: f64; }\n"
        "fn main() -> i64 {\n"
        "  let p = Point{x=1.0, y=2.0};\n"
        "  return 0;\n"
        "}\n"
    ));
}

static void test_struct_field_access() {
    ASSERT(tc_ok(
        "struct Point { x: f64; y: f64; }\n"
        "fn get_x(p: Point) -> f64 {\n"
        "  return p.x;\n"
        "}\n"
    ));
}

static void test_struct_mut_param_ok() {
    ASSERT(tc_ok(
        "struct Point { x: f64; y: f64; }\n"
        "fn zero(p: mut Point) -> i64 { return 0; }\n"
        "fn main() -> i64 {\n"
        "  var p = Point{x=1.0, y=2.0};\n"
        "  zero(p);\n"
        "  return 0;\n"
        "}\n"
    ));
}

static void test_struct_immut_field_write_rejected() {
    // A struct literal without mut is not writable, whatever the binding
    ASSERT(tc_fails(
        "struct Point { x: f64; y: f64; }\n"
        "fn f() -> i64 {\n"
        "  let p = Point{x=1.0, y=2.0};\n"
        "  p.x = 3.0;\n"
        "  return 0;\n"
        "}\n"
    ));
    ASSERT(tc_fails(
        "struct Point { x: f64; y: f64; }\n"
        "fn f() -> i64 {\n"
        "  var p = Point{x=1.0, y=2.0};\n"  // var allows rebinding only
        "  p.x = 3.0;\n"
        "  return 0;\n"
        "}\n"
    ));
}

static void test_struct_mut_field_write_ok() {
    // Short form: mut on the literal
    ASSERT(tc_ok(
        "struct Point { x: f64; y: f64; }\n"
        "fn f() -> i64 {\n"
        "  let p = mut Point{x=1.0, y=2.0};\n"
        "  p.x = 3.0;\n"
        "  return 0;\n"
        "}\n"
    ));
    // Long form: mut on the declared type
    ASSERT(tc_ok(
        "struct Point { x: f64; y: f64; }\n"
        "fn f() -> i64 {\n"
        "  let p: mut Point = Point{x=1.0, y=2.0};\n"
        "  p.x = 3.0;\n"
        "  return 0;\n"
        "}\n"
    ));
}

static void test_struct_chained_field_write_ok() {
    ASSERT(tc_ok(
        "struct Inner { v: i64; }\n"
        "struct Outer { inner: mut Inner; }\n"
        "fn f() -> i64 {\n"
        "  let o = mut Outer{inner=Inner{v=1}};\n"
        "  o.inner.v = 42;\n"
        "  return 0;\n"
        "}\n"
    ));
}

static void test_struct_chained_field_write_immut_rejected() {
    // The outer value isn't mut
    ASSERT(tc_fails(
        "struct Inner { v: i64; }\n"
        "struct Outer { inner: mut Inner; }\n"
        "fn f() -> i64 {\n"
        "  var o = Outer{inner=Inner{v=1}};\n"
        "  o.inner.v = 42;\n"
        "  return 0;\n"
        "}\n"
    ));
    // The field isn't mut
    ASSERT(tc_fails(
        "struct Inner { v: i64; }\n"
        "struct Outer { inner: Inner; }\n"
        "fn f() -> i64 {\n"
        "  let o = mut Outer{inner=Inner{v=1}};\n"
        "  o.inner.v = 42;\n"
        "  return 0;\n"
        "}\n"
    ));
}

static void test_struct_field_type_mismatch_on_assign() {
    ASSERT(tc_fails(
        "struct Point { x: f64; y: f64; }\n"
        "fn f() -> i64 {\n"
        "  var p = mut Point{x=1.0, y=2.0};\n"
        "  p.x = true;\n"  // type mismatch
        "  return 0;\n"
        "}\n"
    ));
}

static void test_error_assign_to_literal() {
    ASSERT(tc_fails("fn f() -> i64 { 5 = 3; return 0; }"));
}

static void test_error_assign_to_call_result() {
    ASSERT(tc_fails(
        "fn id(x: i64) -> i64 { return x; }\n"
        "fn f() -> i64 { id(1) = 2; return 0; }\n"
    ));
}

static void test_error_assign_to_immutable_var() {
    ASSERT(tc_fails(
        "fn f() -> i64 {\n"
        "  let x = 1;\n"
        "  x = 2;\n"
        "  return x;\n"
        "}\n"
    ));
}

// ---------------------------------------------------------------------------
// Error cases — struct errors
// ---------------------------------------------------------------------------

static void test_error_struct_unknown() {
    ASSERT(tc_fails("let p = Unknown{x=1.0};"));
}

static void test_error_struct_wrong_field() {
    ASSERT(tc_fails(
        "struct Point { x: f64; y: f64; }\n"
        "let p = Point{x=1.0, z=2.0};\n"
    ));
}

static void test_error_struct_missing_field() {
    ASSERT(tc_fails(
        "struct Point { x: f64; y: f64; }\n"
        "let p = Point{x=1.0};\n"
    ));
}

static void test_error_struct_field_type_mismatch() {
    ASSERT(tc_fails(
        "struct Point { x: f64; y: f64; }\n"
        "let p = Point{x=true, y=2.0};\n"
    ));
}

static void test_pass_value_to_mut_param_ok() {
    // Struct arguments are copied, so a non-mut value can be passed to a
    // mut parameter: the function only edits its own copy
    ASSERT(tc_ok(
        "struct Point { x: f64; y: f64; }\n"
        "fn zero(p: mut Point) -> i64 { p.x = 0.0; return 0; }\n"
        "fn main() -> i64 {\n"
        "  let p: Point = Point{x=1.0, y=2.0};\n"
        "  zero(p);\n"
        "  return 0;\n"
        "}\n"
    ));
}

// ---------------------------------------------------------------------------
// Untyped literal pinning
// ---------------------------------------------------------------------------

static void test_literal_pinned_to_declared_type() {
    // Integer literal pinned to i32 via type hint
    ASSERT(tc_ok("let x: i32 = 0;"));
    ASSERT(tc_ok("let x: i8  = 100;"));
    ASSERT(tc_ok("let x: u64 = 42;"));
    // Float literal pinned to f32
    ASSERT(tc_ok("let x: f32 = 1.0;"));
}

static void test_literal_pinned_in_return() {
    // return 0 from i32 function — the classic case
    ASSERT(tc_ok("fn f() -> i32 { return 0; }"));
    ASSERT(tc_ok("fn f() -> i8  { return 1; }"));
    ASSERT(tc_ok("fn f() -> f32 { return 1; }"));   // int literal into float return
    ASSERT(tc_ok("fn f() -> f32 { return 1.5; }"));
}

static void test_literal_pinned_in_call() {
    // Integer literal passed to i32 parameter
    ASSERT(tc_ok(
        "fn f(x: i32) -> i32 { return x; }\n"
        "fn g() -> i32 { return f(0); }\n"
    ));
    // Integer literal passed to f64 parameter
    ASSERT(tc_ok(
        "fn scale(x: f64) -> f64 { return x; }\n"
        "fn g() -> f64 { return scale(2); }\n"
    ));
}

static void test_literal_pinned_in_assignment() {
    ASSERT(tc_ok(
        "fn f() -> i32 {\n"
        "  var x: i32 = 0;\n"
        "  x = 5;\n"
        "  return x;\n"
        "}\n"
    ));
}

static void test_literal_default_without_hint() {
    // No hint → defaults to i64 / f64, so i64 is the inferred type
    ASSERT(tc_ok("let x = 42;"));
    ASSERT(tc_ok("let x = 3.14;"));
}

static void test_error_literal_overflow_i8() {
    // 300 doesn't fit in i8
    ASSERT(tc_fails("let x: i8 = 300;"));
}

static void test_error_literal_overflow_u8() {
    // 256 doesn't fit in u8
    ASSERT(tc_fails("let x: u8 = 256;"));
}

static void test_error_float_literal_not_assignable_to_int() {
    // Float literal cannot be assigned to an integer type
    ASSERT(tc_fails("let x: i32 = 1.5;"));
}

static void test_error_undeclared_identifier() {
    ASSERT(tc_fails("let x = y;"));
}

static void test_error_type_mismatch_hint() {
    // i32 variable cannot hold a boolean
    ASSERT(tc_fails("let x: i32 = true;"));
}

static void test_error_wrong_arg_count() {
    ASSERT(tc_fails(
        "fn f(a: i64) -> i64 { return a; }\n"
        "fn g() -> i64 { return f(1, 2); }\n"
    ));
}

static void test_error_wrong_arg_count_too_few() {
    ASSERT(tc_fails(
        "fn f(a: i64, b: i64) -> i64 { return a; }\n"
        "fn g() -> i64 { return f(1); }\n"
    ));
}

static void test_error_return_type_mismatch() {
    ASSERT(tc_fails("fn f() -> i64 { return true; }"));
}

static void test_error_if_non_boolean_condition() {
    ASSERT(tc_fails("fn f() -> i64 { if 1 return 0; }"));
}

static void test_error_redeclare_in_same_scope() {
    ASSERT(tc_fails("let x = 1; let x = 2;"));
}

static void test_error_call_non_function() {
    ASSERT(tc_fails(
        "fn f() -> i64 {\n"
        "  let x = 1;\n"
        "  return x(2);\n"  // x is i64, not callable
        "}\n"
    ));
}

static void test_error_arithmetic_on_bool() {
    ASSERT(tc_fails("let x = true + 1;"));
}

static void test_error_unknown_type() {
    ASSERT(tc_fails("let x: Banana = 1;"));
}

static void test_error_while_non_boolean_condition() {
    ASSERT(tc_fails("fn f() -> i64 { while 1 { } }"));
}

static void test_error_break_outside_loop() {
    ASSERT(tc_fails("fn f() -> i64 { break; }"));
}

static void test_error_continue_outside_loop() {
    ASSERT(tc_fails("fn f() -> i64 { continue; }"));
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Reference types (&T)
// ---------------------------------------------------------------------------

static void test_ref_as_param() {
    // &T as a parameter type — just type-checks, no construction yet
    ASSERT(tc_ok(
        "struct Node { value: i64; }\n"
        "fn get_value(n: &Node) -> i64 { return n.value; }\n"
    ));
}

static void test_ref_as_return_type() {
    // &mut T as a return type is valid syntax
    ASSERT(tc_ok(
        "struct Node { value: i64; }\n"
        "fn identity(n: &Node) -> &Node { return n; }\n"
    ));
}

static void test_ref_optional() {
    // &T? is valid — optional reference
    ASSERT(tc_ok(
        "struct Node { value: i64; }\n"
        "fn maybe(n: &Node?) -> &Node? { return n; }\n"
    ));
}

static void test_ref_field_access_auto_deref() {
    // Field access on &T auto-derefs to T
    ASSERT(tc_ok(
        "struct Point { x: i64; y: i64; }\n"
        "fn get_x(p: &Point) -> i64 { return p.x; }\n"
    ));
}

static void test_error_ref_optional_field_access_rejected() {
    // Field access on &T? requires unwrap first
    ASSERT(tc_fails(
        "struct Point { x: i64; y: i64; }\n"
        "fn get_x(p: &Point?) -> i64 { return p.x; }\n"
    ));
}

static void test_none_in_struct_literal_field() {
    // none used as a struct literal field value should be pinned to the field type
    ASSERT(tc_ok(
        "struct Node { value: i64; next: &Node?; }\n"
        "fn f() -> i32 {\n"
        "  let n = Node{value = 1, next = none};\n"
        "  return 0;\n"
        "}\n"
    ));
}

static void test_error_none_in_non_optional_struct_field() {
    // none cannot be assigned to a non-optional field
    ASSERT(tc_fails(
        "struct Pair { a: i64; b: i64; }\n"
        "fn f() -> i32 {\n"
        "  let p = Pair{a = 1, b = none};\n"
        "  return 0;\n"
        "}\n"
    ));
}

// ---------------------------------------------------------------------------
// alloc / free
// ---------------------------------------------------------------------------

static void test_alloc_returns_ref() {
    ASSERT(tc_ok(
        "struct Node { value: i64; next: &Node?; }\n"
        "fn f() -> &Node { return alloc Node{value = 1, next = none}; }\n"
    ));
}

static void test_alloc_with_init() {
    ASSERT(tc_ok(
        "struct Point { x: i64; y: i64; }\n"
        "fn f() -> &Point { return alloc Point{x = 1, y = 2}; }\n"
    ));
}

static void test_alloc_ref_assignable_to_optional_ref() {
    // &T is assignable to &T?
    ASSERT(tc_ok(
        "struct Node { value: i64; next: &Node?; }\n"
        "fn f() -> i32 {\n"
        "  var head: &Node? = none;\n"
        "  head = alloc Node{value = 42, next = none};\n"
        "  return 0;\n"
        "}\n"
    ));
}

static void test_error_free_non_ref() {
    ASSERT(tc_fails(
        "fn f() -> i32 { let x: i64 = 1; free x; return 0; }\n"
    ));
}

// ---------------------------------------------------------------------------
// Force-unwrap operator (!)
// ---------------------------------------------------------------------------

static void test_unwrap_optional_gives_inner_type() {
    // x! where x:i64? gives i64
    ASSERT(tc_ok(
        "fn f() -> i64 {\n"
        "  let x: i64? = 42;\n"
        "  return x!;\n"
        "}\n"
    ));
}

static void test_unwrap_ref_optional() {
    // n! where n:&Node? gives &Node
    ASSERT(tc_ok(
        "struct Node { value: i64; next: &Node?; }\n"
        "fn get(n: &Node?) -> &Node { return n!; }\n"
    ));
}

static void test_unwrap_chained_field_access() {
    // n!.value where n:&Node? — unwrap then field access
    ASSERT(tc_ok(
        "struct Node { value: i64; next: &Node?; }\n"
        "fn get_val(n: &Node?) -> i64 { return n!.value; }\n"
    ));
}

static void test_error_unwrap_non_optional() {
    // ! on a non-optional is a type error
    ASSERT(tc_fails(
        "fn f() -> i64 {\n"
        "  let x: i64 = 42;\n"
        "  return x!;\n"
        "}\n"
    ));
}

static void test_error_unwrap_result_wrong_type() {
    // unwrapping i64? gives i64, not i32
    ASSERT(tc_fails(
        "fn want_i32(x: i32) -> i32 { return x; }\n"
        "fn f() -> i32 {\n"
        "  let x: i64? = 42;\n"
        "  return want_i32(x!);\n"
        "}\n"
    ));
}

// ---------------------------------------------------------------------------
// Optional types (T?) and none
// ---------------------------------------------------------------------------

static void test_optional_var_decl_with_none() {
    ASSERT(tc_ok("let x: i64? = none;"));
    ASSERT(tc_ok("let x: boolean? = none;"));
    ASSERT(tc_ok("var x: i32? = none;"));
}

static void test_optional_var_decl_with_value() {
    // T is assignable to T?
    ASSERT(tc_ok("let x: i64? = 42;"));
    ASSERT(tc_ok("let x: i32? = 7;"));
}

static void test_optional_param_and_return() {
    // Optional as parameter type and return type
    ASSERT(tc_ok(
        "fn maybe(x: i64?) -> i64? { return x; }\n"
    ));
}

static void test_none_assigned_to_optional() {
    // none can be assigned to an existing optional variable
    ASSERT(tc_ok(
        "fn f() -> i64? {\n"
        "  var x: i64? = 42;\n"
        "  x = none;\n"
        "  return x;\n"
        "}\n"
    ));
}

static void test_value_assigned_to_optional() {
    // A plain value can be assigned to an optional variable
    ASSERT(tc_ok(
        "fn f() -> i64? {\n"
        "  var x: i64? = none;\n"
        "  x = 99;\n"
        "  return x;\n"
        "}\n"
    ));
}

static void test_error_none_without_context() {
    // none with no type context is an error
    ASSERT(tc_fails("let x = none;"));
}

static void test_error_optional_not_assignable_to_inner() {
    // T? cannot be used where T is expected
    ASSERT(tc_fails(
        "fn want_int(x: i64) -> i64 { return x; }\n"
        "fn f() -> i64 {\n"
        "  let x: i64? = 42;\n"
        "  return want_int(x);\n"
        "}\n"
    ));
}

// ---------------------------------------------------------------------------
// Mutability: let/var control rebinding; mut on a type controls writing
// its contents. A write through a path needs every step to be writable.
// ---------------------------------------------------------------------------

static const char *MUT_DECLS =
    "struct Node { value: i64; next: &mut Node?; }\n"
    "struct Holder { rw: &mut Node; ro: &Node; }\n";

static bool tc_ok_with(const char *decls, const char *src) {
    char buf[2048];
    snprintf(buf, sizeof(buf), "%s%s", decls, src);
    return tc_ok(buf);
}

static void test_mut_ref_dot_mut_field_write_ok() {
    ASSERT(tc_ok_with(MUT_DECLS, "fn f(h: &mut Holder) -> i64 { h.rw.value = 1; return 0; }"));
}

static void test_mut_ref_dot_non_mut_field_write_rejected() {
    ASSERT(!tc_ok_with(MUT_DECLS, "fn f(h: &mut Holder) -> i64 { h.ro.value = 1; return 0; }"));
}

static void test_ref_dot_mut_field_write_rejected() {
    ASSERT(!tc_ok_with(MUT_DECLS, "fn f(h: &Holder) -> i64 { h.rw.value = 1; return 0; }"));
}

static void test_ref_dot_non_mut_field_write_rejected() {
    ASSERT(!tc_ok_with(MUT_DECLS, "fn f(h: &Holder) -> i64 { h.ro.value = 1; return 0; }"));
}

static void test_write_through_unwrap_follows_path() {
    // Unwrapping doesn't bypass the check
    ASSERT(tc_ok_with(MUT_DECLS,
        "fn f(n: &mut Node) -> i64 { n.next!.value = 1; return 0; }"));
    ASSERT(!tc_ok_with(MUT_DECLS,
        "fn f(n: &Node) -> i64 { n.next!.value = 1; return 0; }"));
}

static void test_reassign_field_slot_needs_writable_parent() {
    // Reassigning the reference stored in a field writes the parent's memory
    ASSERT(tc_ok_with(MUT_DECLS,
        "fn f(h: &mut Holder, n: &Node) -> i64 { h.ro = n; return 0; }"));
    ASSERT(!tc_ok_with(MUT_DECLS,
        "fn f(h: &Holder, n: &Node) -> i64 { h.ro = n; return 0; }"));
}

static void test_read_through_readonly_path_drops_mut() {
    // h.rw read through &Holder is &Node, so it can't be passed as &mut Node
    ASSERT(!tc_ok_with(MUT_DECLS,
        "fn g(n: &mut Node) -> i64 { return 0; }\n"
        "fn f(h: &Holder) -> i64 { return g(h.rw); }"));
    ASSERT(tc_ok_with(MUT_DECLS,
        "fn g(n: &mut Node) -> i64 { return 0; }\n"
        "fn f(h: &mut Holder) -> i64 { return g(h.rw); }"));
}

static void test_let_does_not_block_writes_through_mut_ref() {
    ASSERT(tc_ok_with(MUT_DECLS,
        "fn f() -> i64 { let n = alloc Node{value = 1, next = none}; n.value = 2; return 0; }"));
}

static void test_let_blocks_rebinding_only() {
    ASSERT(!tc_ok_with(MUT_DECLS,
        "fn f() -> i64 { let n = alloc Node{value = 1, next = none};\n"
        "  n = alloc Node{value = 2, next = none}; return 0; }"));
    ASSERT(tc_ok_with(MUT_DECLS,
        "fn f() -> i64 { var n = alloc Node{value = 1, next = none};\n"
        "  n = alloc Node{value = 2, next = none}; return 0; }"));
}

static void test_var_value_can_be_rebound() {
    ASSERT(tc_ok(
        "struct Point { x: i64; y: i64; }\n"
        "fn f() -> i64 { var p = Point{x=1, y=2}; p = Point{x=3, y=4}; return 0; }"));
}

static void test_param_is_not_rebindable() {
    ASSERT(tc_fails("fn f(x: i64) -> i64 { x = 2; return x; }"));
}

static void test_mut_value_param_writable_in_body() {
    ASSERT(tc_ok(
        "struct Point { x: i64; y: i64; }\n"
        "fn f(p: mut Point) -> i64 { p.x = 1; return p.x; }"));
    ASSERT(tc_fails(
        "struct Point { x: i64; y: i64; }\n"
        "fn f(p: Point) -> i64 { p.x = 1; return p.x; }"));
}

static void test_inferred_copy_drops_mut() {
    // `var q = p;` copies p; q is only writable if that's visible at q
    ASSERT(tc_fails(
        "struct Point { x: i64; y: i64; }\n"
        "fn f() -> i64 { let p = mut Point{x=1, y=2}; var q = p; q.x = 5; return 0; }"));
    ASSERT(tc_ok(
        "struct Point { x: i64; y: i64; }\n"
        "fn f() -> i64 { let p = mut Point{x=1, y=2}; let q: mut Point = p; q.x = 5; return 0; }"));
}

static void test_mut_on_reference_rejected() {
    ASSERT(tc_fails("struct Node { v: i64; }\nfn f(n: mut &Node) -> i64 { return 0; }"));
}

static void test_mut_on_primitive_rejected() {
    ASSERT(tc_fails("fn f(n: mut i64) -> i64 { return 0; }"));
}

static void test_readonly_ref_not_assignable_to_mut_ref() {
    ASSERT(tc_fails(
        "struct Node { v: i64; }\n"
        "fn f(n: &Node) -> &mut Node { return n; }"));
    ASSERT(tc_ok(
        "struct Node { v: i64; }\n"
        "fn f(n: &mut Node) -> &Node { return n; }"));
}

static void test_storing_readonly_ref_in_mut_field_rejected() {
    // A &Node can't become writable by being stored in a &mut Node? field
    ASSERT(!tc_ok_with(MUT_DECLS,
        "fn f(head: &Node?) -> &mut Node { return alloc Node{value = 1, next = head}; }"));
}

static void test_write_to_temporary_rejected() {
    ASSERT(tc_fails(
        "struct Point { x: i64; y: i64; }\n"
        "fn mk() -> mut Point { return Point{x=1, y=2}; }\n"
        "fn f() -> i64 { mk().x = 1; return 0; }"));
}

static void test_assign_through_unwrap_rejected() {
    ASSERT(tc_fails(
        "fn f() -> i64 { var x: i64? = 1; x! = 2; return 0; }"));
}

static void test_mut_optional_value_write_through_unwrap() {
    ASSERT(tc_ok(
        "struct Point { x: i64; y: i64; }\n"
        "fn f() -> i64 { let o: mut Point? = Point{x=1, y=2}; o!.x = 5; return 0; }"));
    ASSERT(tc_fails(
        "struct Point { x: i64; y: i64; }\n"
        "fn f() -> i64 { let o: Point? = Point{x=1, y=2}; o!.x = 5; return 0; }"));
}

// ---------------------------------------------------------------------------
// Address-of: &p is &T unless the context asks for &mut T
// ---------------------------------------------------------------------------

static void test_addr_of_defaults_to_readonly() {
    ASSERT(tc_ok(
        "struct Point { x: i64; y: i64; }\n"
        "fn g(p: &Point) -> i64 { return p.x; }\n"
        "fn f() -> i64 { let p = mut Point{x=1, y=2}; let r = &p; return g(r); }"));
    // The inferred &Point can't be used to write
    ASSERT(tc_fails(
        "struct Point { x: i64; y: i64; }\n"
        "fn f() -> i64 { let p = mut Point{x=1, y=2}; let r = &p; r.x = 3; return 0; }"));
}

static void test_addr_of_mut_from_context() {
    ASSERT(tc_ok(
        "struct Point { x: i64; y: i64; }\n"
        "fn g(p: &mut Point) -> i64 { p.x = 2; return 0; }\n"
        "fn f() -> i64 { let p = mut Point{x=1, y=2}; return g(&p); }"));
    ASSERT(tc_ok(
        "struct Point { x: i64; y: i64; }\n"
        "fn f() -> i64 { let p = mut Point{x=1, y=2}; let r: &mut Point = &p; r.x = 3; return 0; }"));
}

static void test_addr_of_mut_requires_mut_value() {
    ASSERT(tc_fails(
        "struct Point { x: i64; y: i64; }\n"
        "fn g(p: &mut Point) -> i64 { return 0; }\n"
        "fn f() -> i64 { let p = Point{x=1, y=2}; return g(&p); }"));
}

static void test_addr_of_non_struct_rejected() {
    ASSERT(tc_fails("fn f() -> i64 { let x = 1; let r = &x; return 0; }"));
}

static void test_return_addr_of_local_rejected() {
    ASSERT(tc_fails(
        "struct Point { x: i64; y: i64; }\n"
        "fn f() -> &Point { let p = Point{x=1, y=2}; return &p; }"));
    ASSERT(tc_fails(
        "struct Point { x: i64; y: i64; }\n"
        "fn f(p: Point) -> &Point { return &p; }"));
}

static void test_return_addr_of_through_ref_ok() {
    ASSERT(tc_ok(
        "struct Point { x: i64; y: i64; }\n"
        "struct Rect { origin: mut Point; }\n"
        "fn f(r: &mut Rect) -> &mut Point { return &r.origin; }"));
}

int main(void) {
    arena_init(&g_arena, 0);

    printf("=== Valid programs ===\n");
    RUN_TEST(test_empty_program);
    RUN_TEST(test_numeric_literal);
    RUN_TEST(test_var_decl_with_type_hint);
    RUN_TEST(test_var_decl_boolean);
    RUN_TEST(test_var_decl_string);
    RUN_TEST(test_binary_arithmetic);
    RUN_TEST(test_comparison);
    RUN_TEST(test_function_decl);
    RUN_TEST(test_function_with_call);
    RUN_TEST(test_extern_function);
    RUN_TEST(test_factorial);
    RUN_TEST(test_if_statement);
    RUN_TEST(test_assignment);
    RUN_TEST(test_mutual_recursion);

    printf("\n=== While loop ===\n");
    RUN_TEST(test_while_loop);
    RUN_TEST(test_while_with_break_continue);

    printf("\n=== Type annotation ===\n");
    RUN_TEST(test_node_type_annotated);

    printf("\n=== Structs ===\n");
    RUN_TEST(test_struct_decl_and_use);
    RUN_TEST(test_struct_field_access);
    RUN_TEST(test_struct_mut_param_ok);
    RUN_TEST(test_struct_immut_field_write_rejected);
    RUN_TEST(test_struct_mut_field_write_ok);
    RUN_TEST(test_struct_chained_field_write_ok);
    RUN_TEST(test_struct_chained_field_write_immut_rejected);
    RUN_TEST(test_struct_field_type_mismatch_on_assign);

    printf("\n=== Untyped literal pinning ===\n");
    RUN_TEST(test_literal_pinned_to_declared_type);
    RUN_TEST(test_literal_pinned_in_return);
    RUN_TEST(test_literal_pinned_in_call);
    RUN_TEST(test_literal_pinned_in_assignment);
    RUN_TEST(test_literal_default_without_hint);
    RUN_TEST(test_error_literal_overflow_i8);
    RUN_TEST(test_error_literal_overflow_u8);
    RUN_TEST(test_error_float_literal_not_assignable_to_int);

    printf("\n=== Error cases ===\n");
    RUN_TEST(test_error_undeclared_identifier);
    RUN_TEST(test_error_type_mismatch_hint);
    RUN_TEST(test_error_wrong_arg_count);
    RUN_TEST(test_error_wrong_arg_count_too_few);
    RUN_TEST(test_error_return_type_mismatch);
    RUN_TEST(test_error_if_non_boolean_condition);
    RUN_TEST(test_error_redeclare_in_same_scope);
    RUN_TEST(test_error_call_non_function);
    RUN_TEST(test_error_arithmetic_on_bool);
    RUN_TEST(test_error_unknown_type);
    RUN_TEST(test_error_while_non_boolean_condition);
    RUN_TEST(test_error_break_outside_loop);
    RUN_TEST(test_error_continue_outside_loop);
    RUN_TEST(test_error_assign_to_literal);
    RUN_TEST(test_error_assign_to_call_result);
    RUN_TEST(test_error_assign_to_immutable_var);

    printf("\n=== Struct error cases ===\n");
    RUN_TEST(test_error_struct_unknown);
    RUN_TEST(test_error_struct_wrong_field);
    RUN_TEST(test_error_struct_missing_field);
    RUN_TEST(test_error_struct_field_type_mismatch);
    RUN_TEST(test_pass_value_to_mut_param_ok);

    printf("\n=== Optional types (T?) and none ===\n");
    RUN_TEST(test_optional_var_decl_with_none);
    RUN_TEST(test_optional_var_decl_with_value);
    RUN_TEST(test_optional_param_and_return);
    RUN_TEST(test_none_assigned_to_optional);
    RUN_TEST(test_value_assigned_to_optional);
    RUN_TEST(test_error_none_without_context);
    RUN_TEST(test_error_optional_not_assignable_to_inner);

    printf("\n=== Reference types (&T) ===\n");
    RUN_TEST(test_ref_as_param);
    RUN_TEST(test_ref_as_return_type);
    RUN_TEST(test_ref_optional);
    RUN_TEST(test_ref_field_access_auto_deref);
    RUN_TEST(test_error_ref_optional_field_access_rejected);
    RUN_TEST(test_none_in_struct_literal_field);
    RUN_TEST(test_error_none_in_non_optional_struct_field);

    printf("\n=== Force-unwrap operator (!) ===\n");
    RUN_TEST(test_unwrap_optional_gives_inner_type);
    RUN_TEST(test_unwrap_ref_optional);
    RUN_TEST(test_unwrap_chained_field_access);
    RUN_TEST(test_error_unwrap_non_optional);
    RUN_TEST(test_error_unwrap_result_wrong_type);

    printf("\n=== alloc / free ===\n");
    RUN_TEST(test_alloc_returns_ref);
    RUN_TEST(test_alloc_with_init);
    RUN_TEST(test_alloc_ref_assignable_to_optional_ref);
    RUN_TEST(test_error_free_non_ref);

    printf("\n=== Mutability ===\n");
    RUN_TEST(test_mut_ref_dot_mut_field_write_ok);
    RUN_TEST(test_mut_ref_dot_non_mut_field_write_rejected);
    RUN_TEST(test_ref_dot_mut_field_write_rejected);
    RUN_TEST(test_ref_dot_non_mut_field_write_rejected);
    RUN_TEST(test_write_through_unwrap_follows_path);
    RUN_TEST(test_reassign_field_slot_needs_writable_parent);
    RUN_TEST(test_read_through_readonly_path_drops_mut);
    RUN_TEST(test_let_does_not_block_writes_through_mut_ref);
    RUN_TEST(test_let_blocks_rebinding_only);
    RUN_TEST(test_var_value_can_be_rebound);
    RUN_TEST(test_param_is_not_rebindable);
    RUN_TEST(test_mut_value_param_writable_in_body);
    RUN_TEST(test_inferred_copy_drops_mut);
    RUN_TEST(test_mut_on_reference_rejected);
    RUN_TEST(test_mut_on_primitive_rejected);
    RUN_TEST(test_readonly_ref_not_assignable_to_mut_ref);
    RUN_TEST(test_storing_readonly_ref_in_mut_field_rejected);
    RUN_TEST(test_write_to_temporary_rejected);
    RUN_TEST(test_assign_through_unwrap_rejected);
    RUN_TEST(test_mut_optional_value_write_through_unwrap);

    printf("\n=== Address-of ===\n");
    RUN_TEST(test_addr_of_defaults_to_readonly);
    RUN_TEST(test_addr_of_mut_from_context);
    RUN_TEST(test_addr_of_mut_requires_mut_value);
    RUN_TEST(test_addr_of_non_struct_rejected);
    RUN_TEST(test_return_addr_of_local_rejected);
    RUN_TEST(test_return_addr_of_through_ref_ok);

    arena_free(&g_arena);
    return TEST_RESULTS();
}
