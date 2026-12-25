// tests/gtest/nk_stage2_json_bin_test.cpp
// Stage 2 tests for use("json"), use("bin"), and trailing-block ref mutations.
#include <gtest/gtest.h>

#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/nk_runtime.hpp>
#include <numkit/engine/nk_ui_host.hpp>

namespace {

using namespace numkit;

TEST(NkStage2JsonBinTest, JsonRoundTripStructsEnumsOptsCollectionsAndMatrices)
{
    Engine eng;
    keel::String out;
    auto prev = eng.swapOutputFunc([&out](keel::StringRef s) { out.append(s); });
    const keel::StringRef src = R"(
        json = use("json");

        Mode = enum { Fast; Accurate; }

        Cfg = struct {
            name: str;
            count: i64 = 7;
            ratio: f64;
            ok: bool;
            mode: Mode;
            note: opt<str> = none;
            tags: list<str>;
            weights: mat<f64, 1, 3>;
            grid: mat<f64, 2, 2>;
        }

        c = Cfg(
            .name = "alpha",
            .ratio = 2.5,
            .ok = true,
            .mode = .Accurate,
            .tags = list("a", "b"),
            .weights = [1.0, 2.0, 3.0],
            .grid = [1.0, 2.0; 3.0, 4.0],
        );

        s = json.encode(c, .pretty = true);
        d = json.decode<Cfg>(s);
        print(d.name, d.count, d.ratio, d.ok, d.note == none, numel(d.tags), d.weights[2], d.grid[2, 1]);

        raw = `{"name":"beta","ratio":1.25,"ok":false,"mode":"Fast","tags":["x"],"weights":[4,5,6],"grid":{"dims":[2,2],"data":[1,3,2,4]}}`;
        d2 = json.decode<Cfg>(raw);
        print(d2.name, d2.count, d2.ratio, d2.ok, d2.grid[1, 2]);
    )";
    auto r = evalNkSourceSafe(eng, src);
    eng.setOutputFunc(keel::move(prev));
    ASSERT_TRUE(r.ok) << r.errorMessage.c_str();
    EXPECT_EQ(out, "alpha 7 2.5 true true 2 2 3\nbeta 7 1.25 false 2\n");
}

TEST(NkStage2JsonBinTest, BinPackUnpackPodEndiannessAndAlignment)
{
    Engine eng;
    keel::String out;
    auto prev = eng.swapOutputFunc([&out](keel::StringRef s) { out.append(s); });
    const keel::StringRef src = R"(
        bin = use("bin");

        Kind = enum<u8> { Idle = 0; Run = 2; }

        Header = struct {
            tag: u8;
            val: u32;
            kind: Kind;
            flag: bool;
        }

        h = Header(.tag = u8(0xAA), .val = u32(0x01020304), .kind = .Run, .flag = true);
        pLittle = bin.pack(h, .endian = .Little, .align = .Packed);
        pBig = bin.pack(h, .endian = .Big, .align = .Packed);
        pC = bin.pack(h, .endian = .Little, .align = .C);

        h1, next1 = bin.unpack<Header>(pLittle, .endian = .Little, .align = .Packed, .offset = 1);
        h2, next2 = bin.unpack<Header>(pBig, .endian = .Big, .align = .Packed, .offset = 1);
        h3, next3 = bin.unpack<Header>(pC, .endian = .Little, .align = .C, .offset = 1);

        print(numel(pLittle), next1, numel(pC), next3);
        print(h1.tag == u8(0xAA), h1.val == u32(0x01020304), h1.flag);
        print(h2.tag == u8(0xAA), h2.val == u32(0x01020304), h2.flag);
        print(h3.tag == u8(0xAA), h3.val == u32(0x01020304), h3.flag);
        print(pLittle[2] == u8(0x04), pBig[2] == u8(0x01));
    )";
    auto r = evalNkSourceSafe(eng, src);
    eng.setOutputFunc(keel::move(prev));
    ASSERT_TRUE(r.ok) << r.errorMessage.c_str();
    EXPECT_EQ(out, "7 8 12 13\ntrue true true\ntrue true true\ntrue true true\ntrue true\n");
}

