#include <keel/fs.h>
#include <keel/ref.h>
#include <keel/math.h>
#include <gtest/gtest.h>
#include "lang/lang.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/cell_ops.hpp>
#include <algorithm>

using namespace numkit;

class LangTest : public ::testing::Test {
protected:
    void SetUp() override {
        engine = keel::make_unique<Engine>();
        installLanguageRuntime(*engine);
    }

    keel::UniquePtr<Engine> engine;
};

TEST_F(LangTest, Eval) {
    Value e = engine->eval("eval('2 + 3');");
    EXPECT_DOUBLE_EQ(e.toScalar(), 5.0);
}

TEST_F(LangTest, KeywordsAndVarNames) {
    Value kw = engine->eval("iskeyword('for');");
    EXPECT_TRUE(kw.toBool());

    Value nkw = engine->eval("iskeyword('my_var');");
    EXPECT_FALSE(nkw.toBool());

    Value vn = engine->eval("isvarname('valid_123');");
    EXPECT_TRUE(vn.toBool());

    Value nvn = engine->eval("isvarname('123_invalid');");
    EXPECT_FALSE(nvn.toBool());
}

TEST_F(LangTest, DirectCppLangAPI) {
    // Keywords
    EXPECT_TRUE(lang::iskeyword("for"));
    EXPECT_TRUE(lang::iskeyword("while"));
    EXPECT_TRUE(lang::iskeyword("function"));
    EXPECT_FALSE(lang::iskeyword("my_custom_var"));

    const auto &kwList = lang::keywords();
    EXPECT_GT(kwList.size(), 15u);
    EXPECT_NE(std::find(kwList.begin(), kwList.end(), "for"), kwList.end());

    // iskeyword Span overload returning cell array
    Value allKw = lang::iskeyword(keel::ArrayRef<Value>{});
    EXPECT_TRUE(allKw.isCell());
    EXPECT_EQ(allKw.numel(), kwList.size());

    // Variable names
    EXPECT_TRUE(lang::isvarname("valid_var_123"));
    EXPECT_TRUE(lang::isvarname("A"));
    EXPECT_FALSE(lang::isvarname("123_invalid"));
    EXPECT_FALSE(lang::isvarname(""));
    EXPECT_FALSE(lang::isvarname("invalid-dash"));
    EXPECT_FALSE(lang::isvarname("for")); // keyword is not a valid var name

    // isvarname Value overload
    EXPECT_TRUE(lang::isvarname(Value::fromString("validName")).toBool());
    EXPECT_FALSE(lang::isvarname(Value::scalar(123.0)).toBool());

    // Environment variables
    lang::setenv("NUMKIT_CPP_API_TEST", "active_42");
    EXPECT_EQ(lang::getenv("NUMKIT_CPP_API_TEST"), "active_42");

    Value envVal = lang::getenv(Value::fromString("NUMKIT_CPP_API_TEST"));
    EXPECT_EQ(envVal.toString(), "active_42");

    lang::setenv("NUMKIT_CPP_API_TEST", "");
    EXPECT_EQ(lang::getenv("NUMKIT_CPP_API_TEST"), "");
}

