// tests/cpp_api_test.cpp
// Pure L1 direct C++20 API tests for <numkit/engine/engine.hpp> (zero m_lang / nk_lang).

#include <gtest/gtest.h>
#include <keel/core.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/lang_backend.hpp>
#include <numkit/engine/reactive_session.hpp>

using namespace numkit;

namespace {

class MockBackend final : public ILanguageBackend
{
public:
    keel::StringRef langId() const noexcept override { return "mock"; }
    bool handlesExtension(keel::StringRef ext) const noexcept override { return ext == ".mock"; }
    Value eval(keel::StringRef code, Environment *, bool) override
    {
        return Value::fromString(code);
    }
    BackendEvalResult evalSafe(keel::StringRef code) override
    {
        BackendEvalResult r;
        r.value = Value::fromString(code);
        return r;
    }
};

} // namespace

TEST(NumkitEngineHostTest, WorkspaceAndHostServices)
{
    Engine engine;
    engine.setVariable("x", Value::scalar(42.0));
    ASSERT_NE(engine.getVariable("x"), nullptr);
    EXPECT_DOUBLE_EQ(engine.getVariable("x")->toScalar(), 42.0);
    EXPECT_TRUE(engine.removeVariable("x"));
    EXPECT_EQ(engine.getVariable("x"), nullptr);

    DisplayFormat fmt;
    fmt.style = NumericDisplayStyle::Long;
    fmt.spacing = DisplayLineSpacing::Compact;
    engine.setDisplayFormat(fmt);
    EXPECT_EQ(engine.displayFormat().style, NumericDisplayStyle::Long);
    EXPECT_EQ(engine.displayFormat().spacing, DisplayLineSpacing::Compact);

    bool cleared = false;
    engine.setClearScreenFunc([&cleared]() { cleared = true; });
    engine.clearScreen();
    EXPECT_TRUE(cleared);

    engine.addPath("/tmp/mock_dir");
    EXPECT_EQ(engine.path().size(), 1u);
    engine.rmPath("/tmp/mock_dir");
    EXPECT_TRUE(engine.path().empty());
}

TEST(NumkitEngineHostTest, LanguageBackendRegistrationAndDispatch)
{
    Engine engine;
    EXPECT_EQ(engine.defaultLanguageBackend(), nullptr);
    engine.registerLanguageBackend(keel::make_unique<MockBackend>());
    ASSERT_NE(engine.findLanguageBackend("mock"), nullptr);
    ASSERT_NE(engine.findLanguageByExtension(".mock"), nullptr);
    EXPECT_EQ(engine.findLanguageByExtension(".other"), nullptr);

    const Value res = engine.eval("hello");
    EXPECT_EQ(res.toString(), "hello");
    const auto safe = engine.evalSafe("world");
    EXPECT_TRUE(safe.ok);
    EXPECT_EQ(safe.value.toString(), "world");
}
