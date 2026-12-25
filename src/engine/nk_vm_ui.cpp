// src/engine/nk_vm_ui.cpp
// Bridge between .nk `use("ui")` bytecode calls and numkit::NkUiHost (native GuiKit or NKIP worker).
#include "engine/nk_vm.hpp"
#include "engine/engine_impl.hpp"
#include <numkit/engine/nk_ui_host.hpp>
#include <numkit/value/error.hpp>

#include <keel/format.h>
#include <keel/hash.h>

namespace numkit {

void setNkUiHost(Engine &engine, NkUiHost *host) noexcept
{
    engineImpl(engine).nkUiHost = host;
}

NkUiHost *nkUiHost(const Engine &engine) noexcept
{
    return engineImpl(engine).nkUiHost;
}

namespace {

struct NkUiCanvasPayload final : NkBasePayload
{
    NkUiCanvas *canvas = nullptr;
    NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::UiCanvas; }
    keel::Arc<NativePayload> clone(keel::Allocator *) const override
    {
        auto cp = keel::make_arc<NkUiCanvasPayload>();
        cp->canvas = canvas;
        return cp;
    }
    keel::StringRef concreteClassName() const noexcept override { return "ui.Canvas"; }
};

struct NkUiRectPayload final : NkBasePayload
{
    NkUiRect rect{};
    NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::Struct; }
    keel::Arc<NativePayload> clone(keel::Allocator *) const override
    {
        auto cp = keel::make_arc<NkUiRectPayload>();
        cp->rect = rect;
        return cp;
    }
    keel::StringRef concreteClassName() const noexcept override { return "ui.Rect"; }
};

Value makeUiRectValue(const NkUiRect &r)
{
    auto fnames = keel::make_arc<keel::Array<keel::String>>();
    fnames->push_back(keel::String::from("x"));
    fnames->push_back(keel::String::from("y"));
    fnames->push_back(keel::String::from("w"));
    fnames->push_back(keel::String::from("h"));
    fnames->push_back(keel::String::from("width"));
    fnames->push_back(keel::String::from("height"));
    keel::Array<Value> vals;
    vals.push_back(Value::scalar(r.x));
    vals.push_back(Value::scalar(r.y));
    vals.push_back(Value::scalar(r.w));
    vals.push_back(Value::scalar(r.h));
    vals.push_back(Value::scalar(r.w));
    vals.push_back(Value::scalar(r.h));
    return makeNkStruct(kNkTypeInvalid, "ui.Rect", keel::move(fnames), keel::move(vals));
}

Value makeUiCanvasValue(keel::Arc<NkUiCanvasPayload> payload)
{
    auto st = keel::make_arc<ObjectState>();
    st->className = keel::String::from("__nk_ui_canvas");
    st->native = keel::move(payload);
    return objects::create("__nk_ui_canvas", keel::move(st), true);
}

keel::String extractOptName(const Value &v)
{
    if (const auto *bp = nkTryPayload(v); bp && bp->nkTag() == NkPayloadTag::Enum)
        return static_cast<const NkEnumPayload *>(bp)->variantName.clone();
    return v.toString();
}

NkUiRect extractRect(const Value &v)
{
    NkUiRect r{};
    if (const auto *bp = nkTryPayload(v); bp && bp->nkTag() == NkPayloadTag::Struct) {
        const auto *sp = static_cast<const NkStructPayload *>(bp);
        if (sp->findFieldIndex("x") >= 0) r.x = nkReadF64(sp->getField("x"));
        if (sp->findFieldIndex("y") >= 0) r.y = nkReadF64(sp->getField("y"));
        if (sp->findFieldIndex("w") >= 0) r.w = nkReadF64(sp->getField("w"));
        else if (sp->findFieldIndex("width") >= 0) r.w = nkReadF64(sp->getField("width"));
        if (sp->findFieldIndex("h") >= 0) r.h = nkReadF64(sp->getField("h"));
        else if (sp->findFieldIndex("height") >= 0) r.h = nkReadF64(sp->getField("height"));
    }
    return r;
}

