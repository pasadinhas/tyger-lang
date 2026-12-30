#include "test_runner.h"
#include "lexer.h"
#include "parser.h"
#include "typechecker.h"
#include "codegen.h"
#include "arena.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <sys/stat.h>

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static Arena g_arena;

// Compile a Tyger source string, link it, run it, and capture stdout.
// Returns true if compilation + run succeeded and stdout matches `expected`.
// Writes diagnostic to stderr on failure.
static bool compile_and_run(const char *src, const char *expected_output) {
    // 1. Lex
    LexResult lr = lex(sv_from_cstr(src), &g_arena);
    if (lr.error) {
        fprintf(stderr, "  lex error: %s\n", lr.error);
        return false;
    }

    // 2. Parse
    ParseResult pr = parse(&lr.tokens, &g_arena);
    if (pr.error) {
        fprintf(stderr, "  parse error: %s\n", pr.error);
        return false;
    }

    // 3. Typecheck
    Context ctx;
    context_init(&ctx, &g_arena);
    if (!typecheck((Node *)pr.program, &ctx)) {
        fprintf(stderr, "  typecheck error: %s\n", ctx.errbuf);
        return false;
    }

    // 4. Codegen → .ll file
    // Ensure out/ exists (tests run from tygerc/ directory)
    mkdir("out", 0755);
    const char *ll_path  = "out/tyger_test.ll";
    const char *bin_path = "out/tyger_test_bin";

    CodegenResult cr = codegen(pr.program, ll_path, &g_arena);
    if (cr.error) {
        fprintf(stderr, "  codegen error: %s\n", cr.error);
        return false;
    }

    // 5. Compile .ll → binary using clang
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "clang %s -o %s 2>out/tyger_clang_err.txt",
             ll_path, bin_path);
    if (system(cmd) != 0) {
        fprintf(stderr, "  clang compilation failed. IR:\n");
        FILE *f = fopen(ll_path, "r");
        if (f) { char line[256]; while (fgets(line, sizeof(line), f)) fprintf(stderr, "    %s", line); fclose(f); }
        fprintf(stderr, "  clang stderr:\n");
        f = fopen("out/tyger_clang_err.txt", "r");
        if (f) { char line[256]; while (fgets(line, sizeof(line), f)) fprintf(stderr, "    %s", line); fclose(f); }
        return false;
    }

    // 6. Run and capture stdout
    char run_cmd[256];
    snprintf(run_cmd, sizeof(run_cmd), "%s 2>/dev/null", bin_path);
    FILE *pipe = popen(run_cmd, "r");
    if (!pipe) {
        fprintf(stderr, "  failed to run binary\n");
        return false;
    }

    char output[1024] = {0};
    size_t pos = 0;
    int c;
    while ((c = fgetc(pipe)) != EOF && pos < sizeof(output) - 1) {
        output[pos++] = (char)c;
    }
    output[pos] = '\0';
    int exit_code = pclose(pipe);
    (void)exit_code;

    if (strcmp(output, expected_output) != 0) {
        fprintf(stderr, "  output mismatch:\n");
        fprintf(stderr, "    expected: %s\n", expected_output);
        fprintf(stderr, "    got:      %s\n", output);
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void test_printf_hello() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn main() -> i32 {\n"
        "  printf(\"hello\\n\");\n"
        "}\n",
        "hello\n"
    ));
}

static void test_factorial() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn factorial(n: i64) -> i64 {\n"
        "  if n < 2 return 1;\n"
        "  else return n * factorial(n - 1);\n"
        "}\n"
        "fn main() -> i32 {\n"
        "  printf(\"%lld\\n\", factorial(5));\n"
        "}\n",
        "120\n"
    ));
}

static void test_arithmetic() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn main() -> i32 {\n"
        "  printf(\"%lld\\n\", 3 + 4 * 2);\n"
        "}\n",
        "11\n"
    ));
}

static void test_variable_and_assignment() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn main() -> i32 {\n"
        "  var x = 10;\n"
        "  x = x + 5;\n"
        "  printf(\"%lld\\n\", x);\n"
        "}\n",
        "15\n"
    ));
}

static void test_if_else() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn max(a: i64, b: i64) -> i64 {\n"
        "  if a > b return a;\n"
        "  else return b;\n"
        "}\n"
        "fn main() -> i32 {\n"
        "  printf(\"%lld\\n\", max(3, 7));\n"
        "}\n",
        "7\n"
    ));
}

static void test_multiple_functions() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn double(n: i64) -> i64 { return n * 2; }\n"
        "fn triple(n: i64) -> i64 { return n * 3; }\n"
        "fn main() -> i32 {\n"
        "  printf(\"%lld %lld\\n\", double(5), triple(5));\n"
        "}\n",
        "10 15\n"
    ));
}

