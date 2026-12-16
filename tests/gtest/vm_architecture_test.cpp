// tests/gtest/vm_architecture_test.cpp
// Pure L2 VM architectural invariants, CodeRegistry epochs, fiber re-entrancy,
// zero-copy debug pause/eval/abort, and unwind hygiene tests.

#include <gtest/gtest.h>
#include <keel/core.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "compiler/bytecode.hpp"
#include "engine/code_registry.hpp"
#include "vm/vm.hpp"
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/engine.hpp>

using namespace numkit;

namespace {

keel::Arc<BytecodeChunk> makeNamedChunk(const char *name, keel::u32 numRegs)
{
    auto chunk = keel::make_arc<BytecodeChunk>();
    chunk->name = keel::String::from(name);
    chunk->numRegisters = numRegs;
    return chunk;
}

class VmArchitectureTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        installLanguageRuntime(engine);
    }

    Engine engine;
};

} // namespace

TEST_F(VmArchitectureTest, OpaqueFacadeLayout)
{
    EXPECT_EQ(sizeof(VM), sizeof(keel::UniquePtr<int>));

    Value res = engine.eval("21 * 2;");
    EXPECT_DOUBLE_EQ(res.toScalar(), 42.0);
}

TEST_F(VmArchitectureTest, CodeRegistryEpochAndIsolation)
{
    CodeRegistry reg;
    const keel::u64 initEpoch = reg.epoch();
    EXPECT_EQ(reg.find("foo"), nullptr);
    EXPECT_FALSE(reg.findArc("foo"));

    auto c1 = makeNamedChunk("foo", 4);
    reg.putWorkspace(keel::String::from("foo"), c1);
    reg.bumpEpoch();
    const keel::u64 epochAfterPut = reg.epoch();
    EXPECT_GT(epochAfterPut, initEpoch);
    EXPECT_EQ(reg.find("foo"), c1.get());
    EXPECT_EQ(reg.findArc("foo").get(), c1.get());

    // Script scope shadows workspace until endScriptScope() while keeping Arc isolation.
    keel::Arc<BytecodeChunk> pinned = reg.findArc("foo");
    reg.beginScriptScope();
    auto cScript = makeNamedChunk("foo", 6);
    reg.putInCurrentScope(keel::String::from("foo"), cScript);
    EXPECT_TRUE(reg.inScriptScope());
    EXPECT_EQ(reg.find("foo"), cScript.get());
    {
        CodeRegistry::GlobalScopeGuard globalGuard(reg);
        EXPECT_FALSE(reg.inScriptScope());
    }
    EXPECT_TRUE(reg.inScriptScope());
    reg.endScriptScope();
    EXPECT_EQ(reg.find("foo"), c1.get());

    // Replacing a chunk bumps epoch while keeping previously pinned Arc alive.
    auto c2 = makeNamedChunk("foo", 8);
    reg.putWorkspace(keel::String::from("foo"), c2);
    reg.bumpEpoch();
    const keel::u64 epochAfterReplace = reg.epoch();
    EXPECT_GT(epochAfterReplace, epochAfterPut);
    EXPECT_EQ(reg.find("foo"), c2.get());
    EXPECT_EQ(pinned->numRegisters, 4u);
    EXPECT_EQ(reg.find("foo")->numRegisters, 8u);

    reg.erase("foo");
    reg.bumpEpoch();
    EXPECT_GT(reg.epoch(), epochAfterReplace);
    EXPECT_EQ(reg.find("foo"), nullptr);

    reg.clearWorkspace();
    EXPECT_EQ(reg.find("foo"), nullptr);
}

TEST_F(VmArchitectureTest, NestedFiberReentrancyAndRegStackGrowth)
{
    engine.eval(
        "function total = vm_deep_fib_rec(n, cb)\n"
        "  global VM_ARCH_ACC;\n"
        "  localPad1 = n + 1;\n"
        "  localPad2 = n + 2;\n"
        "  if n <= 0\n"
        "    VM_ARCH_ACC = VM_ARCH_ACC + 1;\n"
        "    total = eval('10 + 5');\n"
        "    return;\n"
        "  end\n"
        "  if n == 20\n"
        "    VM_ARCH_ACC = VM_ARCH_ACC + cb(n);\n"
        "  end\n"
        "  sub = vm_deep_fib_rec(n - 1, cb);\n"
        "  if localPad1 ~= n + 1 || localPad2 ~= n + 2\n"
        "    error('local registers clobbered across regStack growth');\n"
        "  end\n"
        "  total = sub + 1;\n"
        "end\n");

    Value res = engine.eval(
        "global VM_ARCH_ACC;\n"
        "VM_ARCH_ACC = 0;\n"
        "cb = @(x) x * 2;\n"
        "out = vm_deep_fib_rec(42, cb);\n"
        "[out, VM_ARCH_ACC];");

    ASSERT_EQ(res.numel(), 2u);
    const Value *outVar = engine.getVariable("out");
    const Value *accVar = engine.getVariable("VM_ARCH_ACC");
    ASSERT_NE(outVar, nullptr);
    ASSERT_NE(accVar, nullptr);
    EXPECT_DOUBLE_EQ(outVar->toScalar(), 57.0); // 15 + 42
    EXPECT_DOUBLE_EQ(accVar->toScalar(), 41.0); // 20*2 + 1
}

