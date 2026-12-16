#include <keel/ref.h>
#include <keel/math.h>
#include <gtest/gtest.h>
#include "lang/lang.hpp"
#include <numkit/engine/engine.hpp>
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