static void test_while_loop() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn main() -> i32 {\n"
        "  var n = 3;\n"
        "  while n > 0 {\n"
        "    printf(\"%lld\\n\", n);\n"
        "    n = n - 1;\n"
        "  }\n"
        "}\n",
        "3\n2\n1\n"
    ));
}

static void test_while_break() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn main() -> i32 {\n"
        "  var n = 5;\n"
        "  while n > 0 {\n"
        "    if n == 3 break;\n"
        "    printf(\"%lld\\n\", n);\n"
        "    n = n - 1;\n"
        "  }\n"
        "}\n",
        "5\n4\n"
    ));
}

static void test_while_continue() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn main() -> i32 {\n"
        "  var n = 5;\n"
        "  while n > 0 {\n"
        "    n = n - 1;\n"
        "    if n == 3 continue;\n"
        "    printf(\"%lld\\n\", n);\n"
        "  }\n"
        "}\n",
        "4\n2\n1\n0\n"
    ));
}

static void test_struct_field_read() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: f64; y: f64; }\n"
        "fn main() -> i32 {\n"
        "  let p = Point{x=3.0, y=4.0};\n"
        "  printf(\"%g %g\\n\", p.x, p.y);\n"
        "}\n",
        "3 4\n"
    ));
}

static void test_struct_passed_to_function() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: f64; y: f64; }\n"
        "fn print_point(p: Point) -> i64 {\n"
        "  printf(\"%g %g\\n\", p.x, p.y);\n"
        "  return 0;\n"
        "}\n"
        "fn main() -> i32 {\n"
        "  let p = Point{x=1.0, y=2.0};\n"
        "  print_point(p);\n"
        "}\n",
        "1 2\n"
    ));
}

static void test_struct_mut_param_edits_own_copy() {
    // A mut value parameter is the function's own copy; the caller's value
    // is unchanged
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: f64; y: f64; }\n"
        "fn zero_x(p: mut Point) -> f64 { p.x = 0.0; return p.x; }\n"
        "fn main() -> i32 {\n"
        "  let p = Point{x=5.0, y=9.0};\n"
        "  printf(\"%g \", zero_x(p));\n"
        "  printf(\"%g %g\\n\", p.x, p.y);\n"
        "}\n",
        "0 5 9\n"
    ));
}

static void test_struct_copy_on_declaration() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: i64; y: i64; }\n"
        "fn main() -> i32 {\n"
        "  let a = mut Point{x=1, y=2};\n"
        "  let b: mut Point = a;\n"
        "  b.x = 9;\n"
        "  printf(\"%lld %lld\\n\", a.x, b.x);\n"
        "  return 0;\n"
        "}\n",
        "1 9\n"
    ));
}

static void test_struct_copy_on_assignment() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: i64; y: i64; }\n"
        "fn main() -> i32 {\n"
        "  let a = mut Point{x=1, y=2};\n"
        "  var b = Point{x=0, y=0};\n"
        "  b = a;\n"
        "  a.x = 50;\n"
        "  printf(\"%lld %lld %lld\\n\", a.x, b.x, b.y);\n"
        "  return 0;\n"
        "}\n",
        "50 1 2\n"
    ));
}

static void test_struct_returned_by_value() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: i64; y: i64; }\n"
        "fn make(x: i64) -> Point { let p = Point{x=x, y=x*2}; return p; }\n"
        "fn main() -> i32 {\n"
        "  let a = make(3);\n"
        "  let b = make(5);\n"
        "  printf(\"%lld %lld %lld %lld\\n\", a.x, a.y, b.x, b.y);\n"
        "  return 0;\n"
        "}\n",
        "3 6 5 10\n"
    ));
}

static void test_struct_field_slot_reassigned() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: i64; y: i64; }\n"
        "struct Rect { origin: Point; size: Point; }\n"
        "fn main() -> i32 {\n"
        "  let r = mut Rect{origin=Point{x=0, y=0}, size=Point{x=1, y=1}};\n"
        "  let s = Point{x=30, y=40};\n"
        "  r.size = s;\n"
        "  printf(\"%lld %lld %lld\\n\", r.origin.x, r.size.x, r.size.y);\n"
        "  return 0;\n"
        "}\n",
        "0 30 40\n"
    ));
}

static void test_write_through_mut_ref_param() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: i64; y: i64; }\n"
        "fn move_right(p: &mut Point) -> i64 { p.x = p.x + 1; return 0; }\n"
        "fn main() -> i32 {\n"
        "  let p = mut Point{x=1, y=2};\n"
        "  move_right(&p);\n"
        "  move_right(&p);\n"
        "  printf(\"%lld\\n\", p.x);\n"
        "  return 0;\n"
        "}\n",
        "3\n"
    ));
}