TEST_F(LangTest, CommandSyntaxWildcardsAndDots) {
    engine->eval("function r = cap_cmd(varargin)\n    r = varargin;\nend\n");

    auto checkArgs = [&](keel::StringRef stmt, std::initializer_list<const char *> expected) {
        engine->eval(stmt);
        Value ans = engine->eval("ans;");
        ASSERT_TRUE(ans.isCell()) << stmt.data();
        ASSERT_EQ(ans.numel(), expected.size()) << stmt.data();
        keel::usize idx = 0u;
        for (const char *exp : expected) {
            EXPECT_EQ(cells::at(ans, idx).toString(), exp) << stmt.data() << " arg " << idx;
            ++idx;
        }
    };

    checkArgs("cap_cmd *", {"*"});
    checkArgs("cap_cmd *.m", {"*.m"});
    checkArgs("cap_cmd .*", {".*"});
    checkArgs("cap_cmd ./*", {"./*"});
    checkArgs("cap_cmd .", {"."});
    checkArgs("cap_cmd ..", {".."});
    checkArgs("cap_cmd -end foo", {"-end", "foo"});
    checkArgs("cap_cmd ? ?.m", {"?", "?.m"});
    checkArgs("cap_cmd ~ ~/sub", {"~", "~/sub"});
    checkArgs("cap_cmd alpha ...\n    beta *.m", {"alpha", "beta", "*.m"});

    // Expressions MUST NOT be misparsed as commands
    EXPECT_DOUBLE_EQ(engine->eval("s = struct('a', 42); s .a;").toScalar(), 42.0);
    EXPECT_NEAR(engine->eval("pi * 2;").toScalar(), 6.283185307179586, 1e-12);
    EXPECT_NEAR(engine->eval("pi * ...\n    2;").toScalar(), 6.283185307179586, 1e-12);
    EXPECT_DOUBLE_EQ(engine->eval("a = 2; b = 3; a .* b;").toScalar(), 6.0);
    EXPECT_DOUBLE_EQ(engine->eval("a = 6; b = 2; a ./ b;").toScalar(), 3.0);
    EXPECT_DOUBLE_EQ(engine->eval("x = 5; y = 3; x * -y;").toScalar(), -15.0);
    EXPECT_DOUBLE_EQ(engine->eval("x = 5; x -1;").toScalar(), 4.0);
}

