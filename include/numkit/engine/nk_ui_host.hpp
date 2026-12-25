// include/numkit/engine/nk_ui_host.hpp
// Pure-keel UI host contract for .nk `use("ui")` (implemented by GuiKit native & NKIP worker hosts).
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/function_ref.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>

namespace numkit {

struct NkUiRect
{
    keel::f64 x = 0.0;
    keel::f64 y = 0.0;
    keel::f64 w = 0.0;
    keel::f64 h = 0.0;
};

struct NkUiBorder
{
    keel::f64 width = 0.0;
    keel::f64 radius = 0.0;
    bool set = false;
};

struct NkUiBoxOpts
{
    keel::f64 gap = -1.0;
    keel::f64 padding = -1.0;
    keel::f64 width = -1.0;
    keel::f64 height = -1.0;
    keel::f64 maxHeight = -1.0;
    NkUiBorder border{};
};

struct NkUiRunOpts
{
    keel::String title;
    keel::i32 width = 960;
    keel::i32 height = 640;
    keel::i32 maxFrames = 0; // 0 = run until window closed / StopApp
};

class NkUiCanvas
{
public:
    virtual ~NkUiCanvas() = default;
    virtual void fillRect(const NkUiRect &rect, keel::u32 rgba) = 0;
    virtual void fillRoundedRect(const NkUiRect &rect, keel::f64 radius, keel::u32 rgba) = 0;
    virtual void strokePolyline(const NkUiRect &rect, keel::ArrayRef<keel::f64> samples,
                                keel::i64 gridDivs, keel::f64 minY, keel::f64 maxY,
                                keel::u32 rgba, keel::f64 lineWidth) = 0;
    virtual void drawText(const NkUiRect &rect, keel::StringRef text, keel::u32 rgba,
                          keel::f64 fontSize, keel::StringRef align) = 0;
};

class NkUiHost
{
public:
    virtual ~NkUiHost() = default;

    virtual void run(const NkUiRunOpts &opts, keel::FunctionRef<void()> viewPass) = 0;
    virtual void wake() noexcept = 0;
    virtual void toast(keel::StringRef message, keel::StringRef variant) = 0;

    virtual void card(keel::u64 siteId, const NkUiBoxOpts &opts, keel::FunctionRef<void()> body) = 0;
    virtual void row(keel::u64 siteId, const NkUiBoxOpts &opts, keel::FunctionRef<void()> body) = 0;
    virtual void column(keel::u64 siteId, const NkUiBoxOpts &opts, keel::FunctionRef<void()> body) = 0;
    virtual void splitView(keel::u64 siteId, keel::f64 ratio, bool vertical, keel::FunctionRef<void()> body) = 0;
    virtual void tabBar(keel::u64 siteId, keel::FunctionRef<void()> body) = 0;
    virtual void tab(keel::u64 siteId, keel::StringRef title, keel::FunctionRef<void()> body) = 0;
    virtual void modal(keel::u64 siteId, keel::StringRef title,
                       keel::FunctionRef<void()> onClose, keel::FunctionRef<void()> body) = 0;
    virtual void scrollArea(keel::u64 siteId, const NkUiBoxOpts &opts, keel::FunctionRef<void()> body) = 0;

    virtual void heading(keel::u64 siteId, keel::StringRef text, keel::i64 level) = 0;
    virtual void label(keel::u64 siteId, keel::StringRef text) = 0;
    [[nodiscard]] virtual bool button(keel::u64 siteId, keel::StringRef label,
                                      keel::StringRef icon, keel::StringRef variant) = 0;
    [[nodiscard]] virtual bool slider(keel::u64 siteId, keel::f64 &ioVal,
                                      keel::f64 minVal, keel::f64 maxVal, keel::StringRef format) = 0;
    [[nodiscard]] virtual bool stepSlider(keel::u64 siteId, keel::f64 &ioVal,
                                          keel::f64 minVal, keel::f64 maxVal,
                                          keel::f64 step, keel::StringRef format) = 0;
    [[nodiscard]] virtual bool toggleSwitch(keel::u64 siteId, bool &ioVal, keel::StringRef label) = 0;
    [[nodiscard]] virtual bool checkbox(keel::u64 siteId, bool &ioVal, keel::StringRef label) = 0;
    [[nodiscard]] virtual bool inputField(keel::u64 siteId, keel::String &ioVal,
                                          keel::StringRef placeholder) = 0;
    [[nodiscard]] virtual bool select(keel::u64 siteId, keel::i64 &ioIndex1,
                                      keel::ArrayRef<keel::String> items,
                                      keel::StringRef placeholder) = 0;
    virtual void canvasWidget(keel::u64 siteId, keel::f64 width, keel::f64 height,
                              keel::FunctionRef<void(NkUiCanvas &, const NkUiRect &)> draw) = 0;
};

void setNkUiHost(Engine &engine, NkUiHost *host) noexcept;
[[nodiscard]] NkUiHost *nkUiHost(const Engine &engine) noexcept;

} // namespace numkit