static void test_optional_struct_written_in_place() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: i64; y: i64; }\n"
        "fn main() -> i32 {\n"
        "  let o: mut Point? = Point{x=1, y=2};\n"
        "  o!.y = 77;\n"
        "  printf(\"%lld %lld\\n\", o!.x, o!.y);\n"
        "  return 0;\n"
        "}\n",
        "1 77\n"
    ));
}

static void test_optional_struct_is_a_copy() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: i64; y: i64; }\n"
        "fn main() -> i32 {\n"
        "  let p = mut Point{x=1, y=2};\n"
        "  let o: Point? = p;\n"
        "  p.x = 9;\n"
        "  printf(\"%lld\\n\", o!.x);\n"
        "  return 0;\n"
        "}\n",
        "1\n"
    ));
}

static void test_reference_variable_rebinding() {
    // Rebinding a reference variable must not write through the old reference
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Box { v: i64; }\n"
        "fn main() -> i32 {\n"
        "  let a = alloc Box{v = 1};\n"
        "  let b = alloc Box{v = 2};\n"
        "  var r: &Box = a;\n"
        "  r = b;\n"
        "  printf(\"%lld %lld %lld\\n\", a.v, b.v, r.v);\n"
        "  free a;\n"
        "  free b;\n"
        "  return 0;\n"
        "}\n",
        "1 2 2\n"
    ));
}

static void test_literal_pinned_to_i32() {
    // Literal 0 should be accepted as i32 and produce the right output
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn add(a: i32, b: i32) -> i32 { return a; }\n"
        "fn main() -> i32 {\n"
        "  let x: i32 = 7;\n"
        "  printf(\"%d\\n\", add(x, 0));\n"
        "}\n",
        "7\n"
    ));
}

static void test_literal_pinned_to_f32_param() {
    // Integer literal 2 passed to f64 parameter (the structs.ty scenario)
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn double(x: f64) -> f64 { return x * 2; }\n"
        "fn main() -> i32 {\n"
        "  printf(\"%g\\n\", double(3));\n"
        "}\n",
        "6\n"
    ));
}

static void test_literal_return_i32() {
    // return 0 from -> i32 function
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn get() -> i32 { return 42; }\n"
        "fn main() -> i32 {\n"
        "  printf(\"%d\\n\", get());\n"
        "}\n",
        "42\n"
    ));
}

static void test_struct_field_write() {    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: f64; y: f64; }\n"
        "fn main() -> i32 {\n"
        "  var p = mut Point{x=1.0, y=2.0};\n"
        "  p.x = 99.0;\n"
        "  printf(\"%g %g\\n\", p.x, p.y);\n"
        "}\n",
        "99 2\n"
    ));
}

static void test_struct_field_compound_assign() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Counter { n: i64; }\n"
        "fn main() -> i32 {\n"
        "  var c = mut Counter{n=10};\n"
        "  c.n += 5;\n"
        "  printf(\"%lld\\n\", c.n);\n"
        "}\n",
        "15\n"
    ));
}

static void test_struct_chained_field_write() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Inner { v: i64; }\n"
        "struct Outer { inner: mut Inner; }\n"
        "fn main() -> i32 {\n"
        "  var o = mut Outer{inner=Inner{v=1}};\n"
        "  o.inner.v = 42;\n"
        "  printf(\"%lld\\n\", o.inner.v);\n"
        "}\n",
        "42\n"
    ));
}

static void test_struct_multiple_field_writes() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: f64; y: f64; }\n"
        "fn main() -> i32 {\n"
        "  var p = mut Point{x=0.0, y=0.0};\n"
        "  p.x = 3.0;\n"
        "  p.y = 4.0;\n"
        "  printf(\"%g %g\\n\", p.x, p.y);\n"
        "}\n",
        "3 4\n"
    ));
}

static void test_unwrap_value_optional() {
    // Unwrap an i64? that has a value
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn main() -> i32 {\n"
        "  let x: i64? = 99;\n"
        "  printf(\"%lld\\n\", x!);\n"
        "  return 0;\n"
        "}\n",
        "99\n"
    ));
}

static void test_unwrap_reassigned_optional() {
    // Unwrap after reassigning from none to a value
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn main() -> i32 {\n"
        "  var x: i32? = none;\n"
        "  x = 7;\n"
        "  printf(\"%d\\n\", x!);\n"
        "  return 0;\n"
        "}\n",
        "7\n"
    ));
}

static void test_alloc_and_read_field() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Point { x: i64; y: i64; }\n"
        "fn main() -> i32 {\n"
        "  let p = alloc Point{x = 3, y = 4};\n"
        "  printf(\"%lld %lld\\n\", p.x, p.y);\n"
        "  free p;\n"
        "  return 0;\n"
        "}\n",
        "3 4\n"
    ));
}

