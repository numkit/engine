// tests/gtest/nk_vm_core_test.cpp
// End-to-end tests for .nk core execution: scalars, math, matrices, indexing, str,
// range, iter, list, dict, struct, enum, match, generics, closures, broadcast, parallel assign.
#include <gtest/gtest.h>

#include <keel/math.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/nk_runtime.hpp>
#include "common/nk_payloads.hpp"

namespace {

using namespace numkit;

keel::String runCapture(Engine &eng, keel::StringRef code)
{
    keel::String out;
    auto prev = eng.swapOutputFunc([&out](keel::StringRef s) { out.append(s); });
    try {
        keel::discard(evalNkSource(eng, code));
    } catch (...) {
        eng.setOutputFunc(keel::move(prev));
        throw;
    }
    eng.setOutputFunc(keel::move(prev));
    return out;
}

TEST(NkVmCoreTest, ScalarsWrapAroundRealDomainAndBitcast)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        a = 1 / 2;
        b = 0.5 * i32(3);
        wu = u8(250) + u8(10);
        wi = i8(127) + i8(1);
        sa = satadd(u8(250), u8(10));
        ss = satsub(u8(5), u8(10));
        d = idiv(i64(7), i64(2));
        m = mod(i64(7), i64(4));
        r = sqrt(-1.0);
        z = sqrt(c64(-1.0));
        bc = bitcast<u32>(f32(1.0));
        print(a, b, wu, wi, sa, ss, d, m, isnan(r), imag(z), bc);
    )");
    EXPECT_EQ(out, "0.5 1.5 4 -128 255 0 3 3 true 1 1065353216\n");
}

TEST(NkVmCoreTest, MatricesRankPreservationAndIndexing)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        z1 = zeros(1, 1);
        covs = zeros(4, 5, 1);
        s3 = covs[:, :, 1:1];
        s2 = covs[:, :, 1];
        v = [10, 20, 30, 40];
        sl = v[2:3];
        col = v';
        csl = col[2:3];
        print(isa<mat<f64, 1, 1>>(z1), isa<f64>(z1), ndims(covs), isa<mat<f64, 4, 5, _>>(covs));
        print(ndims(s3), ndims(s2), v[2], numel(sl), size(sl, 1), size(sl, 2), size(csl, 1), size(csl, 2));
    )");
    EXPECT_EQ(out, "true false 3 true\n3 2 20 2 1 2 2 1\n");

    auto errRes = evalNkSourceSafe(eng, R"(
        M: mat<f64> = zeros(2, 3);
        x = M[1];
    )");
    EXPECT_FALSE(errRes.ok);
    EXPECT_EQ(errRes.errorId, "nk:nd_linear_index");
}

TEST(NkVmCoreTest, StringUtf8ParseAndFmt)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        s = "hi";
        u = "привет";
        print(s.byteLen(), u.charLen(), u.byteLen(), s.toUpper());
        p1 = i64.parse("ff", 16);
        p2 = i64.parse("bad");
        p3 = f64.parse("3.25");
        parts = "a,b,c".split(",");
        print(unwrapOr(p1, -1), isnone(p2), unwrapOr(p3, 0.0), str.join(parts, "|"));
        print(fmt("x={:.2f} n={:d}", 3.14159, 42));
    )");
    EXPECT_EQ(out, "2 6 12 HI\n255 true 3.25 a|b|c\nx=3.14 n=42\n");
}

TEST(NkVmCoreTest, RangeIterListAndOrderedDict)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        r = 1:2:9;
        sub = r[2:4];
        print(length(r), r[3], sub[1], sub[3]);
        xs = list.from(1:4);
        xs.push(5);
        last = xs.pop();
        print(length(xs), last, xs[2]);
        d = dict("b", 2; "a", 1; "c", 3);
        d["a"] = 10;
        ks = d.keys();
        print(ks[1], ks[2], ks[3], d["a"], d.has("z"), isnone(d.get("z")));
        acc = 0.0;
        M = [1, 2; 3, 4];
        for c in eachcol(M) {
            acc += sum(c);
        }
        print(acc);
    )");
    EXPECT_STREQ(out.c_str(), "5 5 3 7\n4 5 2\nb a c 10 false true\n10\n");
}

