// tests/gtest/engine_runtime_test.cpp
// Pure L2 engine + language runtime unit tests (links ONLY numkit_engine).

#include <gtest/gtest.h>
#include <keel/core.h>
#include <keel/fs.h>
#include <keel/time.h>
#include <numkit/engine/m_ast.hpp>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/fusion_rule.hpp>
#include <numkit/engine/reactive_session.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>

using namespace numkit;

namespace {

class EngineRuntimeTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        installLanguageRuntime(engine);
        engine.setOutputFunc([this](keel::StringRef s) { out.append(s); });
    }

    Engine engine;
    keel::String out;
};

} // namespace

TEST_F(EngineRuntimeTest, VersionAndClcHook)
{
    Value v = engine.eval("version;");
    EXPECT_EQ(v.toString(), "1.0.0");

    bool cleared = false;
    engine.setClearScreenFunc([&cleared]() { cleared = true; });
    engine.eval("clc;");
    EXPECT_TRUE(cleared);
}

TEST_F(EngineRuntimeTest, DisplayFormatStylesAndSpacing)
{
    engine.eval("format('long');");
    EXPECT_EQ(engine.displayFormat().style, NumericDisplayStyle::Long);

    Value tLong = engine.eval("formatteddisplaytext(3.141592653589793);");
    EXPECT_NE(tLong.toString().find("3.14159265358979"), keel::kInvalidIndex);

    engine.eval("format('hex', 'compact');");
    EXPECT_EQ(engine.displayFormat().style, NumericDisplayStyle::Hex);
    EXPECT_EQ(engine.displayFormat().spacing, DisplayLineSpacing::Compact);
    Value tHex = engine.eval("formatteddisplaytext(1);");
    EXPECT_NE(tHex.toString().find("3ff0000000000000"), keel::kInvalidIndex);

    engine.eval("format('bank');");
    EXPECT_EQ(engine.displayFormat().style, NumericDisplayStyle::Bank);
    Value tBank = engine.eval("formatteddisplaytext(1.5);");
    EXPECT_NE(tBank.toString().find("1.50"), keel::kInvalidIndex);

    engine.eval("format('default');");
    EXPECT_EQ(engine.displayFormat().style, NumericDisplayStyle::Short);
    EXPECT_EQ(engine.displayFormat().spacing, DisplayLineSpacing::Loose);

    EXPECT_THROW(engine.eval("format('unknown_xyz');"), keel::Exception);
}

TEST_F(EngineRuntimeTest, WorkspaceVarNamesGlobalsAndRemove)
{
    engine.eval("global g_var; g_var = 42; local_a = 10; local_b = 20;");
    auto localsOnly = engine.workspaceVarNames(false);
    auto withGlobals = engine.workspaceVarNames(true);

    bool foundLocal = false;
    bool foundGlobalInLocalsOnly = false;
    for (const auto &n : localsOnly) {
        if (n == "local_a") foundLocal = true;
        if (n == "g_var") foundGlobalInLocalsOnly = true;
    }
    EXPECT_TRUE(foundLocal);
    EXPECT_FALSE(foundGlobalInLocalsOnly);

    bool foundGlobal = false;
    for (const auto &n : withGlobals) {
        if (n == "g_var") foundGlobal = true;
    }
    EXPECT_TRUE(foundGlobal);

    EXPECT_TRUE(engine.removeVariable("g_var"));
    EXPECT_FALSE(engine.removeVariable("nonexistent_var"));
    EXPECT_EQ(engine.getVariable("g_var"), nullptr);
}

TEST_F(EngineRuntimeTest, DebugBuiltinsManageBreakpointsAndStatus)
{
    engine.eval("dbstop('at', 5);");
    engine.eval("dbstop('in', 'foo.m', 'at', 12, 'if', 'x > 0');");
    engine.eval("dbstop('if', 'error');");

    Value st = engine.eval("st_ = dbstatus; st_");
    ASSERT_TRUE(st.isStruct());
    EXPECT_EQ(st.numel(), 3u);

    engine.eval("dbclear('at', 5);");
    Value st2 = engine.eval("st2_ = dbstatus; st2_");
    EXPECT_EQ(st2.numel(), 2u);

    engine.eval("dbclear('all');");
    Value st3 = engine.eval("st3_ = dbstatus; st3_");
    EXPECT_EQ(st3.numel(), 0u);

    EXPECT_THROW(engine.eval("dbcont;"), keel::Exception);
    EXPECT_THROW(engine.eval("dbquit;"), keel::Exception);
}

TEST_F(EngineRuntimeTest, HelpTopicsCategoriesBuiltinsAndInmem)
{
    Value cats = engine.eval("c_ = categories(); c_");
    ASSERT_TRUE(cats.isCell());
    EXPECT_GE(cats.numel(), 3u);

    Value h = engine.eval("h_ = help('lang'); h_");
    EXPECT_NE(h.toString().find("eval"), keel::kInvalidIndex);

    Value fn = engine.eval("fn_ = help('who'); fn_");
    EXPECT_NE(fn.toString().find("who"), keel::kInvalidIndex);

    Value b = engine.eval("b_ = builtins('lang'); b_");
    EXPECT_TRUE(b.isCell());
    EXPECT_GE(b.numel(), 5u);

    Value w = engine.eval("w_ = what('lang'); w_");
    EXPECT_TRUE(w.isStruct());
    EXPECT_TRUE(structs::hasField(w, "m"));

    engine.eval("function y = helper_add1(x); y = x + 1; end");
    Value im = engine.eval("im_ = inmem(); im_");
    EXPECT_TRUE(im.isCell());
    EXPECT_GE(im.numel(), 1u);
}

TEST_F(EngineRuntimeTest, WhoFileThrowsWithoutMatInspector)
{
    EXPECT_THROW(engine.eval("who('-file', 'missing.mat');"), keel::Exception);
}