static void test_alloc_free_round_trip() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Box { value: i64; }\n"
        "fn main() -> i32 {\n"
        "  let b = alloc Box{value = 99};\n"
        "  printf(\"%lld\\n\", b.value);\n"
        "  free b;\n"
        "  printf(\"ok\\n\");\n"
        "  return 0;\n"
        "}\n",
        "99\nok\n"
    ));
}

static void test_linked_list_sum() {
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "struct Node { value: i64; next: &Node?; }\n"
        "fn prepend(head: &Node?, val: i64) -> &mut Node {\n"
        "  return alloc Node{value = val, next = head};\n"
        "}\n"
        "fn sum(head: &Node?) -> i64 {\n"
        "  var total: i64 = 0;\n"
        "  var cur = head;\n"
        "  while cur != none {\n"
        "    total = total + cur!.value;\n"
        "    cur = cur!.next;\n"
        "  }\n"
        "  return total;\n"
        "}\n"
        "fn main() -> i32 {\n"
        "  var list: &Node? = none;\n"
        "  list = prepend(list, 1);\n"
        "  list = prepend(list, 2);\n"
        "  list = prepend(list, 3);\n"
        "  printf(\"%lld\\n\", sum(list));\n"
        "  return 0;\n"
        "}\n",
        "6\n"
    ));
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

static void test_optional_none_literal_compiles() {
    // We can't easily inspect the optional value without unwrap (Phase 4),
    // so we just verify the program compiles and runs without crashing.
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn main() -> i32 {\n"
        "  let x: i64? = none;\n"
        "  printf(\"ok\\n\");\n"
        "  return 0;\n"
        "}\n",
        "ok\n"
    ));
}

static void test_optional_value_compiles() {
    // Assign a value to an optional, then reassign none — just verify it compiles.
    ASSERT(compile_and_run(
        "extern fn printf(fmt: ptr, ...) -> i32;\n"
        "fn main() -> i32 {\n"
        "  var x: i32? = 42;\n"
        "  x = none;\n"
        "  printf(\"ok\\n\");\n"
        "  return 0;\n"
        "}\n",
        "ok\n"
    ));
}

int main(void) {
    arena_init(&g_arena, 0);

    printf("=== Codegen end-to-end tests ===\n");
    RUN_TEST(test_printf_hello);
    RUN_TEST(test_factorial);
    RUN_TEST(test_arithmetic);
    RUN_TEST(test_variable_and_assignment);
    RUN_TEST(test_if_else);
    RUN_TEST(test_multiple_functions);

    printf("\n=== While loop tests ===\n");
    RUN_TEST(test_while_loop);
    RUN_TEST(test_while_break);
    RUN_TEST(test_while_continue);

    printf("\n=== Untyped literal pinning ===\n");
    RUN_TEST(test_literal_pinned_to_i32);
    RUN_TEST(test_literal_pinned_to_f32_param);
    RUN_TEST(test_literal_return_i32);

    printf("\n=== Struct tests ===\n");    RUN_TEST(test_struct_field_read);
    RUN_TEST(test_struct_passed_to_function);
    RUN_TEST(test_struct_mut_param_edits_own_copy);
    RUN_TEST(test_struct_field_write);
    RUN_TEST(test_struct_field_compound_assign);
    RUN_TEST(test_struct_chained_field_write);
    RUN_TEST(test_struct_multiple_field_writes);

    printf("\n=== Value semantics and references ===\n");
    RUN_TEST(test_struct_copy_on_declaration);
    RUN_TEST(test_struct_copy_on_assignment);
    RUN_TEST(test_struct_returned_by_value);
    RUN_TEST(test_struct_field_slot_reassigned);
    RUN_TEST(test_write_through_mut_ref_param);
    RUN_TEST(test_optional_struct_written_in_place);
    RUN_TEST(test_optional_struct_is_a_copy);
    RUN_TEST(test_reference_variable_rebinding);

    printf("\n=== Optional types (T?) and none ===\n");
    RUN_TEST(test_optional_none_literal_compiles);
    RUN_TEST(test_optional_value_compiles);

    printf("\n=== Force-unwrap operator (!) ===\n");
    RUN_TEST(test_unwrap_value_optional);
    RUN_TEST(test_unwrap_reassigned_optional);

    printf("\n=== alloc / free ===\n");
    RUN_TEST(test_alloc_and_read_field);
    RUN_TEST(test_alloc_free_round_trip);
    RUN_TEST(test_linked_list_sum);

    arena_free(&g_arena);
    return TEST_RESULTS();
}