NkUiBoxOpts parseBoxOpts(keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames)
{
    NkUiBoxOpts opts{};
    for (keel::usize i = 0u; i < args.size(); ++i) {
        const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
        if (nm == "gap") opts.gap = nkReadF64(args[i]);
        else if (nm == "padding") opts.padding = nkReadF64(args[i]);
        else if (nm == "width") opts.width = nkReadF64(args[i]);
        else if (nm == "height") opts.height = nkReadF64(args[i]);
        else if (nm == "maxHeight") opts.maxHeight = nkReadF64(args[i]);
        else if (nm == "border") {
            if (const auto *bp = nkTryPayload(args[i]); bp && bp->nkTag() == NkPayloadTag::Struct) {
                const auto *sp = static_cast<const NkStructPayload *>(bp);
                opts.border.set = true;
                if (sp->findFieldIndex("width") >= 0) opts.border.width = nkReadF64(sp->getField("width"));
                if (sp->findFieldIndex("radius") >= 0) opts.border.radius = nkReadF64(sp->getField("radius"));
            }
        }
    }
    return opts;
}

keel::u32 parseColorRgba(const Value &v)
{
    return keel::as<keel::u32>(nkReadU64(v));
}

Value castScalarLike(const Value &orig, keel::f64 nv)
{
    switch (orig.type()) {
    case ValueType::SINGLE: return Value::singleScalar(keel::as<keel::f32>(nv));
    case ValueType::INT8:   return Value::intScalar(keel::as<keel::i8>(nv));
    case ValueType::INT16:  return Value::intScalar(keel::as<keel::i16>(nv));
    case ValueType::INT32:  return Value::intScalar(keel::as<keel::i32>(nv));
    case ValueType::INT64:  return Value::intScalar(keel::as<keel::i64>(nv));
    case ValueType::UINT8:  return Value::intScalar(keel::as<keel::u8>(nv));
    case ValueType::UINT16: return Value::intScalar(keel::as<keel::u16>(nv));
    case ValueType::UINT32: return Value::intScalar(keel::as<keel::u32>(nv));
    case ValueType::UINT64: return Value::intScalar(keel::as<keel::u64>(nv));
    default:                return Value::scalar(nv);
    }
}

keel::usize findTrailingCallbackIdx(keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames) noexcept
{
    if (args.empty()) return keel::npos;
    const keel::usize last = args.size() - 1u;
    const keel::StringRef nm = (last < argNames.size()) ? argNames[last].as_ref() : keel::StringRef{};
    if (!nm.empty()) return keel::npos;
    if (const auto *bp = nkTryPayload(args[last]); bp && bp->nkTag() == NkPayloadTag::Closure)
        return last;
    if (args[last].isFuncHandle()) return last;
    return keel::npos;
}

keel::String makeSiteString(keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                            keel::StringRef optName, keel::usize posIdx)
{
    keel::usize pos = 0u;
    for (keel::usize i = 0u; i < args.size(); ++i) {
        const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
        if (nm == optName) return extractOptName(args[i]);
        if (nm.empty()) {
            if (pos == posIdx) return extractOptName(args[i]);
            ++pos;
        }
    }
    return {};
}

} // namespace

void NkVm::resetUiFrameCounters() noexcept
{
    uiSiteCounters_.clear();
}

