// tests/cpp_api_test.cpp
// Direct C++20 API tests for <numkit/engine/engine.hpp> (numkit_engine only).

#include <gtest/gtest.h>
#include <keel/core.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/reactive_session.hpp>

using namespace numkit;

TEST(NumkitEngineCppApiTest, BareEngineAndLanguageRuntime)
{
    Engine engine;
    installLanguageRuntime(engine);

    const Value res = engine.eval("a = [1 2; 3 4]; a(2, 1) + a(1, 2);");
    EXPECT_DOUBLE_EQ(res.toScalar(), 5.0);

    bool cleared = false;
    engine.setClearScreenFunc([&cleared]() { cleared = true; });
    engine.eval("clc;");
    EXPECT_TRUE(cleared);

    DisplayFormat fmt;
    fmt.style = NumericDisplayStyle::Long;
    fmt.spacing = DisplayLineSpacing::Compact;
    engine.setDisplayFormat(fmt);
    EXPECT_EQ(engine.displayFormat().style, NumericDisplayStyle::Long);
    EXPECT_EQ(engine.displayFormat().spacing, DisplayLineSpacing::Compact);

    engine.eval("x = 123;");
    auto vars = engine.workspaceVarNames(true);
    bool hasX = false;
    for (const auto &v : vars) {
        if (v == "x") hasX = true;
    }
    EXPECT_TRUE(hasX);
    EXPECT_TRUE(engine.removeVariable("x"));
    EXPECT_EQ(engine.getVariable("x"), nullptr);
}

TEST(NumkitEngineCppApiTest, ReactiveAndDebugSessions)
{
    Engine engine;
    installLanguageRuntime(engine);

    ReactiveSession rs(engine);
    ASSERT_TRUE(rs.load("k = 4; y = k * 5;"));
    EXPECT_DOUBLE_EQ(engine.getVariable("y")->toScalar(), 20.0);
    rs.setParam("k", Value::scalar(9.0));
    EXPECT_EQ(rs.evalDirty(), 1u);
    EXPECT_DOUBLE_EQ(engine.getVariable("y")->toScalar(), 45.0);

    DebugSession dbg(engine);
    const keel::u16 bps[] = {2u};
    dbg.setBreakpoints(bps);
    EXPECT_EQ(dbg.start("u = 2;\nv = u + 8;\n"), ExecStatus::Paused);
    EXPECT_EQ(dbg.snapshot().line, 2u);
    EXPECT_EQ(dbg.resume(DebugAction::Continue), ExecStatus::Completed);
    EXPECT_DOUBLE_EQ(engine.getVariable("v")->toScalar(), 10.0);
}