TEST_F(LangTest, AddpathRmpathPathMatlabContract) {
    keel::String out;
    engine->setOutputFunc([&out](keel::StringRef s) { out.append(s); });

    auto tmpRes = keel::fs_create_temp_dir("nk_addpath_");
    ASSERT_TRUE(tmpRes.is_ok());
    const keel::String root = keel::path_normalize(tmpRes.value().as_ref());
    const keel::String subA = keel::path_normalize(keel::path_join(root.as_ref(), "subA").as_ref());
    const keel::String subB = keel::path_normalize(keel::path_join(root.as_ref(), "subB").as_ref());
    const keel::String subC = keel::path_normalize(keel::path_join(root.as_ref(), "subC").as_ref());
    const keel::String fileP = keel::path_normalize(keel::path_join(root.as_ref(), "not_a_dir.m").as_ref());
    ASSERT_TRUE(keel::fs_create_dirs(subA.as_ref()).is_ok());
    ASSERT_TRUE(keel::fs_create_dirs(subB.as_ref()).is_ok());
    ASSERT_TRUE(keel::fs_create_dirs(subC.as_ref()).is_ok());
    ASSERT_TRUE(keel::fs_write_text(fileP.as_ref(), "x = 1;\n").is_ok());

    // `addpath *` must NOT throw, must warn, and must NOT pollute engine->path()
    out.clear();
    EXPECT_NO_THROW(engine->eval("addpath *"));
    EXPECT_TRUE(engine->path().empty());
    EXPECT_NE(out.find("Warning:"), keel::kInvalidIndex);
    engine->eval("[wmsg, wid] = lastwarn;");
    EXPECT_EQ(engine->eval("wid;").toString(), "MATLAB:mpath:nameNonexistentOrNotADirectory");

    // Warning suppression + rejecting regular files
    out.clear();
    engine->eval("warning('off', 'MATLAB:mpath:nameNonexistentOrNotADirectory');");
    engine->eval(keel::format("addpath('{}');", fileP));
    EXPECT_TRUE(engine->path().empty());
    EXPECT_EQ(out.find("Warning:"), keel::kInvalidIndex);
    engine->eval("warning('on', 'MATLAB:mpath:nameNonexistentOrNotADirectory');");

    // Default `-begin` preserves argument order [subA, subB] at the front
    engine->eval(keel::format("old0 = addpath('{}', '{}');", subA, subB));
    ASSERT_EQ(engine->path().size(), 2u);
    EXPECT_EQ(keel::path_normalize(engine->path()[0].as_ref()), subA);
    EXPECT_EQ(keel::path_normalize(engine->path()[1].as_ref()), subB);

    // `-end` appends [subA, subB, subC]
    engine->eval(keel::format("addpath('{}', '-end');", subC));
    ASSERT_EQ(engine->path().size(), 3u);
    EXPECT_EQ(keel::path_normalize(engine->path()[2].as_ref()), subC);

    // String scalar + default `-begin` moves subC to the front: [subC, subA, subB]
    engine->eval(keel::format("addpath(\"{}\");", subC));
    ASSERT_EQ(engine->path().size(), 3u);
    EXPECT_EQ(keel::path_normalize(engine->path()[0].as_ref()), subC);
    EXPECT_EQ(keel::path_normalize(engine->path()[1].as_ref()), subA);
    EXPECT_EQ(keel::path_normalize(engine->path()[2].as_ref()), subB);

    // `rmpath` returns previous `;`-joined path and warns if called again on absent dir
    engine->eval(keel::format("old1 = rmpath('{}');", subA));
    ASSERT_EQ(engine->path().size(), 2u);
    EXPECT_EQ(keel::path_normalize(engine->path()[0].as_ref()), subC);
    EXPECT_EQ(keel::path_normalize(engine->path()[1].as_ref()), subB);
    EXPECT_NE(engine->eval("old1;").toString().find(';'), keel::kInvalidIndex);

    out.clear();
    EXPECT_NO_THROW(engine->eval(keel::format("rmpath('{}');", subA)));
    EXPECT_NE(out.find("Warning:"), keel::kInvalidIndex);
    engine->eval("[wmsg2, wid2] = lastwarn;");
    EXPECT_EQ(engine->eval("wid2;").toString(), "MATLAB:rmpath:DirNotFound");

    // `path(old1)` round-trips `;`-delimited path string back to [subC, subA, subB]
    engine->eval("path(old1);");
    ASSERT_EQ(engine->path().size(), 3u);
    EXPECT_EQ(keel::path_normalize(engine->path()[0].as_ref()), subC);
    EXPECT_EQ(keel::path_normalize(engine->path()[1].as_ref()), subA);
    EXPECT_EQ(keel::path_normalize(engine->path()[2].as_ref()), subB);

    // `path(old0)` (initially empty `''`) clears path with ZERO warnings
    out.clear();
    EXPECT_NO_THROW(engine->eval("path(old0);"));
    EXPECT_TRUE(engine->path().empty());
    EXPECT_EQ(out.find("Warning:"), keel::kInvalidIndex);

    // Relative `addpath .` canonicalizes to an absolute normalized path (never literal ".")
    engine->eval("addpath .");
    ASSERT_EQ(engine->path().size(), 1u);
    EXPECT_NE(engine->path()[0], ".");
    EXPECT_TRUE(keel::path_is_absolute(engine->path()[0].as_ref()));
    engine->eval("path(old0);");

    // On Windows, case-insensitive deduplication & removal for native paths
    if (keel::fs_native_sep() == '\\') {
        keel::String upperA = subA.clone();
        upperA.to_ascii_upper_in_place();
        keel::String lowerA = subA.clone();
        lowerA.to_ascii_lower_in_place();
        engine->eval(keel::format("addpath('{}');", upperA));
        engine->eval(keel::format("addpath('{}');", lowerA));
        EXPECT_EQ(engine->path().size(), 1u);
        out.clear();
        engine->eval(keel::format("rmpath('{}');", upperA));
        EXPECT_TRUE(engine->path().empty());
        EXPECT_EQ(out.find("Warning:"), keel::kInvalidIndex);
    }

    // Strict numeric option flag validation
    EXPECT_THROW(engine->eval("addpath(1);"), numkit::Error);
    EXPECT_THROW(engine->eval(keel::format("addpath('{}', 5);", subA)), numkit::Error);

    keel::discard(keel::fs_remove_all(root.as_ref()));
}

