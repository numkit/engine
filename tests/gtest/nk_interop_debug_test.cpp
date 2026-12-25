// tests/gtest/nk_interop_debug_test.cpp
// End-to-end tests for .nk <-> .m interop, EvalDriver .nk routing, and DebugSession on .nk.
#include <gtest/gtest.h>

#include <keel/string.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/nk_resolver.hpp>
#include <numkit/engine/nk_runtime.hpp>

namespace {

using namespace numkit;

TEST(NkInteropDebugTest, NkCallsMFunctionAndRejectsNone)
{
    Engine eng;
    eng.eval(R"(
        function y = nk_add_scale(x, s)
            y = [x(1) + s, x(2) + s, x(3) + s];
        end
    )");
    NkVirtualSourceMap vfs;
    vfs.add("nk_add_scale.m", "function y = nk_add_scale(x, s)\ny = [x(1) + s, x(2) + s, x(3) + s];\nend\n");
    vfs.add("entry.nk", R"(
        addScale = use("./nk_add_scale");
        v = addScale([1.0, 2.0, 3.0], i64(10));
        print(v[1], v[3]);
    )");
    NkExecOptions opts;
    opts.entryVirtualPath = keel::String::from("entry.nk");
    opts.virtualFiles = &vfs;

    keel::String out;
    auto prev = eng.swapOutputFunc([&out](keel::StringRef s) { out.append(s); });
    auto r = evalNkSourceSafe(eng, *vfs.find("entry.nk"), opts);
    eng.setOutputFunc(keel::move(prev));
    ASSERT_TRUE(r.ok) << r.errorMessage.c_str();
    EXPECT_EQ(out, "11 13\n");

    vfs.add("bad.nk", R"(
        addScale = use("./nk_add_scale");
        x: opt<f64> = none;
        v = addScale(x, 1.0);
    )");
    opts.entryVirtualPath = keel::String::from("bad.nk");
    auto bad = evalNkSourceSafe(eng, *vfs.find("bad.nk"), opts);
    EXPECT_FALSE(bad.ok);
    EXPECT_EQ(bad.errorId, "nk:unexpected_none");
}

TEST(NkInteropDebugTest, EvalFileSourceRoutesNkExtension)
{
    Engine eng;
    keel::String out;
    auto prev = eng.swapOutputFunc([&out](keel::StringRef s) { out.append(s); });
    eng.pushScriptOrigin("native", "", "demo.nk");
    auto r = eng.evalFileSourceSafe("x = 2 + 3;\nprint(x);\n", true);
    eng.popScriptOrigin();
    eng.setOutputFunc(keel::move(prev));
    ASSERT_TRUE(r.ok) << r.errorMessage.c_str();
    EXPECT_EQ(out, "5\n");
}

TEST(NkInteropDebugTest, DebugSessionBreakpointStepInspectAndEval)
{
    Engine eng;
    DebugSession dbg(eng);
    const keel::u16 bps[] = {4u};
    dbg.setBreakpoints(bps);
    const keel::StringRef src =
        "compute = fn(a: i64) i64 {\n"
        "    b = a + 10;\n"
        "    return b;\n"
        "};\n"
        "res = compute(5);\n"
        "print(res);\n";
    ExecStatus st = dbg.startNk(src, "dbg_demo.nk", true);
    ASSERT_EQ(st, ExecStatus::Paused) << dbg.errorMessage().c_str();
    st = dbg.resume(DebugAction::StepOver);
    ASSERT_EQ(st, ExecStatus::Paused) << dbg.errorMessage().c_str();
    auto snap = dbg.snapshot();
    EXPECT_GE(snap.callStack.size(), 1u);
    const keel::String evalRes = dbg.eval("res");
    EXPECT_EQ(evalRes, "15");
    EXPECT_EQ(dbg.eval("res + 5"), "20");
    dbg.eval("res = 42");
    st = dbg.resume(DebugAction::Continue);
    EXPECT_EQ(st, ExecStatus::Completed);
    EXPECT_EQ(dbg.takeOutput(), "42\n");
}

TEST(NkInteropDebugTest, MStructCoercesToTypedNkStruct)
{
    Engine eng;
    eng.eval(R"(
        function c = nk_get_cfg()
            c.minHz = 10;
            c.maxHz = 500;
        end
    )");
    NkVirtualSourceMap vfs;
    vfs.add("nk_get_cfg.m", "function c = nk_get_cfg()\nc.minHz = 10;\nc.maxHz = 500;\nend\n");
    vfs.add("entry.nk", R"(
        Cfg = struct { minHz: f64; maxHz: f64; };
        getCfg = use("./nk_get_cfg");
        cfg: Cfg = getCfg();
        print(isa<Cfg>(cfg), cfg.minHz, cfg.maxHz);
    )");
    NkExecOptions opts;
    opts.entryVirtualPath = keel::String::from("entry.nk");
    opts.virtualFiles = &vfs;

    keel::String out;
    auto prev = eng.swapOutputFunc([&out](keel::StringRef s) { out.append(s); });
    auto r = evalNkSourceSafe(eng, *vfs.find("entry.nk"), opts);
    eng.setOutputFunc(keel::move(prev));
    ASSERT_TRUE(r.ok) << r.errorMessage.c_str();
    EXPECT_STREQ(out.c_str(), "true 10 500\n");
}

TEST(NkInteropDebugTest, DebugSessionEvalOnMatrixAndStruct)
{
    Engine eng;
    DebugSession dbg(eng);
    const keel::StringRef src =
        "Cfg = struct { minHz: f64; maxHz: f64; };\n"
        "cfg = Cfg(10.0, 500.0);\n"
        "arr = [10.0, 20.0, 30.0];\n"
        "print(arr[2], cfg.minHz);\n";
    ExecStatus st = dbg.startNk(src, "dbg_nonscalar.nk", true);
    ASSERT_EQ(st, ExecStatus::Paused) << dbg.errorMessage().c_str();
    // Advance past cfg and arr initialization onto print(...)
    st = dbg.resume(DebugAction::StepOver);
    ASSERT_EQ(st, ExecStatus::Paused) << dbg.errorMessage().c_str();
    st = dbg.resume(DebugAction::StepOver);
    ASSERT_EQ(st, ExecStatus::Paused) << dbg.errorMessage().c_str();
    EXPECT_STREQ(dbg.eval("numel(arr)").c_str(), "3");
    EXPECT_STREQ(dbg.eval("cfg.minHz").c_str(), "10");
    dbg.eval("arr[2] = 99.0");
    st = dbg.resume(DebugAction::Continue);
    EXPECT_EQ(st, ExecStatus::Completed);
    EXPECT_STREQ(dbg.takeOutput().c_str(), "99 10\n");
}

} // namespace
