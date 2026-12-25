#include <gtest/gtest.h>

#include <numkit/engine/nk_resolver.hpp>

namespace {

using namespace numkit;

bool hasCode(const keel::Array<NkDiagnostic> &diags, keel::StringRef code)
{
    for (const auto &d : diags) {
        if (d.code.as_ref() == code) return true;
    }
    return false;
}

bool hasErrorCode(const keel::Array<NkDiagnostic> &diags, keel::StringRef code)
{
    for (const auto &d : diags) {
        if (d.severity == NkDiagSeverity::Error && d.code.as_ref() == code) return true;
    }
    return false;
}

keel::String dumpDiags(const keel::Array<NkDiagnostic> &diags)
{
    keel::String out;
    for (const auto &d : diags) {
        out.append(d.code.as_ref());
        out.append(": ");
        out.append(d.message.as_ref());
        out.append("\n");
    }
    return out;
}

TEST(NkResolverFlowTest, DiagnosticsTable10_3ResolverRows)
{
    // foo(a, b; c)
    {
        auto p = resolveNkSource("foo = fn(a: f64, b: f64) { }\nfoo(1.0, 2.0; 3.0);\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:table_semicolon")) << dumpDiags(p.diagnostics).c_str();
    }
    // ifelse
    {
        auto p = resolveNkSource("x = ifelse(true, 1, 2);\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:ifelse_builtin")) << dumpDiags(p.diagnostics).c_str();
    }
    // A[:, 2] = []
    {
        auto p = resolveNkSource("A = zeros(3, 3);\nA[:, 2] = [];\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:slice_delete")) << dumpDiags(p.diagnostics).c_str();
    }
    // x == []
    {
        auto p = resolveNkSource("x = zeros(1, 3);\nb = (x == []);\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:compare_empty_mat")) << dumpDiags(p.diagnostics).c_str();
    }
    // x == f64
    {
        auto p = resolveNkSource("x: f64 = 1.0;\nb = (x == f64);\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:type_as_value")) << dumpDiags(p.diagnostics).c_str();
    }
    // onlyScalar(vec)
    {
        auto p = resolveNkSource(
            "onlyScalar = fn(x: f64) f64 { return x * 2.0; }\n"
            "v = [1.0, 2.0, 3.0];\n"
            "y = onlyScalar(v);\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:missing_broadcast_dot")) << dumpDiags(p.diagnostics).c_str();
    }
    // for x in A (2D matrix) & A[k] (2D matrix)
    {
        auto p = resolveNkSource("A = zeros(3, 3);\nfor x in A { print(x); }\ny = A[2];\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:nd_for_iter")) << dumpDiags(p.diagnostics).c_str();
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:nd_linear_index")) << dumpDiags(p.diagnostics).c_str();
    }
    // s[i] on UTF-8 str
    {
        auto p = resolveNkSource("s = \"hello\";\nc = s[1];\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:str_scalar_index")) << dumpDiags(p.diagnostics).c_str();
    }
    // app = AnalyzerApp; app.field (forgotten '()')
    {
        auto p = resolveNkSource(
            "AnalyzerApp = struct { sr: f64 = 48000.0; }\n"
            "app = AnalyzerApp;\n"
            "v = app.sr;\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:type_alias_as_value")) << dumpDiags(p.diagnostics).c_str();
    }
    // s1 + s2 on struct
    {
        auto p = resolveNkSource(
            "Quat = struct { w: f64; }\n"
            "q1 = Quat(1.0);\n"
            "q2 = Quat(2.0);\n"
            "q3 = q1 + q2;\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:struct_operator")) << dumpDiags(p.diagnostics).c_str();
    }
    // "gain = " + 3
    {
        auto p = resolveNkSource("s = \"gain = \" + 3;\n");
        EXPECT_TRUE(hasErrorCode(p.diagnostics, "nk:resolve:str_concat_non_str")) << dumpDiags(p.diagnostics).c_str();
    }
}