TEST_F(LangTest, TopLevelScriptReturnSemantics) {
    // 1. Bare top-level return preserves prior assignments and halts remainder.
    engine->eval(
        "r_top = 1;\n"
        "return;\n"
        "r_top = 2;\n");
    EXPECT_DOUBLE_EQ(engine->getVariable("r_top")->toScalar(), 1.0);

    // 2. return inside catch ME halts remaining top-level statements (test_adequate_quick pattern).
    engine->eval(
        "r_catch = 10;\n"
        "try\n"
        "    error('boom');\n"
        "catch ME\n"
        "    r_catch = 20;\n"
        "    return;\n"
        "end\n"
        "r_catch = 99;\n");
    EXPECT_DOUBLE_EQ(engine->getVariable("r_catch")->toScalar(), 20.0);

    // 3. return inside try block halts remaining top-level statements.
    engine->eval(
        "r_try = 1;\n"
        "try\n"
        "    r_try = 2;\n"
        "    return;\n"
        "    r_try = 3;\n"
        "catch ME\n"
        "    r_try = -1;\n"
        "end\n"
        "r_try = 4;\n");
    EXPECT_DOUBLE_EQ(engine->getVariable("r_try")->toScalar(), 2.0);

    // 4. return inside if/else and for/while loops halts the whole script.
    engine->eval(
        "r_if = 0;\n"
        "if 1\n"
        "    r_if = 5;\n"
        "    return;\n"
        "end\n"
        "r_if = 6;\n");
    EXPECT_DOUBLE_EQ(engine->getVariable("r_if")->toScalar(), 5.0);

    engine->eval(
        "r_for = 0;\n"
        "for k = 1:5\n"
        "    r_for = k;\n"
        "    if k == 3\n"
        "        return;\n"
        "    end\n"
        "end\n"
        "r_for = 99;\n");
    EXPECT_DOUBLE_EQ(engine->getVariable("r_for")->toScalar(), 3.0);

    engine->eval(
        "r_while = 0;\n"
        "while r_while < 5\n"
        "    r_while = r_while + 1;\n"
        "    if r_while == 2\n"
        "        return;\n"
        "    end\n"
        "end\n"
        "r_while = 99;\n");
    EXPECT_DOUBLE_EQ(engine->getVariable("r_while")->toScalar(), 2.0);

    // 5. return inside a pure batch followed by an unbatched try/catch halts before the try block.
    engine->eval(
        "r_batch = 1;\n"
        "r_after_batch = 0;\n"
        "if r_batch == 1\n"
        "    r_batch = 42;\n"
        "    return;\n"
        "end\n"
        "try\n"
        "    r_after_batch = 7;\n"
        "catch ME\n"
        "    r_after_batch = -1;\n"
        "end\n");
    EXPECT_DOUBLE_EQ(engine->getVariable("r_batch")->toScalar(), 42.0);
    EXPECT_DOUBLE_EQ(engine->getVariable("r_after_batch")->toScalar(), 0.0);
}

TEST_F(LangTest, SystemDosUnixEnvAndEchoContract) {
    keel::String captured;
    engine->setOutputFunc([&captured](keel::StringRef s) { captured.append(s); });

    // Session envOverlay variable is visible to system(), dos(), and unix().
    engine->eval("setenv('NK_SYS_ENV_TEST', 'val_777');");
#ifdef _WIN32
    const char *envCmd = "echo %NK_SYS_ENV_TEST%";
    const char *helloCmd = "echo nk_echo_check";
#else
    const char *envCmd = "echo \"$NK_SYS_ENV_TEST\"";
    const char *helloCmd = "echo nk_echo_check";
#endif

    // nargout == 2 without '-echo' stays silent.
    captured.clear();
    engine->eval(keel::format("[st_s, out_s] = system('{}');", envCmd));
    EXPECT_DOUBLE_EQ(engine->getVariable("st_s")->toScalar(), 0.0);
    EXPECT_TRUE(engine->getVariable("out_s")->toString().contains("val_777"));
    EXPECT_TRUE(captured.empty());

    // [st, ~] = system(...) also has nargout == 2 -> silent.
    captured.clear();
    engine->eval(keel::format("[st_t, ~] = system('{}');", helloCmd));
    EXPECT_DOUBLE_EQ(engine->getVariable("st_t")->toScalar(), 0.0);
    EXPECT_TRUE(captured.empty());

    // nargout == 2 with '-echo' echoes output.
    captured.clear();
    engine->eval(keel::format("[st_e, out_e] = system('{}', '-echo');", helloCmd));
    EXPECT_DOUBLE_EQ(engine->getVariable("st_e")->toScalar(), 0.0);
    EXPECT_TRUE(engine->getVariable("out_e")->toString().contains("nk_echo_check"));
    EXPECT_TRUE(captured.contains("nk_echo_check"));

    // nargout == 1 echoes output.
    captured.clear();
    engine->eval(keel::format("st_1 = system('{}');", helloCmd));
    EXPECT_DOUBLE_EQ(engine->getVariable("st_1")->toScalar(), 0.0);
    EXPECT_TRUE(captured.contains("nk_echo_check"));

    // dos and unix aliases share the exact same contract.
    captured.clear();
    engine->eval(keel::format("[st_d, out_d] = dos('{}');", envCmd));
    EXPECT_DOUBLE_EQ(engine->getVariable("st_d")->toScalar(), 0.0);
    EXPECT_TRUE(engine->getVariable("out_d")->toString().contains("val_777"));
    EXPECT_TRUE(captured.empty());

    captured.clear();
    engine->eval(keel::format("[st_u, out_u] = unix('{}');", envCmd));
    EXPECT_DOUBLE_EQ(engine->getVariable("st_u")->toScalar(), 0.0);
    EXPECT_TRUE(engine->getVariable("out_u")->toString().contains("val_777"));
    EXPECT_TRUE(captured.empty());

    // Invalid option throws numkit:system:unrecognizedOption.
    try {
        engine->eval(keel::format("system('{}', '-bogus');", helloCmd));
        FAIL() << "Expected numkit::Error for invalid system option";
    } catch (const numkit::Error &e) {
        EXPECT_EQ(e.identifier(), "numkit:system:unrecognizedOption");
    }

    // Empty command is a no-op with status 0.
    engine->eval("[st_empty, out_empty] = system('');");
    EXPECT_DOUBLE_EQ(engine->getVariable("st_empty")->toScalar(), 0.0);
    EXPECT_TRUE(engine->getVariable("out_empty")->toString().empty());

    // Multi-row char matrix must be rejected strictly.
    try {
        engine->eval("system(['a'; 'b']);");
        FAIL() << "Expected numkit::Error for 2-row char matrix command";
    } catch (const numkit::Error &e) {
        EXPECT_EQ(e.identifier(), "numkit:system:nargin");
    }
}

