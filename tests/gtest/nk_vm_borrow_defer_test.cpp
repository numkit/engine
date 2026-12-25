// tests/gtest/nk_vm_borrow_defer_test.cpp
// End-to-end tests for ref<T>, PinContainerElem, transactional write-back rollback,
// box<T> identity/pinning, LIFO defer, try/catch, multi-file DAG use("..."), and io.
#include <gtest/gtest.h>

#include <keel/fs.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/nk_resolver.hpp>
#include <numkit/engine/nk_runtime.hpp>
#include "common/nk_payloads.hpp"

namespace {

using namespace numkit;

keel::String runCapture(Engine &eng, keel::StringRef code, const NkExecOptions &opts = {})
{
    keel::String out;
    auto prev = eng.swapOutputFunc([&out](keel::StringRef s) { out.append(s); });
    try {
        keel::discard(evalNkSource(eng, code, opts));
    } catch (...) {
        eng.setOutputFunc(keel::move(prev));
        throw;
    }
    eng.setOutputFunc(keel::move(prev));
    return out;
}

TEST(NkVmBorrowDeferTest, RefBorrowAndSwapElems)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        inc = fn(r: ref<i64>) { *r = *r + 10; };
        n = i64(5);
        inc(&n);
        xs = list(1, 2, 3);
        swapelems(&xs, 1, 3);
        print(n, xs[1], xs[3]);
    )");
    EXPECT_EQ(out, "15 3 1\n");
}

TEST(NkVmBorrowDeferTest, PinnedContainerMutationRejectedAndUnpinnedAfterReturn)
{
    Engine eng;
    auto res = evalNkSourceSafe(eng, R"(
        xs = list(1, 2, 3);
        mut = fn(elem: ref<i64>, cb: ref<fn()>) {
            *elem = 42;
            cb();
        };
        mut(&xs[1], fn() { xs.push(99); });
    )");
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.errorId, "nk:pinned_container_mutation");

    const keel::String okOut = runCapture(eng, R"(
        xs = list(1, 2, 3);
        setVal = fn(elem: ref<i64>) { *elem = 42; };
        setVal(&xs[2]);
        xs.push(4);
        print(xs[2], length(xs));
    )");
    EXPECT_EQ(okOut, "42 4\n");
}

TEST(NkVmBorrowDeferTest, TransactionalOptFieldWriteBackAndRollback)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        Cfg = struct { minHz: f64; maxHz: f64; };
        Holder = struct { cfg: opt<Cfg>; };
        bump = fn(x: ref<f64>) { *x = 250.0; };
        bumpAndThrow = fn(x: ref<f64>) {
            *x = 999.0;
            error("boom");
        };
        h = Holder(.cfg = Cfg(10.0, 500.0));
        if h.cfg != none {
            bump(&h.cfg.minHz);
        }
        try {
            if h.cfg != none {
                bumpAndThrow(&h.cfg.minHz);
            }
        } catch e {
            print(e.message);
        }
        if h.cfg != none {
            print(h.cfg.minHz, h.cfg.maxHz);
        }
    )");
    EXPECT_EQ(out, "boom\n250 500\n");
}

TEST(NkVmBorrowDeferTest, BoxSharedIdentityAndRcPinning)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        b1 = box(10);
        b2 = b1;
        *b2 = 77;
        print(*b1, b1 == b2, b1 == box(77));
        Cfg = struct { minHz: f64; maxHz: f64; };
        mutate = fn(x: ref<f64>, slot: ref<box<Cfg>>) {
            *slot = box(Cfg(9.0, 9.0));
            *x = 333.0;
        };
        bc = box(Cfg(1.0, 2.0));
        saved = bc;
        mutate(&(*bc).minHz, &bc);
        print((*saved).minHz, (*bc).minHz);
    )");
    EXPECT_EQ(out, "77 true false\n333 9\n");
}

TEST(NkVmBorrowDeferTest, StrMatWriteBackCommitAndRollback)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        setOk = fn(s: ref<str>) { *s = "updated"; };
        setFail = fn(s: ref<str>) { *s = "bad"; error("fail"); };
        S = ["a", "b"];
        setOk(&S[1, 2]);
        try {
            setFail(&S[1, 2]);
        } catch e {
            print(e.message);
        }
        print(S[1, 1], S[1, 2]);
    )");
    EXPECT_EQ(out, "fail\na updated\n");
}

