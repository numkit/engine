// tests/gtest/engine_architecture_test.cpp
// Architectural contract & regression suite for sealed Engine / DebugSession /
// ReactiveSession facades, stateless reentrant compilation, session isolation,
// and deterministic handle GC.

#include <gtest/gtest.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/m_lexer.hpp>
#include <numkit/engine/m_parser.hpp>
#include <numkit/engine/plugin_loader.hpp>
#include <numkit/engine/reactive_session.hpp>

using namespace numkit;

namespace {

class EngineArchitectureTest : public ::testing::Test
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

TEST_F(EngineArchitectureTest, OpaqueFacadeLayouts)
{
    EXPECT_LE(sizeof(Engine), 6u * sizeof(void *));
    EXPECT_EQ(sizeof(DebugSession), sizeof(keel::UniquePtr<int>));
    EXPECT_EQ(sizeof(ReactiveSession), sizeof(keel::UniquePtr<int>));
    EXPECT_EQ(sizeof(PluginLoader), sizeof(keel::UniquePtr<int>));

    Value v = engine.eval("a = 1:10; a(10) * 5 + a(5);");
    EXPECT_DOUBLE_EQ(v.toScalar(), 55.0);
}

TEST_F(EngineArchitectureTest, MultiEngineSessionIsolation)
{
    Engine e2;
    installLanguageRuntime(e2);

    keel::String out2;
    e2.setOutputFunc([&out2](keel::StringRef s) { out2.append(s); });

    engine.eval("x = 100; function y = iso_fn(a), y = a + 1; end");
    e2.eval("x = 200; function y = iso_fn(a), y = a * 3; end");

    EXPECT_DOUBLE_EQ(engine.eval("x;").toScalar(), 100.0);
    EXPECT_DOUBLE_EQ(e2.eval("x;").toScalar(), 200.0);
    EXPECT_DOUBLE_EQ(engine.eval("iso_fn(5);").toScalar(), 6.0);
    EXPECT_DOUBLE_EQ(e2.eval("iso_fn(5);").toScalar(), 15.0);

    // Top-level unsuppressed evaluation routes output only to its own Engine's OutputFunc.
    engine.eval("msg = 'one'", /*suppressTopLevelDisplay=*/false);
    e2.eval("msg = 'two'", /*suppressTopLevelDisplay=*/false);
    EXPECT_NE(out.find("one"), keel::kInvalidIndex);
    EXPECT_EQ(out.find("two"), keel::kInvalidIndex);
    EXPECT_NE(out2.find("two"), keel::kInvalidIndex);
    EXPECT_EQ(out2.find("one"), keel::kInvalidIndex);
}

TEST_F(EngineArchitectureTest, ReentrantStatelessCompilation)
{
    Value res = engine.eval(
        "f = @(n) eval('n * 2 + 1');\n"
        "function r = outer_calc(k)\n"
        "    function sub = inner_calc(m)\n"
        "        sub = m + 10;\n"
        "    end\n"
        "    r = inner_calc(k) + eval('k * 3');\n"
        "end\n"
        "a = eval('eval(''1 + 2 * 3'')');\n"
        "b = outer_calc(4) + f(5);\n"
        "res = a * 100 + b;");
    // a = 7, outer_calc(4) = 14 + 12 = 26, f(5) = 11 => b = 37 => 737.
    EXPECT_DOUBLE_EQ(res.toScalar(), 737.0);
}

TEST_F(EngineArchitectureTest, HandleFinalizerAndCycleGcDeterminism)
{
    keel::Array<keel::String> delTags;
    engine.registerDynamicFunction("record_del",
        [&delTags](keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value>, CallContext &) {
            if (!args.empty())
                delTags.push_back(args[0].toString());
        });

    engine.registerBuiltinClassSource(
        "classdef ArchNode < handle\n"
        "    properties\n"
        "        next = []\n"
        "        tag = ''\n"
        "    end\n"
        "    methods\n"
        "        function obj = ArchNode(t)\n"
        "            obj.tag = t;\n"
        "        end\n"
        "        function delete(obj)\n"
        "            record_del(obj.tag);\n"
        "        end\n"
        "    end\n"
        "end\n");

    engine.eval(
        "a = ArchNode('A');\n"
        "b = ArchNode('B');\n"
        "a.next = b;\n"
        "b.next = a;\n"
        "clear a b;\n");

    const keel::usize collected = engine.collectHandleCycles();
    EXPECT_GE(collected, 2u);
    EXPECT_EQ(delTags.size(), 2u);

    // Destroying an Engine that still owns cyclic handles with delete() destructors
    // must invoke finalizers cleanly before tearing down EngineImpl.
    keel::usize scopedCount = 0;
    {
        Engine scoped;
        installLanguageRuntime(scoped);
        scoped.registerDynamicFunction("record_scoped_del",
            [&scopedCount](keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value>, CallContext &) {
                ++scopedCount;
            });
        scoped.registerBuiltinClassSource(
            "classdef ScopedNode < handle\n"
            "    properties\n"
            "        peer = []\n"
            "    end\n"
            "    methods\n"
            "        function delete(~)\n"
            "            record_scoped_del();\n"
            "        end\n"
            "    end\n"
            "end\n");
        scoped.eval("p = ScopedNode(); q = ScopedNode(); p.peer = q; q.peer = p;");
    }
    EXPECT_EQ(scopedCount, 2u);
}

TEST_F(EngineArchitectureTest, SealedDebugSessionWorkflow)
{
    DebugSession dbg(engine);
    const keel::u16 bp[] = {3};
    dbg.setBreakpoints(bp);

    const char *script =
        "function z = helper_dbg(n)\n"
        "    a = n + 10;\n"
        "    b = a * 2;\n"
        "    z = b + 1;\n"
        "end\n"
        "out_val = helper_dbg(5);\n";

    ExecStatus st = dbg.start(script);
    EXPECT_EQ(st, ExecStatus::Paused);
    EXPECT_TRUE(dbg.isActive());

    auto snap = dbg.snapshot();
    EXPECT_EQ(snap.line, 3u);
    EXPECT_EQ(snap.functionName, "helper_dbg");
    EXPECT_FALSE(snap.callStack.empty());
    EXPECT_NE(dbg.eval("a").find("15"), keel::kInvalidIndex);

    st = dbg.resume(DebugAction::StepOver);
    EXPECT_EQ(st, ExecStatus::Paused);
    EXPECT_NE(dbg.eval("b").find("30"), keel::kInvalidIndex);

    st = dbg.resume(DebugAction::Continue);
    EXPECT_EQ(st, ExecStatus::Completed);
    EXPECT_FALSE(dbg.isActive());

    Value outVal = engine.eval("out_val;");
    EXPECT_DOUBLE_EQ(outVal.toScalar(), 31.0);
}

TEST_F(EngineArchitectureTest, SealedReactiveSessionWorkflow)
{
    ReactiveSession rx(engine);
    const char *notebook =
        "alpha = 2;\n"
        "beta = 5;\n"
        "indep = 99;\n"
        "derived = alpha + beta;\n"
        "final = derived * 10;\n";

    ASSERT_TRUE(rx.load(notebook)) << rx.lastError().c_str();
    EXPECT_EQ(rx.statementCount(), 5u);
    EXPECT_FALSE(rx.hasDirty());
    EXPECT_DOUBLE_EQ(engine.eval("final;").toScalar(), 70.0);

    const keel::u64 gen1 = rx.generation();
    rx.setParam("alpha", Value::scalar(4.0));
    EXPECT_TRUE(rx.hasDirty());

    // Only downstream statements (`derived`, `final`) re-evaluate; `indep` stays untouched.
    const keel::usize partialEval = rx.evalDirty();
    EXPECT_LT(partialEval, rx.statementCount());
    EXPECT_EQ(partialEval, 2u);
    EXPECT_GT(rx.generation(), gen1);
    EXPECT_DOUBLE_EQ(engine.eval("final;").toScalar(), 90.0);
    EXPECT_DOUBLE_EQ(engine.eval("indep;").toScalar(), 99.0);
}

TEST_F(EngineArchitectureTest, SealedFrontendLexerAndParserIdempotence)
{
    Lexer lex("x = 1 + 2; % comment\ny = x * 3;\n");
    const auto t1 = lex.tokenize();
    const auto t2 = lex.tokenize();
    ASSERT_EQ(t1.size(), t2.size());
    for (keel::usize i = 0; i < t1.size(); ++i) {
        EXPECT_EQ(t1[i].type, t2[i].type);
        EXPECT_EQ(t1[i].value, t2[i].value);
    }

    Parser parser(lex.tokenize());
    ASTNodePtr ast1 = parser.parse();
    ASTNodePtr ast2 = parser.parse();
    ASSERT_TRUE(ast1);
    ASSERT_TRUE(ast2);
    EXPECT_EQ(ast1->type, NodeType::BLOCK);
    EXPECT_EQ(ast2->type, NodeType::BLOCK);
    EXPECT_EQ(ast1->children.size(), ast2->children.size());

    keel::String fnName;
    const char *mfile =
        "\xEF\xBB\xBF%{\n"
        "function fake_inside_block_comment()\n"
        "%}\n"
        "function [a, ...\n"
        "          b] = my_entry(x)\n"
        "    a = x; b = x + 1;\n"
        "end\n";
    EXPECT_TRUE(primaryFunctionOfFile(mfile, fnName));
    EXPECT_EQ(fnName, "my_entry");
    EXPECT_FALSE(primaryFunctionOfFile("x = 1;\n", fnName));
}
