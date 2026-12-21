// src/lang/session_timer.cpp
//
// Engine-coupled session timing & pause builtins (`pause`, `tic`, `toc`).

#include <keel/core.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <keel/time.h>
#include <numkit/engine/engine.hpp>
#include <numkit/value/argcheck.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/value.hpp>
#include "engine/engine_impl.hpp"
#include "engine/session_context.hpp"
#include "lang/lang_internal.hpp"

namespace numkit::lang {

namespace {

void builtin_pause(keel::ArrayRef<Value> args, keel::usize nargout,
                   keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 0u, 1u, "pause");
    auto &eng = coreEngine(ctx);
    const bool wasEnabled = eng.pauseEnabled();
    if (!args.empty() && args[0].isText()) {
        const keel::StringRef prev = wasEnabled ? "on" : "off";
        keel::String mode = args[0].toString();
        mode.to_ascii_lower_in_place();
        if (mode == "off") {
            eng.setPauseEnabled(false);
        } else if (mode == "on") {
            eng.setPauseEnabled(true);
        }
        if (nargout > 0u || mode == "query") {
            outs[0] = Value::fromString(prev, ctx.engine->allocator());
        } else {
            outs[0] = Value();
        }
        return;
    }
    const keel::f64 s = args.empty() ? 0.0 : args[0].toScalar();
    auto *sess = engineImpl(eng).session.get();
    sess->checkCancelledNow();
    if (wasEnabled) {
        eng.notifyDrawnow(sys::DrawnowMode::Full, true);
    }
    if (wasEnabled && s > 0.0) {
        if (keel::is_inf(s)) {
            for (;;) {
                sess->checkCancelledNow();
                eng.notifyIdleSlice();
                keel::sleep_ms(10u);
            }
        }
        const keel::u64 startNs = keel::monotonic_ns();
        const keel::f64 clampedSec = keel::min(s, 3.1536e9); // 100 years max safe u64
        const keel::u64 targetNs = startNs + keel::as<keel::u64>(clampedSec * 1e9);
        for (;;) {
            sess->checkCancelledNow();
            eng.notifyIdleSlice();
            const keel::u64 nowNs = keel::monotonic_ns();
            if (nowNs >= targetNs) {
                break;
            }
            const keel::u64 remNs = targetNs - nowNs;
            const keel::u64 stepNs = keel::min<keel::u64>(remNs, 10000000ULL); // 10 ms slice
            keel::sleep_ns(stepNs);
        }
    }
    outs[0] = Value();
}

void builtin_tic(keel::ArrayRef<Value> args, keel::usize nargout,
                 keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 0u, 0u, "tic");
    argcheck::checkNargout(nargout, 1u, "tic");
    const keel::u64 rawNs = keel::monotonic_ns();
    const keel::u64 nowNs = (rawNs == 0ULL) ? 1ULL : rawNs;
    if (nargout > 0u) {
        Value tok = Value::matrix(1u, 1u, ValueType::UINT64, ctx.engine->allocator());
        tok.dataMut<keel::u64>()[0] = nowNs;
        outs[0] = keel::move(tok);
    } else {
        engineImpl(coreEngine(ctx)).session->setTicTimer(nowNs);
        outs[0] = Value();
    }
}

void builtin_toc(keel::ArrayRef<Value> args, keel::usize nargout,
                 keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 0u, 1u, "toc");
    argcheck::checkNargout(nargout, 1u, "toc");
    const keel::u64 rawNs = keel::monotonic_ns();
    const keel::u64 nowNs = (rawNs == 0ULL) ? 1ULL : rawNs;
    keel::u64 startNs = 0ULL;
    if (!args.empty()) {
        if (args[0].type() != ValueType::UINT64 || !args[0].isScalar()) {
            throw numkit::Error("toc: input must be a scalar uint64 timer value returned by tic",
                                0, 0, "toc", "", "numkit:toc:badTimer");
        }
        startNs = args[0].data<keel::u64>()[0];
    } else if (engineImpl(coreEngine(ctx)).session->ticWasCalled()) {
        startNs = engineImpl(coreEngine(ctx)).session->ticTimer();
    } else {
        throw numkit::Error("toc: You must call 'tic' before calling 'toc'.",
                            0, 0, "toc", "", "numkit:toc:noTic");
    }
    const keel::f64 elapsed = (nowNs >= startNs) ? keel::as<keel::f64>(nowNs - startNs) * 1e-9 : 0.0;
    if (nargout > 0u) {
        outs[0] = Value::scalar(elapsed, ctx.engine->allocator());
    } else {
        coreEngine(ctx).outputText(keel::format("Elapsed time is {} seconds.\n", elapsed));
        outs[0] = Value();
    }
}

} // namespace

void registerSessionTimerBuiltins(Engine &engine)
{
    engine.registerFunction("pause", &builtin_pause);
    engine.registerFunction("tic",   &builtin_tic);
    engine.registerFunction("toc",   &builtin_toc);
}

} // namespace numkit::lang
