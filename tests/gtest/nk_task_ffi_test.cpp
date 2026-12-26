// tests/gtest/nk_task_ffi_test.cpp
// Stage 4 tests for .nk use("task") and use("ffi") in Bytecode VM & NkResolver.
#include <gtest/gtest.h>

#include <keel/atomic.h>
#include <keel/format.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/nk_runtime.hpp>
#include <numkit/engine/nk_ui_host.hpp>
#include "common/nk_payloads.hpp"

namespace {

using namespace numkit;

struct CountingUiHost final : NkUiHost {
    keel::Atomic<keel::i32> wakes{0};
    void run(const NkUiRunOpts &, keel::FunctionRef<void()>) override {}
    void wake() noexcept override { wakes.fetch_add(1, keel::MemoryOrder::Relaxed); }
    void toast(keel::StringRef, keel::StringRef) override {}
    void card(keel::u64, const NkUiBoxOpts &, keel::FunctionRef<void()>) override {}
    void row(keel::u64, const NkUiBoxOpts &, keel::FunctionRef<void()>) override {}
    void column(keel::u64, const NkUiBoxOpts &, keel::FunctionRef<void()>) override {}
    void splitView(keel::u64, keel::f64, bool, keel::FunctionRef<void()>) override {}
    void tabBar(keel::u64, keel::FunctionRef<void()>) override {}
    void tab(keel::u64, keel::StringRef, keel::FunctionRef<void()>) override {}
    void modal(keel::u64, keel::StringRef, keel::FunctionRef<void()>, keel::FunctionRef<void()>) override {}
    void scrollArea(keel::u64, const NkUiBoxOpts &, keel::FunctionRef<void()>) override {}
    void heading(keel::u64, keel::StringRef, keel::i64) override {}
    void label(keel::u64, keel::StringRef) override {}
    bool button(keel::u64, keel::StringRef, keel::StringRef, keel::StringRef) override { return false; }
    bool slider(keel::u64, keel::f64 &, keel::f64, keel::f64, keel::StringRef) override { return false; }
    bool stepSlider(keel::u64, keel::f64 &, keel::f64, keel::f64, keel::f64, keel::StringRef) override { return false; }
    bool toggleSwitch(keel::u64, bool &, keel::StringRef) override { return false; }
    bool checkbox(keel::u64, bool &, keel::StringRef) override { return false; }
    bool inputField(keel::u64, keel::String &, keel::StringRef) override { return false; }
    bool select(keel::u64, keel::i64 &, keel::ArrayRef<keel::String>, keel::StringRef) override { return false; }
    void canvasWidget(keel::u64, keel::f64, keel::f64, keel::FunctionRef<void(NkUiCanvas &, const NkUiRect &)>) override {}
};

Engine::EvalResult runNk(Engine &eng, keel::StringRef src) {
    return evalNkSourceSafe(eng, src);
}

keel::String testLibPathNormalized() {
#ifdef NK_FFI_TESTLIB_PATH
    keel::String s = keel::String::from(NK_FFI_TESTLIB_PATH);
    for (keel::usize i = 0u; i < s.size(); ++i) {
        if (s[i] == '\\') s[i] = '/';
    }
    return s;
#else
    return {};
#endif
}

TEST(NkTaskFfiVm, StaticDiagnosticsRejectNonSendableAndNonCAbi) {
    Engine eng;
    // Capturing box<i64> in task.spawn
    auto r1 = runNk(eng, R"(
task = use("task");
b = box<i64>(1);
h = task.spawn(fn() i64 { return *b; });
)");
    EXPECT_FALSE(r1.ok);
    EXPECT_EQ(r1.errorId.as_ref(), "nk:resolve:not_sendable");

    // task.Channel<box<i64>>
    auto r2 = runNk(eng, R"(
task = use("task");
ch = task.Channel<box<i64>>(.capacity = 4);
)");
    EXPECT_FALSE(r2.ok);
    EXPECT_EQ(r2.errorId.as_ref(), "nk:resolve:not_sendable");

    // Non-C-ABI str passed directly to lib.bind
    auto r3 = runNk(eng, R"(
ffi = use("ffi");
lib = ffi.open("dummy");
f = lib.bind<fn(str) i32>("foo");
)");
    EXPECT_FALSE(r3.ok);
    EXPECT_EQ(r3.errorId.as_ref(), "nk:resolve:not_c_abi");

    // Bare task.Channel() without <T>
    auto r4 = runNk(eng, R"(
task = use("task");
ch = task.Channel();
)");
    EXPECT_FALSE(r4.ok);
    EXPECT_EQ(r4.errorId.as_ref(), "nk:resolve:missing_type_arg");

    // Non-integer capacity on task.Channel<i64>
    auto r5 = runNk(eng, R"(
task = use("task");
ch = task.Channel<i64>(.capacity = "bad");
)");
    EXPECT_FALSE(r5.ok);
    EXPECT_EQ(r5.errorId.as_ref(), "nk:resolve:type_mismatch");

    // Mismatched initial value on task.Mutex<i64>
    auto r6 = runNk(eng, R"(
task = use("task");
m = task.Mutex<i64>("bad");
)");
    EXPECT_FALSE(r6.ok);
    EXPECT_EQ(r6.errorId.as_ref(), "nk:resolve:type_mismatch");

    // Zero-sized fixed matrix field inside POD struct is not C-ABI compatible
    auto r7 = runNk(eng, R"(
ffi = use("ffi");
BadPod = struct { z: mat<f32, 1, 0>; };
lib = ffi.open("dummy");
f = lib.bind<fn(BadPod) i32>("foo");
)");
    EXPECT_FALSE(r7.ok);
    EXPECT_EQ(r7.errorId.as_ref(), "nk:resolve:not_c_abi");
}

TEST(NkTaskFfiVm, SpawnJoinReadsModuleConstAndHelper) {
    Engine eng;
    auto r = runNk(eng, R"(
task = use("task");
FACTOR = i64(7);
scale = fn(x: i64) i64 { return x * FACTOR; };
h = task.spawn(fn() i64 { return scale(6); });
ans: i64 = h.join();
return ans;
)");
    ASSERT_TRUE(r.ok) << "line " << r.errorLine << ":" << r.errorCol << " " << r.errorMessage.c_str();
    EXPECT_EQ(nkReadI64(r.value), 42);
}

TEST(NkTaskFfiVm, ChannelMpmcRendezvousTimeoutsAndForLoop) {
    Engine eng;
    auto r = runNk(eng, R"(
task = use("task");
ch = task.Channel<i64>(.capacity = 8);
p1 = task.spawn(fn() {
    for k in 1:100 { ch.send(i64(k)); }
});
p2 = task.spawn(fn() {
    for k in 101:200 { ch.send(i64(k)); }
});
consumer = task.spawn(fn() i64 {
    s: i64 = 0;
    for k in 1:200 {
        item = ch.recv();
        if item != none { s += item; }
    }
    return s;
});
p1.join();
p2.join();
ch.close();
total: i64 = consumer.join();
ch2 = task.Channel<i64>(.capacity = 4);
ch2.send(i64(10));
ch2.send(i64(20));
ch2.close();
fcnt: i64 = 0;
fsum: i64 = 0;
for i, v in ch2 {
    fcnt = i;
    fsum += v;
}
return ch.isClosed() && total == 20100 && fcnt == 2 && fsum == 30 && !ch.trySend(i64(1));
)");
    ASSERT_TRUE(r.ok) << "line " << r.errorLine << ":" << r.errorCol << " " << r.errorMessage.c_str();
    EXPECT_TRUE(r.value.toBool());

    // Rendezvous capacity = 0 + timeouts
    auto r2 = runNk(eng, R"(
task = use("task");
rdv = task.Channel<i64>(.capacity = 0);
timedOut: bool = !rdv.sendTimeout(i64(5), 0.01);
recvTimedOut: bool = (rdv.recvTimeout(0.01) == none);
t = task.spawn(fn() { rdv.send(i64(99)); rdv.close(); });
v = rdv.recv();
t.join();
return timedOut && recvTimedOut && v == 99;
)");
    ASSERT_TRUE(r2.ok) << r2.errorMessage.c_str();
    EXPECT_TRUE(r2.value.toBool());
}

TEST(NkTaskFfiVm, ParMapRangeMatListAndErrorPropagation) {
    Engine eng;
    auto r = runNk(eng, R"(
task = use("task");
v = task.parMap(1:8, fn(x: i64) i64 { return x * x; }, .workers = 2);
m = mat<f64>(1.0, 2.0; 3.0, 4.0);
m2 = task.parMap(m, fn(x: f64) f64 { return x * 10.0; });
s = sum(v[:]) + sum(m2[:]);
return s;
)");
    ASSERT_TRUE(r.ok) << "line " << r.errorLine << ":" << r.errorCol << " " << r.errorMessage.c_str();
    EXPECT_DOUBLE_EQ(nkReadF64(r.value), 204.0 + 100.0);

    // Error propagation aborts remaining work and rethrows
    auto re = runNk(eng, R"(
task = use("task");
caught: bool = false;
try {
    task.parMap(1:16, fn(x: i64) i64 {
        if x == 5 { error("boom:five", "hit five"); }
        return x;
    });
} catch e {
    caught = (e.id == "boom:five");
}
return caught;
)");
    ASSERT_TRUE(re.ok) << re.errorMessage.c_str();
    EXPECT_TRUE(re.value.toBool());
}

TEST(NkTaskFfiVm, CancelSignalPiercesTryCatchSuspendsInDeferAndParentCatches) {
    Engine eng;
    auto r = runNk(eng, R"(
task = use("task");
log = task.Channel<i64>(.capacity = 8);
h = task.spawn(fn() {
    defer {
        try {
            error("cleanup:ignored", "local cleanup err");
        } catch _ {
            log.send(i64(2));
        }
        log.send(i64(3));
    }
    try {
        while true {
            task.sleep(0.01);
            task.checkCancel();
        }
    } catch _ {
        log.send(i64(999)); // MUST NOT execute when cancelled!
    }
});
task.sleep(0.03);
h.cancel();
caughtCancel: bool = false;
try {
    h.join();
} catch e {
    caughtCancel = (e.id == "task:cancelled");
}
log.close();
a = log.recv();
b = log.recv();
c = log.recv();
return caughtCancel && a == 2 && b == 3 && c == none;
)");
    ASSERT_TRUE(r.ok) << "line " << r.errorLine << ":" << r.errorCol << " " << r.errorMessage.c_str();
    EXPECT_TRUE(r.value.toBool());

    // Secondary uncaught error thrown from defer during active cancel inherits isCancelSignal (§6.2)
    // and records suppressed primary error in e.stack (§4.6.2).
    auto rs = runNk(eng, R"(
task = use("task");
outerSawBadCatch = task.Channel<bool>(.capacity = 4);
inner = fn() {
    defer {
        error("defer:secondary", "boom inside defer");
    }
    while true {
        task.sleep(0.01);
        task.checkCancel();
    }
};
h = task.spawn(fn() {
    try {
        inner();
    } catch _ {
        outerSawBadCatch.send(true);
    }
});
task.sleep(0.03);
h.cancel();
parentId: str = "";
hasSuppressed: bool = false;
try {
    h.join();
} catch e {
    parentId = e.id;
    for st in e.stack {
        if st.contains("suppressed [") { hasSuppressed = true; }
    }
}
outerSawBadCatch.close();
bad = outerSawBadCatch.recv();
return parentId == "defer:secondary" && hasSuppressed && bad == none;
)");
    ASSERT_TRUE(rs.ok) << rs.errorMessage.c_str();
    EXPECT_TRUE(rs.value.toBool());

    // Forged error("task:cancelled", ...) is NOT treated as unforgeable cancel signal (§6.2),
    // and task.checkCancel() inside an active defer body (including helper call) IS locally caught.
    auto rf = runNk(eng, R"(
task = use("task");
log = task.Channel<i64>(.capacity = 8);
helperInDefer = fn() {
    try {
        task.checkCancel();
    } catch _ {
        log.send(i64(7));
    }
};
h = task.spawn(fn() {
    forgedCaught: bool = false;
    try {
        error("task:cancelled", "forged user error");
    } catch _ {
        forgedCaught = true;
    }
    if forgedCaught { log.send(i64(1)); }
    defer {
        helperInDefer();
        log.send(i64(8));
    }
    while true {
        task.sleep(0.01);
        task.checkCancel();
    }
});
task.sleep(0.03);
h.cancel();
caughtCancel: bool = false;
try { h.join(); } catch e { caughtCancel = (e.id == "task:cancelled"); }
log.close();
x1 = log.recv();
x2 = log.recv();
x3 = log.recv();
return caughtCancel && x1 == 1 && x2 == 7 && x3 == 8;
)");
    ASSERT_TRUE(rf.ok) << rf.errorMessage.c_str();
    EXPECT_TRUE(rf.value.toBool());
}

TEST(NkTaskFfiVm, MutexWithLockAndUiWakeAndPinnedIsolation) {
    Engine eng;
    CountingUiHost ui;
    setNkUiHost(eng, &ui);
    auto r = runNk(eng, R"(
task = use("task");
m = task.Mutex<i64>(0);
h1 = task.spawn(fn() {
    for _ in 1:50 {
        m.withLock(fn(s: ref<i64>) { *s += 1; });
    }
});
h2 = task.spawn(fn() {
    for _ in 1:50 {
        m.withLock(fn(s: ref<i64>) { *s += 1; });
    }
});
h1.join();
h2.join();
val: i64 = m.withLock(fn(s: ref<i64>) i64 { return *s; });
ch = task.Channel<mat<f64>>(.capacity = 4);
big = mat<f64>(1.0, 2.0; 3.0, 4.0);
sub = big[:, 1];
ch.send(sub);
sub[1] = 999.0;
got = ch.recv();
// Slice + pinned matrix isolation across Channel.send
pinM = mat<f64>(10.0, 20.0, 30.0);
pinCopy = pinM;
ch.send(pinCopy);
mutRef = fn(elemRef: ref<f64>) { *elemRef = 777.0; };
mutRef(&pinM[1]);
pinGot = ch.recv();
t = task.every(0.02, fn() {});
task.sleep(0.06);
t.cancel();
t.join();
return val == 100 && got != none && pinM[1] == 777.0 && pinGot != none;
)");
    ASSERT_TRUE(r.ok) << "line " << r.errorLine << ":" << r.errorCol << " " << r.errorMessage.c_str();
    EXPECT_TRUE(r.value.toBool());
    EXPECT_GT(ui.wakes.load(keel::MemoryOrder::Relaxed), 0);
}

TEST(NkTaskFfiVm, MutexDeductionStructDetachAndEngineTeardown) {
    // Unannotated withLock callback + Mutex<T> deduction + struct slice send-detach
    Engine eng;
    auto r = runNk(eng, R"(
task = use("task");
Pkt = struct { data: mat<f64>; };
m = task.Mutex(i64(10));
res: i64 = m.withLock(fn(s) i64 {
    *s += 32;
    return *s;
});
ch = task.Channel<Pkt>(.capacity = 4);
big = mat<f64>(1.0, 2.0; 3.0, 4.0);
sub = big[:, 1];
ch.send(Pkt(.data = sub));
sub[1] = 999.0;
got = ch.recv();
okData: bool = false;
if got != none { okData = (got.data[1] == 1.0); }
return res == 42 && okData;
)");
    ASSERT_TRUE(r.ok) << "line " << r.errorLine << ":" << r.errorCol << " " << r.errorMessage.c_str();
    EXPECT_TRUE(r.value.toBool());

    // Unjoined background worker cancelled & joined safely on Engine destruction (0 UAF)
    {
        Engine tmpEng;
        auto rt = runNk(tmpEng, R"(
task = use("task");
h = task.spawn(fn() {
    for _ in 1:20 {
        task.sleep(0.01);
        task.checkCancel();
    }
});
return true;
)");
        ASSERT_TRUE(rt.ok) << rt.errorMessage.c_str();
        EXPECT_TRUE(rt.value.toBool());
    }
}

TEST(NkTaskFfiVm, FfiRoundTripScalarsBuffersStructsCallbackAndArcKeepAlive) {
    const keel::String libPath = testLibPathNormalized();
    if (libPath.empty()) GTEST_SKIP() << "NK_FFI_TESTLIB_PATH not defined";

    Engine eng;
    const keel::String src = keel::format(R"(
ffi = use("ffi");
CPoint2D = struct {{
    x: f64;
    y: f64;
    tag: i32;
    pad: i32;
}};
CFir4 = struct {{
    gain: f32;
    taps: mat<f32, 1, 4>;
}};

lib = ffi.open("{}");
addI32 = lib.bind<fn(i32, i32) i32>("c_add_i32");
scaleC64 = lib.bind<fn(c64, f64) c64>("c_scale_c64");
strChk = lib.bind<fn(ffi.Ptr) u32>("c_str_checksum");
sumF64 = lib.bind<fn(ffi.CPtr<f64>, i64) f64>("c_sum_f64");
scaleIn = lib.bind<fn(ffi.CPtr<f64>, i64, f64)>("c_scale_inplace_f64");
xformPt = lib.bind<fn(CPoint2D, f64) CPoint2D>("c_transform_pt");
scaleFir = lib.bind<fn(CFir4, f32) CFir4>("c_scale_fir4");
applyCb = lib.bind<fn(f64, ffi.Callback<fn(f64, i32) f64>, i32) f64>("c_apply_callback");
allocBuf = lib.bind<fn(i64) ffi.Ptr>("c_alloc_buffer");
isNullFn = lib.bind<fn(ffi.Ptr) i32>("c_is_null");

// Close handle early — Arc<DynLib> keeps bound functions alive (§12.1)!
lib.close();

s1 = addI32(i32(19), i32(23));
z1 = scaleC64(1.0 + 2.0i, 3.0);
cs = strChk(ffi.cstr("ABC"));
M = mat<f64>(1.0, 2.0, 3.0);
Mcopy = M;
tot1 = sumF64(ffi.ptr(M), i64(3));
scaleIn(ffi.mutPtr(&M), i64(3), 2.0);
tot2 = sumF64(ffi.ptr(M), i64(3));
totCopy = sumF64(ffi.ptr(Mcopy), i64(3));

p0 = CPoint2D(.x = 2.0, .y = 5.0, .tag = i32(7), .pad = i32(0));
p1 = xformPt(p0, 3.0);
f0 = CFir4(.gain = f32(2.0), .taps = f32([1.0, 2.0, 3.0, 4.0]));
f1 = scaleFir(f0, f32(3.0));
firOk = (f1.gain == f32(6.0)) && (f1.taps[1] == f32(3.0)) && (f1.taps[4] == f32(12.0));

cb = ffi.callback<fn(f64, i32) f64>(fn(x: f64, k: i32) f64 {{
    return x * f64(k) + 0.5;
}});
defer cb.close();
cbRes = applyCb(4.0, cb, i32(5));

raw = allocBuf(i64(64));
nullOk = (isNullFn(ffi.null) == i32(1)) && (raw != ffi.null);
ffi.free(raw);

return (s1 == i32(42)) && (real(z1) == 3.0) && (imag(z1) == 6.0)
    && (cs == u32(198)) && (tot1 == 6.0) && (tot2 == 12.0) && (totCopy == 6.0)
    && (p1.x == 7.0) && (p1.y == 13.0) && (p1.tag == i32(17)) && firOk
    && (cbRes == 20.5) && nullOk;
)", libPath);
    auto r = runNk(eng, src.as_ref());
    ASSERT_TRUE(r.ok) << "line " << r.errorLine << ":" << r.errorCol << " " << r.errorMessage.c_str();
    EXPECT_TRUE(r.value.toBool());
}

} // namespace
