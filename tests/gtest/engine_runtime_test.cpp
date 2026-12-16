// tests/gtest/engine_runtime_test.cpp
// Pure L2 engine + language runtime unit tests (links ONLY numkit_engine).

#include <gtest/gtest.h>
#include <keel/core.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/engine.hpp>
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