keel::Array<Value> NkVm::callUiCanvasMethod(Value &self, keel::StringRef method,
                                            keel::ArrayRef<Value> args,
                                            keel::ArrayRef<keel::String> argNames)
{
    const auto *cp = static_cast<const NkUiCanvasPayload *>(nkTryPayload(self));
    if (!cp || !cp->canvas)
        throw Error("ui.Canvas handle expired outside its draw callback scope",
                    0, 0, "", "", "nk:expired_ui_canvas");
    NkUiCanvas &c = *cp->canvas;
    if (method == "fillRect" && !args.empty()) {
        const NkUiRect r = extractRect(args[0]);
        keel::u32 rgba = 0xFFFFFFFFu;
        for (keel::usize i = 1u; i < args.size(); ++i) {
            const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
            if (nm == "color" || nm.empty()) rgba = parseColorRgba(args[i]);
        }
        c.fillRect(r, rgba);
        return {};
    }
    if (method == "fillRoundedRect" && !args.empty()) {
        const NkUiRect r = extractRect(args[0]);
        keel::f64 radius = 4.0;
        keel::u32 rgba = 0x111827FFu;
        keel::usize pos = 0u;
        for (keel::usize i = 1u; i < args.size(); ++i) {
            const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
            if (nm == "radius") radius = nkReadF64(args[i]);
            else if (nm == "color") rgba = parseColorRgba(args[i]);
            else if (nm.empty()) {
                if (pos == 0u) radius = nkReadF64(args[i]);
                else if (pos == 1u) rgba = parseColorRgba(args[i]);
                ++pos;
            }
        }
        c.fillRoundedRect(r, radius, rgba);
        return {};
    }
    if (method == "strokePolyline" && args.size() >= 2u) {
        const NkUiRect r = extractRect(args[0]);
        const Value &data = args[1];
        keel::i64 gridDivs = 0;
        keel::f64 minY = -1.0;
        keel::f64 maxY = 1.0;
        keel::u32 rgba = 0x38BDF8FFu;
        keel::f64 lineWidth = 1.5;
        keel::usize pos = 0u;
        for (keel::usize i = 2u; i < args.size(); ++i) {
            const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
            if (nm == "gridDivs") gridDivs = nkReadI64(args[i]);
            else if (nm == "minY") minY = nkReadF64(args[i]);
            else if (nm == "maxY") maxY = nkReadF64(args[i]);
            else if (nm == "color") rgba = parseColorRgba(args[i]);
            else if (nm == "lineWidth") lineWidth = nkReadF64(args[i]);
            else if (nm.empty()) {
                if (pos == 0u) gridDivs = nkReadI64(args[i]);
                else if (pos == 1u) minY = nkReadF64(args[i]);
                else if (pos == 2u) maxY = nkReadF64(args[i]);
                else if (pos == 3u) rgba = parseColorRgba(args[i]);
                else if (pos == 4u) lineWidth = nkReadF64(args[i]);
                ++pos;
            }
        }
        // Zero-copy DataBuffer pass-through for dense DOUBLE buffers (§13.1)
        if (data.type() == ValueType::DOUBLE && !data.isObject() && data.rawData() != nullptr) {
            c.strokePolyline(r, keel::ArrayRef<keel::f64>(data.data<keel::f64>(), data.numel()),
                             gridDivs, minY, maxY, rgba, lineWidth);
        } else {
            const keel::usize n = data.numel();
            keel::Array<keel::f64> tmp;
            tmp.reserve(n);
            for (keel::usize k = 0u; k < n; ++k) tmp.push_back(nkReadF64(nkGetElem(data, k)));
            c.strokePolyline(r, tmp.as_ref(), gridDivs, minY, maxY, rgba, lineWidth);
        }
        return {};
    }
    if (method == "drawText" && args.size() >= 2u) {
        const NkUiRect r = extractRect(args[0]);
        const keel::String text = args[1].toString();
        keel::u32 rgba = 0xE5E7EBFFu;
        keel::f64 fontSize = 13.0;
        keel::String align = keel::String::from("left");
        for (keel::usize i = 2u; i < args.size(); ++i) {
            const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
            if (nm == "color") rgba = parseColorRgba(args[i]);
            else if (nm == "fontSize") fontSize = nkReadF64(args[i]);
            else if (nm == "align") align = extractOptName(args[i]);
        }
        c.drawText(r, text.as_ref(), rgba, fontSize, align.as_ref());
        return {};
    }
    throw Error(keel::format("Unknown ui.Canvas method '{}'", method), 0, 0, "", "", "nk:unknown_method");
}