TEST(NkVmBorrowDeferTest, DeferLifoOrderAcrossControlFlowAndException)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        work = fn() {
            defer print("D1");
            defer print("D2");
            print("BODY");
            return;
        };
        work();
        for i in 1:3 {
            defer print("L", i);
            if i == 2 { continue; }
            print("I", i);
        }
        try {
            defer print("EXC_DEFER");
            error("err1");
        } catch e {
            print("CAUGHT", e.message);
        }
        try {
            defer { error("err2"); }
            error("err1");
        } catch e {
            print("REPLACED", e.message);
        }
    )");
    EXPECT_EQ(out, "BODY\nD2\nD1\nI 1\nL 1\nL 2\nI 3\nL 3\nEXC_DEFER\nCAUGHT err1\nREPLACED err2\n");
}

TEST(NkVmBorrowDeferTest, MultiFileDagSkipsImportedMain)
{
    Engine eng;
    NkVirtualSourceMap vfs;
    vfs.add("main.nk", R"(
        a = use("./lib_a");
        print(a.greet(), a.BASE);
    )");
    vfs.add("lib_a.nk", R"(
        pub BASE = 100;
        pub greet = fn() str { return "ok"; };
        print("SHOULD_NOT_RUN");
    )");
    NkExecOptions opts;
    opts.entryVirtualPath = keel::String::from("main.nk");
    opts.virtualFiles = &vfs;
    const keel::String out = runCapture(eng, *vfs.find("main.nk"), opts);
    EXPECT_EQ(out, "ok 100\n");
}

TEST(NkVmBorrowDeferTest, CowListAndDictMutatingMethods)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        Holder = struct { items: list<i64>; };
        a = list(1, 2);
        b = a;
        b.push(3);
        d1 = dict("x", 1; "y", 2);
        d2 = d1;
        d2.remove("x");
        h = Holder(list(5));
        h.items.push(9);
        print(length(a), length(b), d1.has("x"), d2.has("x"), length(h.items), h.items[2]);
    )");
    EXPECT_STREQ(out.c_str(), "2 3 true false 2 9\n");
}

TEST(NkVmBorrowDeferTest, PinMatElemWritesInPlaceWithoutRealloc)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        addLoop = fn(a: ref<f64>, n: i64) {
            for _ in 1:n {
                *a = *a + 1.0;
            }
        };
        A = [10.0, 20.0, 30.0];
        addLoop(&A[2], 100);
        print(A[1], A[2], A[3]);
    )");
    EXPECT_STREQ(out.c_str(), "10 120 30\n");

    Value mat = Value::nkMatrix(1u, 3u, ValueType::DOUBLE);
    mat.dataMut<keel::f64>()[0] = 1.0;
    mat.dataMut<keel::f64>()[1] = 2.0;
    mat.dataMut<keel::f64>()[2] = 3.0;
    const void *origPtr = mat.rawData();
    DataBuffer *db = mat.detachForElementBorrow();
    Value::pinBorrowBuffer(db);
    EXPECT_TRUE(mat.hasUniquePinnedBuffer(db));
    EXPECT_EQ(Value::pinnedBufferData(db), origPtr);
    nkWritePinnedElem(Value::pinnedBufferData(db), mat.type(), 1u, Value::scalar(42.0));
    EXPECT_TRUE(mat.hasUniquePinnedBuffer(db));
    EXPECT_EQ(mat.data<keel::f64>()[1], 42.0);
    Value::unpinBorrowBuffer(db);
}

TEST(NkVmBorrowDeferTest, RuntimeErrorCapturesFileLineAndStack)
{
    Engine eng;
    NkExecOptions opts;
    opts.entryVirtualPath = keel::String::from("err_trace.nk");
    const keel::String out = runCapture(eng, R"(
        boom = fn() {
            error("nk:test_boom", "kaboom");
        };
        try {
            boom();
        } catch e {
            print(e.id, e.line > 0, e.file != "", length(e.stack) >= 2);
        }
    )", opts);
    EXPECT_STREQ(out.c_str(), "nk:test_boom true true true\n");
}

TEST(NkVmBorrowDeferTest, IoBinaryEmbeddedNulAndAppend)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        io = use("io");
        p = "nk_test_bin_append.tmp";
        f = io.open(p, "wb");
        f.write(u8([0, 65, 0, 66]));
        f.close();
        bs = io.readBytes(p);
        ft = io.open(p, "w");
        ft.write("hello");
        ft.close();
        fa = io.open(p, "a");
        fa.write(" world");
        fa.close();
        print(numel(bs), bs[1], bs[2], bs[3], bs[4], io.readText(p));
    )");
    EXPECT_STREQ(out.c_str(), "4 0 65 0 66 hello world\n");
    keel::discard(keel::fs_remove("nk_test_bin_append.tmp"));
}

} // namespace