TEST_F(VmArchitectureTest, ZeroCopyDebugPauseEvalAndResume)
{
    engine.eval(
        "function y = vm_dbg_helper(a)\n"
        "  t = a + 3;\n"
        "  t = t * 1;\n"
        "  y = t * 2;\n"
        "end\n");

    DebugSession dbg(engine);
    const keel::u16 bps[] = {4u};
    dbg.setBreakpoints(bps);

    ExecStatus st = dbg.start(
        "u = 10;\n"
        "r = vm_dbg_helper(u);\n");
    ASSERT_EQ(st, ExecStatus::Paused);
    EXPECT_EQ(dbg.snapshot().line, 4u);

    EXPECT_GT(dbg.frameCount(), 1u);
    EXPECT_EQ(dbg.selectedFrame(), 0u);
    EXPECT_TRUE(dbg.frameUp());
    EXPECT_EQ(dbg.selectedFrame(), 1u);
    EXPECT_NE(dbg.eval("u").find("10"), keel::kInvalidIndex);
    EXPECT_TRUE(dbg.frameDown());
    EXPECT_EQ(dbg.selectedFrame(), 0u);

    // Zero-copy live mutation via multi-statement debug eval in paused register frame.
    EXPECT_NE(dbg.eval("t = 50; dbgExtra = pi; t").find("50"), keel::kInvalidIndex);
    EXPECT_NE(dbg.eval("t").find("50"), keel::kInvalidIndex);
    {
        auto snap = dbg.snapshot();
        bool hasExtra = false;
        bool shadowedPi = false;
        for (const auto &v : snap.variables) {
            if (v.name == "dbgExtra" && v.value) {
                hasExtra = true;
                EXPECT_NEAR(v.value->toScalar(), 3.141592653589793, 1e-12);
            }
            if (v.name == "pi")
                shadowedPi = true;
        }
        EXPECT_TRUE(hasExtra);
        EXPECT_FALSE(shadowedPi);
    }

    st = dbg.resume(DebugAction::Continue);
    EXPECT_EQ(st, ExecStatus::Completed);
    const Value *rVal = engine.getVariable("r");
    ASSERT_NE(rVal, nullptr);
    EXPECT_DOUBLE_EQ(rVal->toScalar(), 100.0);
}

TEST_F(VmArchitectureTest, DebugAbortPausedExecutionSyncsWorkspace)
{
    DebugSession dbg(engine);
    const keel::u16 bps[] = {2u};
    dbg.setBreakpoints(bps);

    ASSERT_EQ(dbg.start("a = 77;\nb = a + 1;\n"), ExecStatus::Paused);
    EXPECT_EQ(dbg.snapshot().line, 2u);

    dbg.stop();
    EXPECT_FALSE(dbg.isActive());

    const Value *aVal = engine.getVariable("a");
    ASSERT_NE(aVal, nullptr);
    EXPECT_DOUBLE_EQ(aVal->toScalar(), 77.0);
    EXPECT_EQ(engine.getVariable("b"), nullptr);

    Value next = engine.eval("a + 23;");
    EXPECT_DOUBLE_EQ(next.toScalar(), 100.0);
}

TEST_F(VmArchitectureTest, ErrorPauseAndUnwindCleanup)
{
    engine.eval(
        "function vm_throw_inner(msg)\n"
        "  error(msg);\n"
        "end\n");

    engine.eval(
        "caughtMsg = '';\n"
        "try\n"
        "  vm_throw_inner('vm_arch_boom');\n"
        "catch err\n"
        "  caughtMsg = err.message;\n"
        "end\n");
    const Value *caughtMsg = engine.getVariable("caughtMsg");
    ASSERT_NE(caughtMsg, nullptr);
    EXPECT_NE(caughtMsg->toString().find("vm_arch_boom"), keel::kInvalidIndex);

    DebugSession dbg(engine);
    dbg.setStopOnError(true);
    ExecStatus st = dbg.start("x = 5;\nvm_throw_inner('vm_arch_err_pause');\n");
    ASSERT_EQ(st, ExecStatus::Paused);
    EXPECT_TRUE(dbg.atErrorPause());
    EXPECT_NE(dbg.errorPauseMessage().find("vm_arch_err_pause"), keel::kInvalidIndex);

    dbg.stop();
    EXPECT_FALSE(dbg.isActive());

    Value clean = engine.eval("1 + 2;");
    EXPECT_DOUBLE_EQ(clean.toScalar(), 3.0);
}