keel::Array<Value> NkVm::callUiStdMod(keel::StringRef fnName, keel::ArrayRef<Value> args,
                                      keel::ArrayRef<keel::String> argNames, keel::u32 /*nRequested*/)
{
    keel::Array<Value> out;
    auto ret1 = [&](Value v) { out.push_back(keel::move(v)); return keel::move(out); };
    NkUiHost *host = eng_.nkUiHost;
    if (!host)
        throw Error("UI host is not available in headless bare Engine", 0, 0, "", "", "nk:ui_unavailable");

    // Deterministic per-call-site ID mixed with per-frame hit count (unique across loop iterations)
    keel::u64 rawSite = 0x12345678ULL;
    if (!frames_.empty() && frames_.back().chunk) {
        const NkFrame &fr = frames_.back();
        rawSite = keel::hash_combine(keel::as<keel::u64>(fr.chunk->id), keel::as<keel::u64>(fr.pc));
    }
    keel::u32 hitIdx = 0u;
    if (keel::u32 *cnt = uiSiteCounters_.get(rawSite)) { hitIdx = *cnt; ++(*cnt); }
    else uiSiteCounters_.put(rawSite, 1u);
    const keel::u64 siteId = keel::hash_combine(rawSite, keel::as<keel::u64>(hitIdx));

    if (fnName == "wake") { host->wake(); return out; }
    if (fnName == "toast" && !args.empty()) {
        const keel::String msg = args[0].toString();
        const keel::String var = makeSiteString(args, argNames, "variant", 1u);
        host->toast(msg.as_ref(), var.empty() ? keel::StringRef("Info") : var.as_ref());
        return out;
    }
    if (fnName == "run" && !args.empty()) {
        NkUiRunOpts ro;
        ro.title = keel::String::from("NumKit App");
        for (keel::usize i = 1u; i < args.size(); ++i) {
            const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
            if (nm == "title") ro.title = args[i].toString();
            else if (nm == "width") ro.width = keel::as<keel::i32>(nkReadI64(args[i]));
            else if (nm == "height") ro.height = keel::as<keel::i32>(nkReadI64(args[i]));
            else if (nm == "maxFrames") ro.maxFrames = keel::as<keel::i32>(nkReadI64(args[i]));
        }
        const Value appArg = args[0];
        const Value appVal = readBorrow(appArg);
        if (const auto *bp = nkTryPayload(appVal); bp && bp->nkTag() == NkPayloadTag::Struct && prog_) {
            const auto *sp = static_cast<const NkStructPayload *>(bp);
            const keel::u64 mkey = (keel::as<keel::u64>(sp->typeId) << 32)
                | (keel::fnv1a64_chars("view", 4u) & 0xFFFFFFFFULL);
            const keel::u32 *viewCid = prog_->methodChunks.get(mkey);
            if (!viewCid)
                throw Error("Struct passed to ui.run has no 'view(self: ref)' method", 0, 0, "", "", "nk:unknown_method");
            const keel::u32 vcid = *viewCid;
            const NkCompiledProgram *activeProg = prog_;
            host->run(ro, [&]() {
                resetUiFrameCounters();
                Value passArgs[1] = {appArg};
                keel::discard(invokeChunkSync(*activeProg, vcid, keel::ArrayRef<Value>(passArgs, 1u), 1u));
            });
            return out;
        }
        host->run(ro, [&]() {
            resetUiFrameCounters();
            keel::discard(invokeValueSync(appArg, {}, 1u));
        });
        return out;
    }

    auto runBody = [&](keel::usize cbIdx) {
        if (cbIdx != keel::npos) keel::discard(invokeValueSync(args[cbIdx], {}, 1u));
    };

    if (fnName == "Card" || fnName == "Row" || fnName == "Column" || fnName == "ScrollArea") {
        const keel::usize cbIdx = findTrailingCallbackIdx(args, argNames);
        const keel::ArrayRef<Value> optArgs(args.data(), cbIdx == keel::npos ? args.size() : cbIdx);
        const keel::ArrayRef<keel::String> optNames(argNames.data(), keel::min(argNames.size(), optArgs.size()));
        const NkUiBoxOpts bo = parseBoxOpts(optArgs, optNames);
        if (fnName == "Card") host->card(siteId, bo, [&]() { runBody(cbIdx); });
        else if (fnName == "Row") host->row(siteId, bo, [&]() { runBody(cbIdx); });
        else if (fnName == "Column") host->column(siteId, bo, [&]() { runBody(cbIdx); });
        else host->scrollArea(siteId, bo, [&]() { runBody(cbIdx); });
        return out;
    }
    if (fnName == "SplitView") {
        const keel::usize cbIdx = findTrailingCallbackIdx(args, argNames);
        keel::f64 ratio = 0.5;
        bool vertical = false;
        for (keel::usize i = 0u; i < args.size() && i != cbIdx; ++i) {
            const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
            if (nm == "ratio") ratio = nkReadF64(args[i]);
            else if (nm == "vertical") vertical = args[i].toBool();
        }
        host->splitView(siteId, ratio, vertical, [&]() { runBody(cbIdx); });
        return out;
    }
    if (fnName == "TabBar") {
        const keel::usize cbIdx = findTrailingCallbackIdx(args, argNames);
        host->tabBar(siteId, [&]() { runBody(cbIdx); });
        return out;
    }
    if (fnName == "Tab") {
        const keel::usize cbIdx = findTrailingCallbackIdx(args, argNames);
        const keel::String title = makeSiteString(args, argNames, "title", 0u);
        host->tab(siteId, title.as_ref(), [&]() { runBody(cbIdx); });
        return out;
    }
    if (fnName == "Modal") {
        const keel::usize cbIdx = findTrailingCallbackIdx(args, argNames);
        const keel::String title = makeSiteString(args, argNames, "title", 0u);
        keel::usize onCloseIdx = keel::npos;
        for (keel::usize i = 0u; i < args.size() && i != cbIdx; ++i) {
            if (i < argNames.size() && argNames[i] == "onClose") onCloseIdx = i;
        }
        host->modal(siteId, title.as_ref(),
                    [&]() { if (onCloseIdx != keel::npos) keel::discard(invokeValueSync(args[onCloseIdx], {}, 1u)); },
                    [&]() { runBody(cbIdx); });
        return out;
    }
    if (fnName == "Heading" && !args.empty()) {
        keel::i64 level = 3;
        for (keel::usize i = 1u; i < args.size(); ++i)
            if (i < argNames.size() && argNames[i] == "level") level = nkReadI64(args[i]);
        host->heading(siteId, args[0].toString().as_ref(), level);
        return out;
    }
    if (fnName == "Label" && !args.empty()) {
        host->label(siteId, args[0].toString().as_ref());
        return out;
    }
    if (fnName == "Button" && !args.empty()) {
        const keel::String lbl = args[0].toString();
        const keel::String icon = makeSiteString(args, argNames, "icon", 1u);
        const keel::String var = makeSiteString(args, argNames, "variant", 2u);
        return ret1(Value::logicalScalar(host->button(siteId, lbl.as_ref(), icon.as_ref(), var.as_ref())));
    }
    if ((fnName == "Slider" || fnName == "StepSlider") && args.size() >= 3u) {
        Value refVal = args[0];
        const Value orig = readBorrow(refVal);
        keel::f64 cur = nkReadF64(orig);
        const keel::f64 mn = nkReadF64(args[1]);
        const keel::f64 mx = nkReadF64(args[2]);
        keel::f64 step = 1.0;
        keel::String fmt;
        for (keel::usize i = 3u; i < args.size(); ++i) {
            const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
            if (nm == "format") fmt = args[i].toString();
            else if (nm == "step") step = nkReadF64(args[i]);
            else if (nm.empty()) {
                if (fnName == "StepSlider" && i == 3u) step = nkReadF64(args[i]);
                else fmt = args[i].toString();
            }
        }
        const bool ch = (fnName == "Slider")
            ? host->slider(siteId, cur, mn, mx, fmt.as_ref())
            : host->stepSlider(siteId, cur, mn, mx, step, fmt.as_ref());
        if (ch) writeBorrow(refVal, castScalarLike(orig, cur));
        return ret1(Value::logicalScalar(ch));
    }
    if ((fnName == "Switch" || fnName == "Checkbox") && !args.empty()) {
        Value refVal = args[0];
        bool cur = readBorrow(refVal).toBool();
        const keel::String lbl = makeSiteString(args, argNames, "label", 1u);
        const bool ch = (fnName == "Switch")
            ? host->toggleSwitch(siteId, cur, lbl.as_ref())
            : host->checkbox(siteId, cur, lbl.as_ref());
        if (ch) writeBorrow(refVal, Value::logicalScalar(cur));
        return ret1(Value::logicalScalar(ch));
    }
    if (fnName == "InputField" && !args.empty()) {
        Value refVal = args[0];
        keel::String cur = readBorrow(refVal).toString();
        const keel::String ph = makeSiteString(args, argNames, "placeholder", 1u);
        const bool ch = host->inputField(siteId, cur, ph.as_ref());
        if (ch) writeBorrow(refVal, nkMakeStr(cur.as_ref()));
        return ret1(Value::logicalScalar(ch));
    }
    if (fnName == "Select" && args.size() >= 2u) {
        Value refVal = args[0];
        const Value orig = readBorrow(refVal);
        keel::Array<keel::String> items;
        if (const auto *lp = nkTryPayload(args[1]); lp && lp->nkTag() == NkPayloadTag::List) {
            const auto *sl = static_cast<const NkListPayload *>(lp);
            if (sl->storage) for (const auto &it : sl->storage->items) items.push_back(it.toString());
        } else {
            for (keel::usize k = 0u; k < args[1].numel(); ++k) items.push_back(nkGetElem(args[1], k).toString());
        }
        const keel::String ph = makeSiteString(args, argNames, "placeholder", 2u);
        keel::i64 idx1 = 1;
        if (orig.isText() && !orig.isNkMatrix()) {
            const keel::String os = orig.toString();
            for (keel::usize k = 0u; k < items.size(); ++k) if (items[k] == os) idx1 = keel::as<keel::i64>(k + 1u);
        } else {
            idx1 = nkReadI64(orig);
        }
        const bool ch = host->select(siteId, idx1, items.as_ref(), ph.as_ref());
        if (ch) {
            if (orig.isText() && !orig.isNkMatrix() && idx1 >= 1 && keel::as<keel::usize>(idx1) <= items.size())
                writeBorrow(refVal, nkMakeStr(items[keel::as<keel::usize>(idx1 - 1)].as_ref()));
            else
                writeBorrow(refVal, castScalarLike(orig, keel::as<keel::f64>(idx1)));
        }
        return ret1(Value::logicalScalar(ch));
    }
    if (fnName == "CanvasWidget") {
        keel::f64 width = -1.0;
        keel::f64 height = 180.0;
        keel::usize drawIdx = keel::npos;
        for (keel::usize i = 0u; i < args.size(); ++i) {
            const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
            if (nm == "width") width = nkReadF64(args[i]);
            else if (nm == "height") height = nkReadF64(args[i]);
            else if (nm == "draw") drawIdx = i;
            else if (nm.empty()) {
                if (const auto *bp = nkTryPayload(args[i]); bp && bp->nkTag() == NkPayloadTag::Closure) drawIdx = i;
                else if (args[i].isFuncHandle()) drawIdx = i;
            }
        }
        host->canvasWidget(siteId, width, height, [&](NkUiCanvas &canvas, const NkUiRect &rect) {
            if (drawIdx == keel::npos) return;
            auto payload = keel::make_arc<NkUiCanvasPayload>();
            payload->canvas = &canvas;
            struct CanvasPoisonGuard {
                keel::Arc<NkUiCanvasPayload> p;
                ~CanvasPoisonGuard() noexcept { if (p) p->canvas = nullptr; }
            } guard{payload};
            Value cbArgs[2] = {makeUiCanvasValue(payload), makeUiRectValue(rect)};
            keel::discard(invokeValueSync(args[drawIdx], keel::ArrayRef<Value>(cbArgs, 2u), 1u));
        });
        return out;
    }
    throw Error(keel::format("Unknown ui function '{}'", fnName), 0, 0, "", "", "nk:unknown_member");
}

} // namespace numkit