TEST(NkResolverFlowTest, SplitBindingDeadShadowAndLocalRecFn)
{
    auto split = resolveNkSource(
        "x = 10;\n"
        "f = fn() i64 {\n"
        "    x = x + 1;\n"
        "    return x;\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(split.diagnostics, "nk:resolve:split_binding"))
        << dumpDiags(split.diagnostics).c_str();

    auto dead = resolveNkSource(
        "f = fn() {\n"
        "    open = true;\n"
        "    cb = fn() {\n"
        "        open = false;\n"
        "    }\n"
        "    cb();\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(dead.diagnostics, "nk:resolve:dead_shadow_write"))
        << dumpDiags(dead.diagnostics).c_str();

    // Mutually recursive local fn group allowed and locked immutable.
    auto recOk = resolveNkSource(
        "run = fn(n: i64) i64 {\n"
        "    even = fn(k: i64) bool { if k == 0 { return true; } return odd(k - 1); }\n"
        "    odd  = fn(k: i64) bool { if k == 0 { return false; } return even(k - 1); }\n"
        "    return if even(n) { 1 } else { 0 };\n"
        "}\n");
    EXPECT_TRUE(recOk.ok()) << dumpDiags(recOk.diagnostics).c_str();

    auto recReassign = resolveNkSource(
        "run = fn() {\n"
        "    even = fn(k: i64) bool { if k == 0 { return true; } return odd(k - 1); }\n"
        "    odd  = fn(k: i64) bool { if k == 0 { return false; } return even(k - 1); }\n"
        "    even = fn(k: i64) bool { return true; }\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(recReassign.diagnostics, "nk:resolve:reassign_recursive_fn"))
        << dumpDiags(recReassign.diagnostics).c_str();
}

TEST(NkResolverFlowTest, MatchExhaustivenessDeferAndLostMutations)
{
    auto nonExh = resolveNkSource(
        "Color = enum { Red; Green; Blue; }\n"
        "pick = fn(c: Color) i64 {\n"
        "    return match c { .Red { 1 } .Green { 2 } };\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(nonExh.diagnostics, "nk:resolve:non_exhaustive_match"))
        << dumpDiags(nonExh.diagnostics).c_str();

    auto exhOk = resolveNkSource(
        "Color = enum { Red; Green; Blue; }\n"
        "pick = fn(c: Color) i64 {\n"
        "    return match c { .Red { 1 } .Green { 2 } .Blue { 3 } };\n"
        "}\n");
    EXPECT_TRUE(exhOk.ok()) << dumpDiags(exhOk.diagnostics).c_str();

    auto badDefer = resolveNkSource(
        "io = use(\"io\");\n"
        "run = fn() {\n"
        "    f = io.open(\"a.txt\", \"r\");\n"
        "    defer f.close();\n"
        "    f = io.open(\"b.txt\", \"r\");\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(badDefer.diagnostics, "nk:resolve:defer_var_reassign"))
        << dumpDiags(badDefer.diagnostics).c_str();

    auto lostSelf = resolveNkSource(
        "Cfg = struct {\n"
        "    x: f64 = 0.0;\n"
        "    bump = fn(self) {\n"
        "        self.x += 1.0;\n"
        "    }\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(lostSelf.diagnostics, "nk:resolve:lost_self_mutation"))
        << dumpDiags(lostSelf.diagnostics).c_str();

    auto lostLoop = resolveNkSource(
        "run = fn() {\n"
        "    vec = [1.0, -2.0, 3.0];\n"
        "    for x in vec {\n"
        "        if x < 0.0 { x = 0.0; }\n"
        "    }\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(lostLoop.diagnostics, "nk:resolve:lost_loop_mutation"))
        << dumpDiags(lostLoop.diagnostics).c_str();

    // Modifying loop variable AND reading it later in same iteration is OK!
    auto okLoop = resolveNkSource(
        "run = fn() {\n"
        "    lines = list(\" a \", \" b \");\n"
        "    for line in lines {\n"
        "        line = line.trim();\n"
        "        print(line);\n"
        "    }\n"
        "}\n");
    EXPECT_TRUE(okLoop.ok()) << dumpDiags(okLoop.diagnostics).c_str();
}

TEST(NkResolverFlowTest, DisjointBorrowsLiveBorrowAndDenyWarnings)
{
    // Disjoint struct fields OK
    auto disjointOk = resolveNkSource(
        "Pair = struct { a: f64; b: f64; }\n"
        "swap2 = fn(x: ref<f64>, y: ref<f64>) { t = *x; *x = *y; *y = t; }\n"
        "run = fn() {\n"
        "    p = Pair(1.0, 2.0);\n"
        "    swap2(&p.a, &p.b);\n"
        "}\n");
    EXPECT_TRUE(disjointOk.ok()) << dumpDiags(disjointOk.diagnostics).c_str();

    // Overlapping borrow rejected
    auto aliasBad = resolveNkSource(
        "swap2 = fn(x: ref<f64>, y: ref<f64>) { t = *x; *x = *y; *y = t; }\n"
        "run = fn() {\n"
        "    v = 1.0;\n"
        "    swap2(&v, &v);\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(aliasBad.diagnostics, "nk:resolve:aliasing_borrow"))
        << dumpDiags(aliasBad.diagnostics).c_str();

    // Live borrow conflict rejected
    auto liveBad = resolveNkSource(
        "run = fn() {\n"
        "    items = list(1.0, 2.0);\n"
        "    elem = &items[1];\n"
        "    items.push(3.0);\n"
        "    print(*elem);\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(liveBad.diagnostics, "nk:resolve:live_borrow_conflict"))
        << dumpDiags(liveBad.diagnostics).c_str();

    // Unused symbol: warning by default, error with denyWarnings
    const keel::StringRef unusedSrc = "f = fn() { tmp = 42; }\n";
    auto warnProg = resolveNkSource(unusedSrc);
    EXPECT_TRUE(warnProg.ok()) << dumpDiags(warnProg.diagnostics).c_str();
    EXPECT_TRUE(hasCode(warnProg.diagnostics, "nk:resolve:unused_symbol"));

    NkResolveOptions strict;
    strict.denyWarnings = true;
    auto errProg = resolveNkSource(unusedSrc, strict);
    EXPECT_FALSE(errProg.ok());
    EXPECT_TRUE(hasErrorCode(errProg.diagnostics, "nk:resolve:unused_symbol"));
}

TEST(NkResolverFlowTest, AuditScopeDefiniteAssignAndBorrowLiveness)
{
    // Intentional parameter shadowing is OK.
    auto paramShadowOk = resolveNkSource(
        "x = 10;\n"
        "f = fn(x: i64) i64 { return x; }\n");
    EXPECT_TRUE(paramShadowOk.ok()) << dumpDiags(paramShadowOk.diagnostics).c_str();

    // Split binding: conditional local write + outer read.
    auto splitIf = resolveNkSource(
        "x = 10;\n"
        "f = fn(c: bool) i64 {\n"
        "    if c { x = 1; }\n"
        "    return x;\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(splitIf.diagnostics, "nk:resolve:split_binding"))
        << dumpDiags(splitIf.diagnostics).c_str();

    // Split binding: default expression reads outer x, body binds local x.
    auto splitDef = resolveNkSource(
        "step = 1.0;\n"
        "f = fn(d: f64 = step) { step = 2.0; print(d, step); }\n");
    EXPECT_TRUE(hasErrorCode(splitDef.diagnostics, "nk:resolve:split_binding"))
        << dumpDiags(splitDef.diagnostics).c_str();

    // Trailing block executes 0..N times: does NOT satisfy definite assignment.
    auto daTrailBad = resolveNkSource(
        "ui = use(\"ui\");\n"
        "f = fn() i64 {\n"
        "    x: i64;\n"
        "    ui.Card() { x = 1; }\n"
        "    return x;\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(daTrailBad.diagnostics, "nk:resolve:unassigned_var"))
        << dumpDiags(daTrailBad.diagnostics).c_str();

    // Both if/else branches assign x -> definitely assigned.
    auto daIfOk = resolveNkSource(
        "f = fn(c: bool) i64 {\n"
        "    x: i64;\n"
        "    if c { x = 1; } else { x = 2; }\n"
        "    return x;\n"
        "}\n");
    EXPECT_TRUE(daIfOk.ok()) << dumpDiags(daIfOk.diagnostics).c_str();

    // Last-use borrow liveness: borrow ends before items.push(3.0).
    auto borrowEndedOk = resolveNkSource(
        "run = fn() {\n"
        "    items = list(1.0, 2.0);\n"
        "    elem = &items[1];\n"
        "    *elem = 5.0;\n"
        "    items.push(3.0);\n"
        "}\n");
    EXPECT_TRUE(borrowEndedOk.ok()) << dumpDiags(borrowEndedOk.diagnostics).c_str();

    // Implicit self: ref method + &self.x violates Disjoint Projection Rule.
    auto selfAliasBad = resolveNkSource(
        "App = struct {\n"
        "    x: f64 = 1.0;\n"
        "    helper = fn(self: ref, v: ref<f64>) { *v += self.x; }\n"
        "    run = fn(self: ref) { self.helper(&self.x); }\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(selfAliasBad.diagnostics, "nk:resolve:aliasing_borrow"))
        << dumpDiags(selfAliasBad.diagnostics).c_str();

    // Trailing block accessing borrowed root violates Disjoint Projection Rule.
    auto trailAliasBad = resolveNkSource(
        "withPort = fn(p: ref<f64>, body: ref<fn()>) { body(); }\n"
        "run = fn() {\n"
        "    port = 1.0;\n"
        "    withPort(&port) { port = 0.0; }\n"
        "}\n");
    EXPECT_TRUE(hasErrorCode(trailAliasBad.diagnostics, "nk:resolve:aliasing_borrow"))
        << dumpDiags(trailAliasBad.diagnostics).c_str();
}

} // namespace