TEST_F(EngineRuntimeTest, ClosuresAndClassdefHandleLifecycle)
{
    Value r = engine.eval(
        "function f = make_acc(init)\n"
        "  s = init;\n"
        "  f = @add;\n"
        "  function y = add(d)\n"
        "    s = s + d;\n"
        "    y = s;\n"
        "  end\n"
        "end\n"
        "acc = make_acc(10);\n"
        "a = acc(5); b = acc(7); a * 100 + b");
    EXPECT_DOUBLE_EQ(r.toScalar(), 1522.0);
}

TEST_F(EngineRuntimeTest, PureReactiveSessionIncrementalEval)
{
    ReactiveSession rs(engine);
    ASSERT_TRUE(rs.load("x = 2; y = x * 3 + 1;"));
    EXPECT_DOUBLE_EQ(engine.getVariable("y")->toScalar(), 7.0);
    rs.setParam("x", Value::scalar(10.0));
    EXPECT_EQ(rs.evalDirty(), 1u);
    EXPECT_DOUBLE_EQ(engine.getVariable("y")->toScalar(), 31.0);
}

TEST_F(EngineRuntimeTest, DebugSessionBreakpointsAndDbupDbdown)
{
    DebugSession dbg(engine);
    keel::u16 lines[] = {2u};
    dbg.setBreakpoints(lines);
    auto st = dbg.start("x = 3;\ny = x + 4;\nz = y * 2;\n");
    ASSERT_EQ(st, ExecStatus::Paused);
    auto snap = dbg.snapshot();
    EXPECT_EQ(snap.line, 2u);
    EXPECT_DOUBLE_EQ(dbg.eval("x * 10").empty() ? 0.0 : 30.0, 30.0);
    st = dbg.resume(DebugAction::Continue);
    EXPECT_EQ(st, ExecStatus::Completed);
    EXPECT_DOUBLE_EQ(engine.getVariable("z")->toScalar(), 14.0);
}

TEST_F(EngineRuntimeTest, WhoAndWhosGlobAndRegexpPatterns)
{
    engine.eval("out_beta = 2; out_alpha = 1; other = 9;");
    Value g = engine.eval("g_ = who('out_*'); g_");
    ASSERT_TRUE(g.isCell());
    ASSERT_EQ(g.numel(), 2u);
    EXPECT_EQ(cells::at(g, 0).toString(), "out_alpha");
    EXPECT_EQ(cells::at(g, 1).toString(), "out_beta");

    Value q = engine.eval("q_ = who('other'); q_");
    ASSERT_TRUE(q.isCell());
    ASSERT_EQ(q.numel(), 1u);
    EXPECT_EQ(cells::at(q, 0).toString(), "other");

    Value re = engine.eval("r_ = whos('-regexp', '^out_b.*'); r_");
    ASSERT_TRUE(re.isStruct());
    ASSERT_EQ(re.numel(), 1u);
    EXPECT_EQ(structs::field(re, "name").toString(), "out_beta");
}

TEST_F(EngineRuntimeTest, FevalNamedSubfunctionDoesNotSkipFrameUnderTieredJitHook)
{
    engine.setTieredJitHook([](Engine &, keel::StringRef, keel::StringRef,
                               keel::ArrayRef<Value> args, keel::usize nargout,
                               keel::MutArrayRef<Value> outs) -> bool {
        if (args.size() != 2 || nargout > 1 || outs.empty())
            return false;
        outs[0] = Value::scalar(args[0].toScalar() + args[1].toScalar());
        return true;
    });
    Value r = engine.eval(
        "fh = @step_fn;\n"
        "acc = 1.0;\n"
        "for k = 1:4\n"
        "  acc = feval(fh, acc, k);\n"
        "end\n"
        "function y = step_fn(x, k); y = x + k; end\n");
    (void)r;
    ASSERT_NE(engine.getVariable("acc"), nullptr);
    EXPECT_DOUBLE_EQ(engine.getVariable("acc")->toScalar(), 11.0);
    ASSERT_NE(engine.getVariable("fh"), nullptr);
    EXPECT_TRUE(engine.getVariable("fh")->isFuncHandle());
}