TEST_F(LangTest, InlineEvalAndEvalcReturnUnwindsCaller) {
    // 1. Top-level script: eval('return;') unwinds the enclosing script.
    engine->eval(
        "e_top = 1;\n"
        "eval('e_top = 10; return; e_top = 99;');\n"
        "e_top = e_top + 100;\n");
    EXPECT_DOUBLE_EQ(engine->getVariable("e_top")->toScalar(), 10.0);

    // 2. Nested eval('eval("return;")') unwinds all the way out of the script.
    engine->eval(
        "e_nest = 1;\n"
        "eval('e_nest = 5; eval(''e_nest = 7; return; e_nest = 8;''); e_nest = 9;');\n"
        "e_nest = 99;\n");
    EXPECT_DOUBLE_EQ(engine->getVariable("e_nest")->toScalar(), 7.0);

    // 3. Single-output function returns live output var assigned before eval('return;').
    engine->eval(
        "function y = f_eval_ret1()\n"
        "    y = 5;\n"
        "    eval('y = 15; return; y = 99;');\n"
        "    y = y + 100;\n"
        "end\n");
    EXPECT_DOUBLE_EQ(engine->eval("f_eval_ret1();").toScalar(), 15.0);

    // 4. Multi-output function returns all live output vars.
    engine->eval(
        "function [a, b] = f_eval_ret2()\n"
        "    a = 1; b = 2;\n"
        "    eval('a = 10; b = 20; return;');\n"
        "    a = 99; b = 99;\n"
        "end\n");
    engine->eval("[ea, eb] = f_eval_ret2();");
    EXPECT_DOUBLE_EQ(engine->getVariable("ea")->toScalar(), 10.0);
    EXPECT_DOUBLE_EQ(engine->getVariable("eb")->toScalar(), 20.0);

    // 5. T = evalc('return;') unwinds the enclosing function while keeping output var.
    engine->eval(
        "function y = f_evalc_ret()\n"
        "    y = 1;\n"
        "    T = evalc('y = 33; return; y = 99;');\n"
        "    y = y + 100;\n"
        "end\n");
    EXPECT_DOUBLE_EQ(engine->eval("f_evalc_ret();").toScalar(), 33.0);

    // 6. Capturing an output from eval/evalc that hits return; throws Too many output arguments.
    EXPECT_THROW(engine->eval("x = eval('return;');"), numkit::Error);
    EXPECT_THROW(engine->eval("[T, x] = evalc('return;');"), numkit::Error);
}