TEST(NkVmCoreTest, StructEnumMatchGenericsAndClosures)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        Mode = enum<i32> { Idle = 0; Active = 2; Done = 5; };
        Vec2 = struct {
            x: f64 = 1.0;
            y: f64 = 2.0;
            sumXY = fn(self) f64 { return self.x + self.y; };
            bump = fn(self: ref, dx: f64) { self.x += dx; };
        };
        v = Vec2(.y = 10.0);
        v.bump(4.0);
        pts = [Vec2(1.0, 2.0), Vec2(3.0, 4.0)];
        xs = pts.x;
        m = Mode.Active;
        lbl = match m {
            .Idle { "idle" }
            .Active { "active" }
            _ { "other" }
        };
        clamp<T> = fn(x: T, lo: T, hi: T) T {
            if x < lo { return lo; }
            if x > hi { return hi; }
            return x;
        };
        print(v.x, v.y, v.sumXY(), xs[1], xs[2], lbl, i32(m), clamp(15.0, 0.0, 10.0));
    )");
    EXPECT_EQ(out, "5 10 15 1 3 active 2 10\n");
}

TEST(NkVmCoreTest, BroadcastParallelAssignAndMutualRecursion)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        pair = fn(x: f64) (f64, f64) { return x * 2.0, x + 1.0; };
        a, b = pair.([1.0, 2.0, 3.0]);
        print(a[1], a[3], b[2]);
        x = 1;
        y = 2;
        x, y = y, x;
        arr = [10.0, 20.0, 30.0];
        idx = 1;
        idx, arr[idx] = idx + 1, 99.0;
        print(x, y, idx, arr[1], arr[2]);
        runParity = fn() {
            isEven = fn(n: i64) bool {
                if n == 0 { return true; }
                return isOdd(n - 1);
            };
            isOdd = fn(n: i64) bool {
                if n == 0 { return false; }
                return isEven(n - 1);
            };
            print(isEven(6), isOdd(5), isEven(5));
        };
        runParity();
    )");
    EXPECT_EQ(out, "2 6 3\n2 1 2 99 20\ntrue true false\n");
}

TEST(NkVmCoreTest, StringTypeIsScalarValueTypeString)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        x: any = "hello";
        S = ["hello", "world"];
        eq1 = ("hello" == "hello");
        eq2 = ("hello" == "hi");
        print(isa<str>(x), eq1, eq2, S[1, 2], fmt("{:?}", "hi"), list("hi"));
    )");
    EXPECT_STREQ(out.c_str(), "true true false world \"hi\" list(\"hi\")\n");
}

TEST(NkVmCoreTest, TypedBoundaryCoercionAndShapeChecks)
{
    Engine eng;
    auto badShape = evalNkSourceSafe(eng, R"(
        dyn: mat<f64> = zeros(1, 3);
        v: mat<f64, 1, 4> = dyn;
    )");
    EXPECT_FALSE(badShape.ok);
    EXPECT_EQ(badShape.errorId, "nk:shape_mismatch");

    auto badUnpack = evalNkSourceSafe(eng, R"(
        m2: any = ones(1, 2);
        s: f64 = m2;
    )");
    EXPECT_FALSE(badUnpack.ok);
    EXPECT_EQ(badUnpack.errorId, "nk:shape_mismatch");

    const keel::String okOut = runCapture(eng, R"(
        m1: any = ones(1, 1) * 7.5;
        s: f64 = m1;
        print(s);
    )");
    EXPECT_STREQ(okOut.c_str(), "7.5\n");
}

TEST(NkVmCoreTest, MatrixEqualityAndNdSwapElems)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        M = [1.0, 2.0; 3.0, 4.0];
        swapelems(&M, [1, 2], [2, 1]);
        print(isequal([1.0, 2.0], [1.0, 2.0]), isequal([1.0, nan], [1.0, nan]), isequaln([1.0, nan], [1.0, nan]));
        print(M[1, 2], M[2, 1]);
    )");
    EXPECT_STREQ(out.c_str(), "true false true\n3 2\n");
}

TEST(NkVmCoreTest, NestedLValuesAndSingleEval)
{
    Engine eng;
    const keel::String out = runCapture(eng, R"(
        Pt = struct { x: f64 = 0.0; };
        bumpPt = fn(r: ref<Pt>) { (*r).x = 99.0; };
        bumpList = fn(rl: ref<list<i64>>) { (*rl)[2] = 77; };
        p = Pt(1.0);
        bumpPt(&p);
        xs = list(10, 20, 30);
        bumpList(&xs);
        grid = list(list(1, 2), list(3, 4));
        grid[1][2] = 88;
        pts = [Pt(1.0), Pt(2.0)];
        i = 1;
        i, pts[i].x = i + 1, 55.0;
        pts[2].x += 10.0;
        print(p.x, xs[2], grid[1][2], i, pts[1].x, pts[2].x);
    )");
    EXPECT_STREQ(out.c_str(), "99 77 88 2 55 12\n");
}

} // namespace