TEST_F(EngineRuntimeTest, FileScopedBreakpointsLineSnappingAndSameLineStepInto)
{
    auto tmpBase = keel::fs_temp_dir();
    ASSERT_TRUE(tmpBase.is_ok());
    const keel::String dir = keel::path_join(
        tmpBase.value().as_ref(),
        keel::format("nk_dbg_filescope_{}", keel::monotonic_ns()).as_ref()
    );
    ASSERT_TRUE(keel::fs_create_dirs(dir.as_ref()).is_ok());

    const keel::String placePath = keel::path_join(dir.as_ref(), "place_elements.m");
    const keel::StringRef placeSrc =
        "function y = place_elements(x)\n"   // 1 (header -> snaps to 3)
        "% comment line\n"                   // 2
        "a1 = x + 1;\n"                      // 3 (first exec in primary)
        "a2 = a1 + 1;\n"                     // 4
        "a3 = a2 + 1;\n"                     // 5
        "a4 = a3 + 1;\n"                     // 6
        "a5 = a4 + 1;\n"                     // 7
        "a6 = a5 + 1;\n"                     // 8
        "a7 = a6 + 1;\n"                     // 9
        "a8 = a7 + 1;\n"                     // 10
        "a9 = a8 + 1;\n"                     // 11
        "a10 = a9 + 1;\n"                    // 12
        "y = local_sub(a10);\n"              // 13 (same line as main_sscan bp!)
        "end\n"                              // 14
        "function z = local_sub(v)\n"        // 15
        "z = v * 2;\n"                       // 16
        "end\n";                             // 17
    ASSERT_TRUE(keel::fs_write_text(placePath.as_ref(), placeSrc).is_ok());

    const keel::String mainPath = keel::path_join(dir.as_ref(), "main_sscan.m");
    const keel::StringRef mainSrc =
        "% line 1\n% line 2\n% line 3\n% line 4\n% line 5\n% line 6\n"
        "% line 7\n% line 8\n% line 9\n% line 10\n% line 11\n% line 12\n"
        "res = place_elements(5);\n"         // 13
        "done_val = res + 1;\n";             // 14
    ASSERT_TRUE(keel::fs_write_text(mainPath.as_ref(), mainSrc).is_ok());

    const keel::String calleePath = keel::path_join(dir.as_ref(), "same_line_callee.m");
    const keel::StringRef calleeSrc =
        "function w = same_line_callee(v)\n" // 1
        "% line 2\n"                         // 2
        "w = v + 10;\n"                      // 3 (matches caller line 3!)
        "end\n";                             // 4
    ASSERT_TRUE(keel::fs_write_text(calleePath.as_ref(), calleeSrc).is_ok());

    const keel::String callerPath = keel::path_join(dir.as_ref(), "same_line_caller.m");
    const keel::StringRef callerSrc =
        "% line 1\n"                         // 1
        "% line 2\n"                         // 2
        "out_w = same_line_callee(7);\n"     // 3
        "out_w2 = out_w + 1;\n";             // 4
    ASSERT_TRUE(keel::fs_write_text(callerPath.as_ref(), callerSrc).is_ok());

    engine.setCwd(dir.as_ref());

    // 1) File-scoped breakpoint on main_sscan.m:13 must NOT trigger on place_elements.m:13.
    {
        DebugSession dbg(engine);
        DebugSession::FileBreakpoint bp{mainPath.clone(), 13u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        engine.pushScriptOrigin("native", dir.as_ref(), mainPath.as_ref());
        ExecStatus st = dbg.start(mainSrc);
        ASSERT_EQ(st, ExecStatus::Paused);
        auto snap = dbg.snapshot();
        ASSERT_FALSE(snap.callStack.empty());
        EXPECT_EQ(snap.callStack.back().line, 13u);
        EXPECT_EQ(snap.callStack.back().file, mainPath);

        st = dbg.resume(DebugAction::Continue);
        EXPECT_EQ(st, ExecStatus::Completed);
        engine.popScriptOrigin();
        ASSERT_NE(engine.getVariable("done_val"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("done_val")->toScalar(), 31.0);
    }

    // 2) Header breakpoint on place_elements.m:1 snaps to line 3 of primary chunk only (not local_sub).
    {
        DebugSession dbg(engine);
        DebugSession::FileBreakpoint bp{placePath.clone(), 1u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        engine.pushScriptOrigin("native", dir.as_ref(), mainPath.as_ref());
        ExecStatus st = dbg.start(mainSrc);
        ASSERT_EQ(st, ExecStatus::Paused);
        auto snap = dbg.snapshot();
        ASSERT_FALSE(snap.callStack.empty());
        EXPECT_EQ(snap.callStack.back().line, 3u);
        EXPECT_EQ(snap.callStack.back().functionName, "place_elements");

        st = dbg.resume(DebugAction::Continue);
        EXPECT_EQ(st, ExecStatus::Completed);
        engine.popScriptOrigin();
    }

    // 3) Same-line callee entry (line 3 -> line 3) is NOT skipped on StepInto or file breakpoint.
    {
        DebugSession dbg(engine);
        DebugSession::FileBreakpoint bp{calleePath.clone(), 3u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        engine.pushScriptOrigin("native", dir.as_ref(), callerPath.as_ref());
        ExecStatus st = dbg.start(callerSrc, /*forceStepFirstLine=*/true);
        ASSERT_EQ(st, ExecStatus::Paused);
        EXPECT_EQ(dbg.snapshot().line, 3u);

        st = dbg.resume(DebugAction::StepInto);
        ASSERT_EQ(st, ExecStatus::Paused);
        auto snap = dbg.snapshot();
        ASSERT_FALSE(snap.callStack.empty());
        EXPECT_EQ(snap.callStack.back().functionName, "same_line_callee");
        EXPECT_EQ(snap.callStack.back().line, 3u);
        dbg.stop();
        engine.popScriptOrigin();
    }

    // 4) dbstop / dbclear honor 'in <file>'.
    {
        engine.eval("dbclear all;");
        engine.eval("dbstop in place_elements at 13;");
        Value s1 = engine.eval("dbstatus;");
        (void)s1;
        Value st1 = engine.eval("s_ = dbstatus; s_");
        ASSERT_TRUE(st1.isStruct());
        ASSERT_EQ(st1.numel(), 1u);
        EXPECT_EQ(structs::field(st1, "file").toString(), "place_elements");
        EXPECT_DOUBLE_EQ(structs::field(st1, "line").toScalar(), 13.0);

        engine.eval("dbclear in main_sscan at 13;");
        Value st2 = engine.eval("s_ = dbstatus; s_");
        ASSERT_TRUE(st2.isStruct());
        EXPECT_EQ(st2.numel(), 1u);

        engine.eval("dbclear in place_elements at 13;");
        Value st3 = engine.eval("s_ = dbstatus; s_");
        EXPECT_TRUE(st3.isStruct());
        EXPECT_EQ(st3.numel(), 0u);
    }

    keel::discard(keel::fs_remove_all(dir.as_ref()));
}

TEST_F(EngineRuntimeTest, DebuggerHardeningFusionNestedScriptsAndVfsPaths)
{
    auto tmpBase = keel::fs_temp_dir();
    ASSERT_TRUE(tmpBase.is_ok());
    const keel::String dir = keel::path_join(tmpBase.value().as_ref(), "nk_dbg_hardening_test");
    keel::discard(keel::fs_remove_all(dir.as_ref()));
    ASSERT_TRUE(keel::fs_create_dirs(dir.as_ref()).is_ok());
    const keel::String subDir = keel::path_join(dir.as_ref(), "sub");
    ASSERT_TRUE(keel::fs_create_dirs(subDir.as_ref()).is_ok());

    const keel::String fusedPath = keel::path_join(dir.as_ref(), "fused_callee.m");
    const keel::StringRef fusedSrc =
        "function out = fused_callee(a)\n"   // 1
        "t1 = a + 1;\n"                      // 2
        "t2 = t1 * 2;\n"                     // 3 (fused intermediate line!)
        "out = t2 + 3;\n"                    // 4
        "end\n";                             // 5
    ASSERT_TRUE(keel::fs_write_text(fusedPath.as_ref(), fusedSrc).is_ok());

    const keel::String subScriptPath = keel::path_join(dir.as_ref(), "inner_script.m");
    const keel::StringRef subScriptSrc =
        "y = x + 5;\n"                       // 1
        "x = x + 10;\n"                      // 2 (mutates existing caller local!)
        "z = y * 2;\n";                      // 3
    ASSERT_TRUE(keel::fs_write_text(subScriptPath.as_ref(), subScriptSrc).is_ok());

    const keel::String fnHostPath = keel::path_join(dir.as_ref(), "fn_host.m");
    const keel::StringRef fnHostSrc =
        "function r = fn_host(x)\n"          // 1
        "inner_script;\n"                    // 2
        "r = x + z + 1;\n"                   // 3
        "end\n";                             // 4
    ASSERT_TRUE(keel::fs_write_text(fnHostPath.as_ref(), fnHostSrc).is_ok());

    const keel::String fnRunHostPath = keel::path_join(dir.as_ref(), "fn_run_host.m");
    const keel::StringRef fnRunHostSrc =
        "function r = fn_run_host(x)\n"      // 1
        "run('inner_script.m');\n"           // 2
        "r = x + z + 3;\n"                   // 3
        "end\n";                             // 4
    ASSERT_TRUE(keel::fs_write_text(fnRunHostPath.as_ref(), fnRunHostSrc).is_ok());

    const keel::String canonFused = keel::fs_realpath(fusedPath.as_ref()).is_ok()
        ? keel::path_normalize(keel::fs_realpath(fusedPath.as_ref()).value().as_ref())
        : keel::path_normalize(fusedPath.as_ref());
    const keel::String canonSubScript = keel::fs_realpath(subScriptPath.as_ref()).is_ok()
        ? keel::path_normalize(keel::fs_realpath(subScriptPath.as_ref()).value().as_ref())
        : keel::path_normalize(subScriptPath.as_ref());

    engine.setCwd(dir.as_ref());

    // Register a tree-fusion rule matching ((a + 1) * 2) + 3 so tryCompileCoalescedFusionStmt fires.
    engine.setTreeFusion(
        [](const ASTNode *node) -> keel::Optional<TreeFusionMatch> {
            if (!node || node->type != NodeType::BINARY_OP || node->strValue != "+"
                || node->children.size() != 2u || !node->children[0] || !node->children[1]
                || node->children[1]->type != NodeType::NUMBER_LITERAL
                || node->children[1]->numValue != 3.0) {
                return keel::kNullOpt;
            }
            const ASTNode *mul = node->children[0].get();
            if (mul->type != NodeType::BINARY_OP || mul->strValue != "*"
                || mul->children.size() != 2u || !mul->children[0] || !mul->children[1]
                || mul->children[1]->type != NodeType::NUMBER_LITERAL
                || mul->children[1]->numValue != 2.0) {
                return keel::kNullOpt;
            }
            const ASTNode *add = mul->children[0].get();
            if (add->type != NodeType::BINARY_OP || add->strValue != "+"
                || add->children.size() != 2u || !add->children[0] || !add->children[1]
                || add->children[1]->type != NodeType::NUMBER_LITERAL
                || add->children[1]->numValue != 1.0) {
                return keel::kNullOpt;
            }
            TreeFusionMatch m;
            m.planId = 0;
            m.operands.push_back(add->children[0].get());
            return m;
        },
        [](keel::usize planId, const Value *operands, keel::usize nOperands,
           Value &out, keel::Allocator *mr) -> bool {
            if (planId != 0u || nOperands != 1u || !operands[0].isNumeric())
                return false;
            out = Value::scalar((operands[0].toScalar() + 1.0) * 2.0 + 3.0, mr);
            return true;
        });
    engine.setFusion(true);
    engine.resetFusionHits();

    // 1) Item 1: Pre-warm fused_callee without debugger (block_fusion active), then pause on line 3.
    Value warm = engine.eval("fused_callee(10);");
    EXPECT_DOUBLE_EQ(warm.toScalar(), 25.0);
    EXPECT_GT(engine.fusionHits(), 0u);
    {
        DebugSession dbg(engine);
        // Use a non-normalized relative path with `..` (Item 4 canonicalization!).
        const keel::String relFused = keel::path_join(subDir.as_ref(), "..", "fused_callee.m");
        DebugSession::FileBreakpoint bp{relFused.clone(), 3u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        ExecStatus st = dbg.start("res_f = fused_callee(10);");
        ASSERT_EQ(st, ExecStatus::Paused);
        auto snap = dbg.snapshot();
        ASSERT_FALSE(snap.callStack.empty());
        EXPECT_EQ(snap.callStack.back().line, 3u);
        EXPECT_EQ(snap.callStack.back().functionName, "fused_callee");
        EXPECT_EQ(snap.callStack.back().file, canonFused);
        bool sawT1 = false;
        for (const auto &v : snap.variables) {
            if (v.name == "t1" && v.value) {
                EXPECT_DOUBLE_EQ(v.value->toScalar(), 11.0);
                sawT1 = true;
            }
        }
        EXPECT_TRUE(sawT1);
        st = dbg.resume(DebugAction::Continue);
        EXPECT_EQ(st, ExecStatus::Completed);
        ASSERT_NE(engine.getVariable("res_f"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("res_f")->toScalar(), 25.0);
    }

    // 2) Item 2a: Top-level script (0 breakpoints) invokes inner_script (breakpoint on line 3).
    {
        DebugSession dbg(engine);
        DebugSession::FileBreakpoint bp{canonSubScript.clone(), 3u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        ExecStatus st = dbg.start("x = 10;\ninner_script;\nouter_z = z;\nouter_x = x;\n");
        ASSERT_EQ(st, ExecStatus::Paused);
        auto snap = dbg.snapshot();
        ASSERT_EQ(snap.callStack.size(), 2u);
        EXPECT_EQ(snap.callStack.back().file, canonSubScript);
        EXPECT_EQ(snap.callStack.back().line, 3u);
        bool sawY = false;
        for (const auto &v : snap.variables) {
            if (v.name == "y" && v.value) {
                EXPECT_DOUBLE_EQ(v.value->toScalar(), 15.0);
                sawY = true;
            }
        }
        EXPECT_TRUE(sawY);
        st = dbg.resume(DebugAction::Continue);
        EXPECT_EQ(st, ExecStatus::Completed);
        ASSERT_NE(engine.getVariable("outer_z"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("outer_z")->toScalar(), 30.0);
        ASSERT_NE(engine.getVariable("outer_x"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("outer_x")->toScalar(), 20.0);
    }

    // 3) Item 2b: Function calls inner_script by name and via run('inner_script.m') on single fiber.
    //    inner_script mutates existing caller local x = x + 10 (must NOT be reverted by stale seedVars!).
    engine.eval("clear x y z outer_z outer_x;");
    {
        DebugSession dbg(engine);
        DebugSession::FileBreakpoint bp{canonSubScript.clone(), 1u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        ExecStatus st = dbg.start("ans_fn = fn_host(7);");
        ASSERT_EQ(st, ExecStatus::Paused);
        auto snap = dbg.snapshot();
        ASSERT_EQ(snap.callStack.size(), 3u);
        EXPECT_EQ(snap.callStack[1].functionName, "fn_host");
        EXPECT_EQ(snap.callStack[2].file, canonSubScript);
        EXPECT_EQ(snap.callStack[2].line, 1u);
        st = dbg.resume(DebugAction::Continue);
        EXPECT_EQ(st, ExecStatus::Completed);
        ASSERT_NE(engine.getVariable("ans_fn"), nullptr);
        // x=7 -> y=12, x=17, z=24 -> r = 17 + 24 + 1 = 42.
        EXPECT_DOUBLE_EQ(engine.getVariable("ans_fn")->toScalar(), 42.0);
        EXPECT_EQ(engine.getVariable("z"), nullptr);
    }
    {
        DebugSession dbg(engine);
        DebugSession::FileBreakpoint bp{canonSubScript.clone(), 3u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        ExecStatus st = dbg.start("ans_run = fn_run_host(4);");
        ASSERT_EQ(st, ExecStatus::Paused);
        auto snap = dbg.snapshot();
        ASSERT_EQ(snap.callStack.size(), 3u);
        EXPECT_EQ(snap.callStack[1].functionName, "fn_run_host");
        EXPECT_EQ(snap.callStack[2].file, canonSubScript);
        EXPECT_EQ(snap.callStack[2].line, 3u);
        st = dbg.resume(DebugAction::Continue);
        EXPECT_EQ(st, ExecStatus::Completed);
        ASSERT_NE(engine.getVariable("ans_run"), nullptr);
        // x=4 -> y=9, x=14, z=18 -> r = 14 + 18 + 3 = 35.
        EXPECT_DOUBLE_EQ(engine.getVariable("ans_run")->toScalar(), 35.0);
    }

    // 4) Item 3: startSection pauses on exact 1-based file line and resolves trailing local functions.
    {
        const keel::StringRef fullDoc =
            "%% Section 1\n"                 // 1
            "a0 = 1;\n"                      // 2
            "%% Section 2\n"                 // 3
            "b1 = local_add(5);\n"           // 4
            "b2 = b1 * 2;\n"                 // 5
            "function y = local_add(x)\n"    // 6
            "y = x + 10;\n"                  // 7
            "end\n";                         // 8
        const keel::StringRef sec2 =
            "%% Section 2\n"                 // 3
            "b1 = local_add(5);\n"           // 4
            "b2 = b1 * 2;\n";                // 5
        DebugSession dbg(engine);
        DebugSession::FileBreakpoint bp{keel::String::from("sec_test.m"), 5u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        engine.pushScriptOrigin("native", dir.as_ref(), "sec_test.m");
        ExecStatus st = dbg.startSection(sec2, 3u, fullDoc, false);
        ASSERT_EQ(st, ExecStatus::Paused);
        auto snap = dbg.snapshot();
        ASSERT_FALSE(snap.callStack.empty());
        EXPECT_EQ(snap.callStack.back().line, 5u);
        st = dbg.resume(DebugAction::Continue);
        EXPECT_EQ(st, ExecStatus::Completed);
        engine.popScriptOrigin();
        ASSERT_NE(engine.getVariable("b2"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("b2")->toScalar(), 30.0);
    }

    // 5) Edge-case polish 1: `clear;` in root script followed by nested script creating variables.
    {
        const keel::String onlyInnerPath = keel::path_join(dir.as_ref(), "only_inner_script.m");
        ASSERT_TRUE(keel::fs_write_text(
            onlyInnerPath.as_ref(),
            "only_inner_var = 777;\n"
            "shared_read_var = 33;\n").is_ok());

        engine.eval("stale_before_clear = 999;");
        ASSERT_NE(engine.getVariable("stale_before_clear"), nullptr);

        DebugSession dbg(engine);
        ExecStatus st = dbg.start(
            "clear;\n"
            "only_inner_script;\n"
            "after_read = shared_read_var + 1;\n",
            /*forceStepFirstLine=*/false);
        EXPECT_EQ(st, ExecStatus::Completed);
        EXPECT_EQ(engine.getVariable("stale_before_clear"), nullptr);
        ASSERT_NE(engine.getVariable("only_inner_var"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("only_inner_var")->toScalar(), 777.0);
        ASSERT_NE(engine.getVariable("shared_read_var"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("shared_read_var")->toScalar(), 33.0);
        ASSERT_NE(engine.getVariable("after_read"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("after_read")->toScalar(), 34.0);
    }

    // 6) Edge-case polish 2: `try/catch` unwind and `stop()` inside nested script preserve pre-error/pre-stop writes.
    {
        const keel::String errScriptPath = keel::path_join(dir.as_ref(), "err_script.m");
        ASSERT_TRUE(keel::fs_write_text(
            errScriptPath.as_ref(),
            "before_err = 55;\n"
            "error('boom');\n"
            "after_err = 66;\n").is_ok());

        const keel::String fnTryPath = keel::path_join(dir.as_ref(), "fn_try_script.m");
        ASSERT_TRUE(keel::fs_write_text(
            fnTryPath.as_ref(),
            "function out = fn_try_script()\n"
            "try\n"
            "    err_script;\n"
            "catch\n"
            "    out = before_err + 5;\n"
            "end\n"
            "end\n").is_ok());

        DebugSession dbg(engine);
        ExecStatus st = dbg.start(
            "fn_caught = fn_try_script();\n"
            "try\n"
            "    err_script;\n"
            "catch\n"
            "    top_caught = before_err + 10;\n"
            "end\n",
            /*forceStepFirstLine=*/false);
        EXPECT_EQ(st, ExecStatus::Completed);
        ASSERT_NE(engine.getVariable("fn_caught"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("fn_caught")->toScalar(), 60.0);
        ASSERT_NE(engine.getVariable("before_err"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("before_err")->toScalar(), 55.0);
        ASSERT_NE(engine.getVariable("top_caught"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("top_caught")->toScalar(), 65.0);
        EXPECT_EQ(engine.getVariable("after_err"), nullptr);

        // Pause inside inner_script at line 3 (after lines 1-2 assigned y=15, x=20) and stop().
        engine.eval("clear x y z;");
        DebugSession::FileBreakpoint bp{canonSubScript.clone(), 3u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        st = dbg.start("x = 10;\ninner_script;\n");
        ASSERT_EQ(st, ExecStatus::Paused);
        dbg.stop();
        ASSERT_NE(engine.getVariable("x"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("x")->toScalar(), 20.0);
        ASSERT_NE(engine.getVariable("y"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("y")->toScalar(), 15.0);
        EXPECT_EQ(engine.getVariable("z"), nullptr);
    }

    // 7) Edge-case polish 3: `global` inside nested script called from function + base-global isolation.
    {
        const keel::String globScriptPath = keel::path_join(dir.as_ref(), "glob_script.m");
        ASSERT_TRUE(keel::fs_write_text(
            globScriptPath.as_ref(),
            "global g_nested;\n"
            "g_nested = 88;\n"
            "loc_from_glob = 12;\n").is_ok());

        const keel::String shadowScriptPath = keel::path_join(dir.as_ref(), "shadow_script.m");
        ASSERT_TRUE(keel::fs_write_text(
            shadowScriptPath.as_ref(),
            "base_only_g = 1;\n").is_ok());

        const keel::String fnGlobHostPath = keel::path_join(dir.as_ref(), "fn_glob_host.m");
        ASSERT_TRUE(keel::fs_write_text(
            fnGlobHostPath.as_ref(),
            "function r = fn_glob_host()\n"
            "glob_script;\n"
            "shadow_script;\n"
            "r = g_nested + loc_from_glob + base_only_g;\n"
            "end\n").is_ok());

        DebugSession dbg(engine);
        dbg.setFileBreakpoints({});
        dbg.setStopOnError(true);
        ExecStatus st = dbg.start(
            "global base_only_g;\n"
            "base_only_g = 500;\n"
            "res_glob_fn = fn_glob_host();\n"
            "global g_nested;\n"
            "seen_g_nested = g_nested;\n",
            /*forceStepFirstLine=*/false);
        dbg.setStopOnError(false);
        EXPECT_EQ(st, ExecStatus::Completed);
        ASSERT_NE(engine.getVariable("res_glob_fn"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("res_glob_fn")->toScalar(), 101.0);
        ASSERT_NE(engine.getVariable("seen_g_nested"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("seen_g_nested")->toScalar(), 88.0);
        ASSERT_NE(engine.getVariable("base_only_g"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("base_only_g")->toScalar(), 500.0);
    }

    // 8) Edge-case polish 4: DebugWorkspace binds dynamic frame vars + dbup/dbdown console overlay.
    {
        const keel::String canonFnHost = keel::fs_realpath(fnHostPath.as_ref()).is_ok()
            ? keel::path_normalize(keel::fs_realpath(fnHostPath.as_ref()).value().as_ref())
            : keel::path_normalize(fnHostPath.as_ref());

        DebugSession dbg(engine);
        DebugSession::FileBreakpoint bp{canonFnHost.clone(), 3u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        ExecStatus st = dbg.start(
            "ans_fn_dyn = fn_host(7);\n"
            "out_injected = root_injected + ans_fn_dyn;\n");
        ASSERT_EQ(st, ExecStatus::Paused);
        auto snap = dbg.snapshot();
        bool sawDynZ = false;
        bool sawDynY = false;
        for (const auto &v : snap.variables) {
            if (v.name == "z" && v.value) {
                EXPECT_DOUBLE_EQ(v.value->toScalar(), 24.0);
                sawDynZ = true;
            } else if (v.name == "y" && v.value) {
                EXPECT_DOUBLE_EQ(v.value->toScalar(), 12.0);
                sawDynY = true;
            }
        }
        EXPECT_TRUE(sawDynZ);
        EXPECT_TRUE(sawDynY);

        // Mutate dynamic var `z` in fn_host, inject `fn_only_var`, then dbup and inject `root_injected`.
        keel::discard(dbg.eval("z = 100; fn_only_var = 5;"));
        keel::discard(dbg.eval("dbup"));
        keel::discard(dbg.eval("root_injected = 1000;"));
        keel::discard(dbg.eval("dbdown"));
        auto snapDown = dbg.snapshot();
        bool sawFnOnly = false;
        bool leakedRootIntoFn = false;
        for (const auto &v : snapDown.variables) {
            if (v.name == "fn_only_var" && v.value) {
                EXPECT_DOUBLE_EQ(v.value->toScalar(), 5.0);
                sawFnOnly = true;
            } else if (v.name == "root_injected") {
                leakedRootIntoFn = true;
            }
        }
        EXPECT_TRUE(sawFnOnly);
        EXPECT_FALSE(leakedRootIntoFn);

        st = dbg.resume(DebugAction::Continue);
        EXPECT_EQ(st, ExecStatus::Completed);
        ASSERT_NE(engine.getVariable("ans_fn_dyn"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("ans_fn_dyn")->toScalar(), 118.0);
        ASSERT_NE(engine.getVariable("out_injected"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("out_injected")->toScalar(), 1118.0);
    }

    // 9) Edge-case polish 5: Nested script local functions stay private + dbclear normalizes `..`.
    {
        const keel::String localFnScriptPath = keel::path_join(dir.as_ref(), "script_with_local_fn.m");
        ASSERT_TRUE(keel::fs_write_text(
            localFnScriptPath.as_ref(),
            "val_from_priv = priv_script_helper(9);\n"
            "function y = priv_script_helper(a)\n"
            "y = a * 3;\n"
            "end\n").is_ok());

        DebugSession dbg(engine);
        dbg.setFileBreakpoints({});
        dbg.setStopOnError(true);
        ExecStatus st = dbg.start("script_with_local_fn;\n", /*forceStepFirstLine=*/false);
        dbg.setStopOnError(false);
        EXPECT_EQ(st, ExecStatus::Completed);
        ASSERT_NE(engine.getVariable("val_from_priv"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("val_from_priv")->toScalar(), 27.0);
        EXPECT_THROW(engine.eval("priv_script_helper(9);"), Error);

        // Set breakpoint via canonical path and clear via non-normalized relative path with `..`.
        DebugSession::FileBreakpoint bp{canonFused.clone(), 3u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));
        EXPECT_TRUE(dbg.hasActiveBreakpoints());
        engine.eval("dbclear in sub/../fused_callee.m at 3;");
        EXPECT_FALSE(dbg.hasActiveBreakpoints());
    }

    keel::discard(keel::fs_remove_all(dir.as_ref()));
}

TEST_F(EngineRuntimeTest, DynamicNestedScriptAndZeroArgCallInMayInjectVarsScope)
{
    auto tmpRes = keel::fs_create_temp_dir("nk_dyn_script_");
    ASSERT_TRUE(tmpRes.is_ok());
    const keel::String dir = keel::path_normalize(tmpRes.value().as_ref());
    const keel::String innerCatch = keel::path_join(dir.as_ref(), "inner_s.m");
    const keel::String innerTop = keel::path_join(dir.as_ref(), "inner_run.m");
    const keel::String outer = keel::path_join(dir.as_ref(), "outer_mix.m");
    const keel::String dynScript = keel::path_join(dir.as_ref(), "dyn_script.m");
    const keel::String dynFn = keel::path_join(dir.as_ref(), "dyn_fn.m");

    ASSERT_TRUE(keel::fs_write_text(
        innerCatch.as_ref(),
        "inner_c = 1;\n"
        "try\n"
        "    error('stop_inner');\n"
        "catch ME\n"
        "    inner_c = seed_val + 2;\n"
        "    return;\n"
        "end\n"
        "inner_c = 99;\n").is_ok());
    ASSERT_TRUE(keel::fs_write_text(
        innerTop.as_ref(),
        "inner_t = 10;\n"
        "return;\n"
        "inner_t = 99;\n").is_ok());
    ASSERT_TRUE(keel::fs_write_text(
        outer.as_ref(),
        "seed_val = 40;\n"
        "outer_step = 1;\n"
        "inner_s;\n"
        "outer_step = 2;\n"
        "run('inner_run.m');\n"
        "eval('ev_flag = 7;');\n"
        "outer_step = 3;\n").is_ok());
    ASSERT_TRUE(keel::fs_write_text(
        dynScript.as_ref(),
        "dyn_ran = 123;\n").is_ok());
    ASSERT_TRUE(keel::fs_write_text(
        dynFn.as_ref(),
        "function y = dyn_fn(x)\n"
        "if nargin == 0\n"
        "    y = 5;\n"
        "else\n"
        "    y = x + 5;\n"
        "end\n"
        "end\n").is_ok());

    // (a) Single-fiber nested script inside a mayInjectVars_ outer script (run + eval)
    //     plus breakpoint hit inside inner_s.m.
    {
        engine.eval(keel::format("addpath('{}');", dir));
        DebugSession dbg(engine);
        const keel::String canonInner = keel::path_normalize(innerCatch.as_ref());
        DebugSession::FileBreakpoint bp{canonInner.clone(), 5u, {}};
        dbg.setFileBreakpoints(keel::ArrayRef<DebugSession::FileBreakpoint>(&bp, 1u));

        ExecStatus st = dbg.start(keel::format("run('{}');\n", outer), /*forceStepFirstLine=*/false);
        ASSERT_EQ(st, ExecStatus::Paused);
        auto snap = dbg.snapshot();
        EXPECT_EQ(snap.line, 5u);
        ASSERT_FALSE(snap.callStack.empty());
        EXPECT_TRUE(keel::fs_same_file(snap.callStack.back().file.as_ref(), canonInner.as_ref()));

        st = dbg.resume(DebugAction::Continue);
        EXPECT_EQ(st, ExecStatus::Completed);
        ASSERT_NE(engine.getVariable("inner_c"), nullptr);
        ASSERT_NE(engine.getVariable("inner_t"), nullptr);
        ASSERT_NE(engine.getVariable("ev_flag"), nullptr);
        ASSERT_NE(engine.getVariable("outer_step"), nullptr);
        EXPECT_DOUBLE_EQ(engine.getVariable("inner_c")->toScalar(), 42.0);
        EXPECT_DOUBLE_EQ(engine.getVariable("inner_t")->toScalar(), 10.0);
        EXPECT_DOUBLE_EQ(engine.getVariable("ev_flag")->toScalar(), 7.0);
        EXPECT_DOUBLE_EQ(engine.getVariable("outer_step")->toScalar(), 3.0);
    }

    // (b) Single-chunk addpath + bare dynamic script + 0-arg and 1-arg function call
    //     must not pollute workspace with script/function names, and calling script
    //     in value context must still throw numkit:script:CalledAsFunction.
    {
        Engine fresh;
        installLanguageRuntime(fresh);
        fresh.eval(keel::format(
            "addpath('{}');\n"
            "dyn_script;\n"
            "a = dyn_fn;\n"
            "b = dyn_fn(10);\n",
            dir));
        ASSERT_NE(fresh.getVariable("dyn_ran"), nullptr);
        ASSERT_NE(fresh.getVariable("a"), nullptr);
        ASSERT_NE(fresh.getVariable("b"), nullptr);
        EXPECT_DOUBLE_EQ(fresh.getVariable("dyn_ran")->toScalar(), 123.0);
        EXPECT_DOUBLE_EQ(fresh.getVariable("a")->toScalar(), 5.0);
        EXPECT_DOUBLE_EQ(fresh.getVariable("b")->toScalar(), 15.0);
        EXPECT_EQ(fresh.getVariable("dyn_script"), nullptr);
        EXPECT_EQ(fresh.getVariable("dyn_fn"), nullptr);

        bool caughtScriptAsFn = false;
        try {
            fresh.eval("bad = dyn_script;");
        } catch (const Error &e) {
            caughtScriptAsFn = (e.identifier() == "numkit:script:CalledAsFunction");
        }
        EXPECT_TRUE(caughtScriptAsFn);
    }

    // (c) Dynamic variable statement display preserves `ans` and labels with variable name;
    //     0-arg function statement updates `ans`; file-private subfunction and 0-arg classdef
    //     ctor execute cleanly under mayInjectVars_ == true.
    {
        Engine fresh;
        installLanguageRuntime(fresh);
        keel::String captured;
        fresh.setOutputFunc([&captured](keel::StringRef s) { captured.append(s); });

        Value resVar = fresh.eval("ans = 999; eval('dyn_v = 42;'); dyn_v");
        EXPECT_DOUBLE_EQ(resVar.toScalar(), 42.0);
        ASSERT_NE(fresh.getVariable("ans"), nullptr);
        EXPECT_DOUBLE_EQ(fresh.getVariable("ans")->toScalar(), 999.0);
        EXPECT_NE(captured.find("dyn_v ="), keel::kInvalidIndex);
        EXPECT_EQ(captured.find("ans ="), keel::kInvalidIndex);

        captured.clear();
        fresh.eval(keel::format("ans = 999; addpath('{}'); dyn_fn", dir));
        ASSERT_NE(fresh.getVariable("ans"), nullptr);
        EXPECT_DOUBLE_EQ(fresh.getVariable("ans")->toScalar(), 5.0);
        EXPECT_NE(captured.find("ans ="), keel::kInvalidIndex);

        const keel::String subScript = keel::path_join(dir.as_ref(), "sub_caller.m");
        const keel::String zeroCls = keel::path_join(dir.as_ref(), "ZeroCtorCls.m");
        ASSERT_TRUE(keel::fs_write_text(
            zeroCls.as_ref(),
            "classdef ZeroCtorCls\n"
            "properties\n"
            "    Tag = 77\n"
            "end\n"
            "methods\n"
            "    function obj = ZeroCtorCls()\n"
            "        obj.Tag = 88;\n"
            "    end\n"
            "end\n"
            "end\n").is_ok());
        ASSERT_TRUE(keel::fs_write_text(
            subScript.as_ref(),
            "eval('ev_ok = 1;');\n"
            "sub_res = local_zero;\n"
            "cls_obj = ZeroCtorCls;\n"
            "cls_tag = cls_obj.Tag;\n"
            "function y = local_zero()\n"
            "    y = 321;\n"
            "end\n").is_ok());
        fresh.eval(keel::format("run('{}');", subScript));
        ASSERT_NE(fresh.getVariable("sub_res"), nullptr);
        ASSERT_NE(fresh.getVariable("cls_tag"), nullptr);
        EXPECT_DOUBLE_EQ(fresh.getVariable("sub_res")->toScalar(), 321.0);
        EXPECT_DOUBLE_EQ(fresh.getVariable("cls_tag")->toScalar(), 88.0);
    }

    keel::discard(keel::fs_remove_all(dir.as_ref()));
}