TEST(NkStage2JsonBinTest, TrailingBlockMutatesOuterLocalsAndSelfRef)
{
    class MinimalTestHost final : public NkUiHost {
    public:
        void run(const NkUiRunOpts&, keel::FunctionRef<void()> viewPass) override {
            viewPass();
        }
        void wake() noexcept override {}
        void toast(keel::StringRef, keel::StringRef) override {}
        void card(keel::u64, const NkUiBoxOpts&, keel::FunctionRef<void()> body) override { body(); }
        void row(keel::u64, const NkUiBoxOpts&, keel::FunctionRef<void()> body) override { body(); }
        void column(keel::u64, const NkUiBoxOpts&, keel::FunctionRef<void()> body) override { body(); }
        void splitView(keel::u64, keel::f64, bool, keel::FunctionRef<void()> body) override { body(); }
        void tabBar(keel::u64, keel::FunctionRef<void()> body) override { body(); }
        void tab(keel::u64, keel::StringRef, keel::FunctionRef<void()> body) override { body(); }
        void modal(keel::u64, keel::StringRef, keel::FunctionRef<void()>, keel::FunctionRef<void()> body) override { body(); }
        void scrollArea(keel::u64, const NkUiBoxOpts&, keel::FunctionRef<void()> body) override { body(); }
        void heading(keel::u64, keel::StringRef, keel::i64) override {}
        void label(keel::u64, keel::StringRef) override {}
        bool button(keel::u64, keel::StringRef, keel::StringRef, keel::StringRef) override { return true; }
        bool slider(keel::u64, keel::f64&, keel::f64, keel::f64, keel::StringRef) override { return false; }
        bool stepSlider(keel::u64, keel::f64&, keel::f64, keel::f64, keel::f64, keel::StringRef) override { return false; }
        bool toggleSwitch(keel::u64, bool&, keel::StringRef) override { return false; }
        bool checkbox(keel::u64, bool&, keel::StringRef) override { return false; }
        bool inputField(keel::u64, keel::String&, keel::StringRef) override { return false; }
        bool select(keel::u64, keel::i64&, keel::ArrayRef<keel::String>, keel::StringRef) override { return false; }
        void canvasWidget(keel::u64, keel::f64, keel::f64,
                          keel::FunctionRef<void(NkUiCanvas&, const NkUiRect&)>) override {}
    };

    Engine eng;
    MinimalTestHost host;
    setNkUiHost(eng, &host);

    keel::String out;
    auto prev = eng.swapOutputFunc([&out](keel::StringRef s) { out.append(s); });
    const keel::StringRef src = R"(
        ui = use("ui");

        Counter = struct {
            n: i64 = 0;
            step = fn(self: ref) {
                ui.Card(.gap = 4.0) {
                    if ui.Button("Inc") {
                        self.n += 1;
                    }
                }
            }
        }

        c = Counter();
        c.step();
        localCount = 10;
        ui.Row(.gap = 4.0) {
            localCount += 5;
        }
        print(c.n, localCount);
    )";
    auto r = evalNkSourceSafe(eng, src);
    eng.setOutputFunc(keel::move(prev));
    setNkUiHost(eng, nullptr);
    ASSERT_TRUE(r.ok) << r.errorMessage.c_str();
    EXPECT_EQ(out, "1 15\n");
}

TEST(NkStage2JsonBinTest, JsonEdgeCasesNonFiniteComplexColumnAndAny)
{
    {
        Engine eng;
        const keel::StringRef src = R"(
            json = use("json");
            s = json.encode(nan);
        )";
        auto r = evalNkSourceSafe(eng, src);
        EXPECT_FALSE(r.ok);
    }
    {
        Engine eng;
        keel::String out;
        auto prev = eng.swapOutputFunc([&out](keel::StringRef s) { out.append(s); });
        const keel::StringRef src = R"(
            json = use("json");
            sNaN = json.encode(nan, .allowNonFinite = true);
            sInf = json.encode(inf, .allowNonFinite = true);
            print(sNaN, sInf);

            z = [1.0 + 2.0i, 3.0 - 4.0i; -5.0 + 0.5i, 6.0 + 0.0i];
            zs = json.encode(z);
            zd = json.decode<mat<c64, 2, 2>>(zs);
            print(real(zd[1, 2]), imag(zd[1, 2]), real(zd[2, 1]), imag(zd[2, 1]));

            col = json.decode<mat<f64, 4, 1>>(`[10, 20, 30, 40]`);
            print(col[1, 1], col[4, 1]);

            a = json.decode<any>(`{"k":42,"v":[1,2]}`);
            print(a["k"], numel(a["v"]));
        )";
        auto r = evalNkSourceSafe(eng, src);
        eng.setOutputFunc(keel::move(prev));
        ASSERT_TRUE(r.ok) << r.errorMessage.c_str();
        EXPECT_EQ(out, "\"NaN\" \"Infinity\"\n3 -4 -5 0.5\n10 40\n42 2\n");
    }
}

TEST(NkStage2JsonBinTest, BinUnpackValidationEofAndTryMultiReturn)
{
    Engine eng;
    keel::String out;
    auto prev = eng.swapOutputFunc([&out](keel::StringRef s) { out.append(s); });
    const keel::StringRef src = R"(
        bin = use("bin");

        Kind = enum<u8> { Idle = 0; Run = 2; }
        Header = struct {
            tag: u8;
            val: u32;
            kind: Kind;
            flag: bool;
        }

        h0 = Header(.tag = u8(0x5A), .val = u32(0x11223344), .kind = .Run, .flag = true);
        pLittle = bin.pack(h0, .endian = .Little, .align = .Packed);

        badBool = pLittle;
        badBool[7] = u8(2);
        gotBadBool = false;
        try {
            bin.unpack<Header>(badBool, .offset = 1);
        } catch e {
            gotBadBool = (e.id == "nk:bin_invalid_bool");
        }

        badEnum = pLittle;
        badEnum[6] = u8(9);
        gotBadEnum = false;
        try {
            bin.unpack<Header>(badEnum, .offset = 1);
        } catch e {
            gotBadEnum = (e.id == "nk:bin_invalid_enum");
        }

        shortBuf = [u8(1), u8(2), u8(3)];
        gotEof = false;
        try {
            bin.unpack<Header>(shortBuf, .offset = 1);
        } catch e {
            gotEof = (e.id == "nk:bin_eof");
        }

        h, next = try {
            bin.unpack<Header>(pLittle, .offset = 1)
        } catch _ {
            return;
        };
        print(gotBadBool, gotBadEnum, gotEof, h.tag == u8(0x5A), h.val == u32(0x11223344), next);
    )";
    auto r = evalNkSourceSafe(eng, src);
    eng.setOutputFunc(keel::move(prev));
    ASSERT_TRUE(r.ok) << r.errorMessage.c_str();
    EXPECT_EQ(out, "true true true true true 8\n");
}

} // namespace
