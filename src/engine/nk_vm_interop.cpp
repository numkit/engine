// src/engine/nk_vm_interop.cpp
// Standard module bridges (io, dsp, signal, linalg, ode, optim, plot), .nk <-> .m interop,
// broadcast `.(` calls, callback poisoning guard, and public evalNk* API entry points.
#include "engine/nk_vm.hpp"
#include "engine/nk_vm_task.hpp"
#include "compiler/nk_compile.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/session_context.hpp"
#include <numkit/engine/nk_resolver.hpp>
#include <numkit/engine/nk_runtime.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/struct_ops.hpp>

#include <keel/format.h>
#include <keel/fs.h>
#include <keel/math.h>

namespace numkit {

namespace {

inline constexpr keel::i64 kMaxExactF64Int = 9007199254740992LL;

bool hasNkExt(keel::StringRef path) noexcept
{
    if (path.size() < 3u) return false;
    const keel::StringRef tail = path.substr(path.size() - 3u);
    return tail[0] == '.'
        && (tail[1] == 'n' || tail[1] == 'N')
        && (tail[2] == 'k' || tail[2] == 'K');
}

struct PoisonableCb
{
    keel::String name;
    keel::Arc<bool> alive;
};

PoisonableCb registerPoisonableCallback(EngineImpl &eng, NkVm &vm, const Value &fnVal)
{
    static keel::Atomic<keel::u64> gSeq{0ULL};
    const keel::String nm = keel::format("__nk_cb_{}", gSeq.fetch_add(1ULL, keel::MemoryOrder::Relaxed) + 1ULL);
    auto alive = keel::make_arc<bool>(true);
    auto fnCopy = fnVal;
    {
        keel::LockGuard<keel::Mutex> lk(nkGlobalCallbackMutex());
        eng.funcs->registerDynamicFunction(nm.as_ref(),
            [&vm, fnCopy, alive](keel::ArrayRef<Value> cArgs, keel::usize nout,
                                 keel::MutArrayRef<Value> outs, CallContext &) {
                if (!alive || !*alive) {
                    throw Error("Callback handle escaped its synchronous C++ solver scope",
                                0, 0, "", "", "nk:expired_callback_handle");
                }
                keel::Array<Value> nkArgs;
                nkArgs.reserve(cArgs.size());
                for (const auto &a : cArgs) nkArgs.push_back(a);
                auto res = vm.invokeValueSync(fnCopy, nkArgs.as_ref(),
                                              keel::as<keel::u32>(keel::max<keel::usize>(1u, nout)));
                for (keel::usize i = 0u; i < keel::min(nout, res.size()); ++i) outs[i] = res[i];
            });
    }
    vm.registerTempCallbackName(nm.clone());
    return PoisonableCb{nm.clone(), keel::move(alive)};
}

} // namespace

bool isNkFilePath(keel::StringRef path) noexcept
{
    return hasNkExt(path);
}

Value NkVm::marshalNkToM(const Value &v)
{
    if (v.isNone())
        throw Error("Cannot pass 'none' across boundary to .m function", 0, 0, "", "", "nk:unexpected_none");
    if (v.type() == ValueType::INT64 && !v.isNkMatrix()) {
        const keel::i64 iv = nkReadI64(v);
        if (iv >= -kMaxExactF64Int && iv <= kMaxExactF64Int)
            return Value::scalar(keel::as<keel::f64>(iv));
        return v;
    }
    if (const auto *bp = nkTryPayload(v)) {
        if (bp->nkTag() == NkPayloadTag::Range) {
            const auto *rp = static_cast<const NkRangePayload *>(bp);
            const keel::usize n = keel::as<keel::usize>(keel::max<keel::i64>(0, rp->len));
            Value row = Value::forDims(Dims(1u, n), ValueType::DOUBLE);
            for (keel::usize i = 0u; i < n; ++i)
                nkSetElem(row, i, Value::scalar(nkReadF64(rp->at1Based(keel::as<keel::i64>(i + 1u)))));
            return row;
        }
        if (bp->nkTag() == NkPayloadTag::Struct) {
            const auto *sp = static_cast<const NkStructPayload *>(bp);
            Value st = structs::create();
            if (sp->fieldNames && sp->storage) {
                for (keel::usize i = 0u; i < keel::min(sp->fieldNames->size(), sp->storage->fields.size()); ++i)
                    structs::setField(st, 0u, (*sp->fieldNames)[i].as_ref(), marshalNkToM(sp->storage->fields[i]));
            }
            return st;
        }
        if (bp->nkTag() == NkPayloadTag::BoxedMat) {
            const auto *bm = static_cast<const NkBoxedMatPayload *>(bp);
            const keel::usize n = bm->numel();
            if (n > 0u && nkTryPayload(bm->buf->elems[0]) && nkTryPayload(bm->buf->elems[0])->nkTag() == NkPayloadTag::Struct) {
                Value st = structs::createArray(bm->dim(0), bm->dim(1));
                for (keel::usize i = 0u; i < n; ++i) {
                    const auto *sp = static_cast<const NkStructPayload *>(nkTryPayload(bm->buf->elems[i]));
                    if (sp && sp->fieldNames && sp->storage) {
                        for (keel::usize f = 0u; f < keel::min(sp->fieldNames->size(), sp->storage->fields.size()); ++f)
                            structs::setField(st, i, (*sp->fieldNames)[f].as_ref(), marshalNkToM(sp->storage->fields[f]));
                    }
                }
                return st;
            }
        }
    }
    return v;
}

Value NkVm::marshalMToNk(const Value &v, bool stampMatrix)
{
    if (v.type() == ValueType::CHAR && !v.isNkMatrix() && v.dims().rows() <= 1u)
        return nkMakeStr(v.toString());
    if (stampMatrix && !v.isNone() && !v.isObject() && !v.isFuncHandle()
        && v.type() != ValueType::STRUCT && v.type() != ValueType::CELL
        && (v.numel() > 1u || v.dims().ndim() > 2u || v.type() == ValueType::EMPTY)) {
        Value cp = v;
        cp.stampNkMatrix(keel::max<keel::u8>(2u, keel::as<keel::u8>(cp.dims().ndim())));
        return cp;
    }
    return v;
}

keel::Array<Value> NkVm::invokeEngineExternal(keel::StringRef name, keel::ArrayRef<Value> args,
                                              keel::u32 nRequested, bool stampOutputs)
{
    const keel::Arc<ExternalFunc> *extPtr = nullptr;
    {
        keel::LockGuard<keel::Mutex> lk(nkGlobalCallbackMutex());
        extPtr = eng_.funcs->state().externalFuncs.get(name);
    }
    if (!extPtr || !*extPtr) {
        throw Error(keel::format("Function '{}' is not available in current Engine", name),
                    0, 0, "", "", "nk:module_unavailable");
    }
    const ExternalFunc *ext = extPtr->get();
    keel::Array<Value> mArgs;
    mArgs.reserve(args.size());
    for (const auto &a : args) mArgs.push_back(marshalNkToM(a));
    const keel::usize nout = keel::max<keel::usize>(1u, nRequested);
    keel::Array<Value> outs;
    outs.resize(nout);
    CallContext ctx{&eng_.facade, isWorkerVm_ ? &workerEnv_ : &eng_.session->workspaceEnv()};
    (*ext)(mArgs.as_ref(), nout, keel::MutArrayRef<Value>(outs.data(), outs.size()), ctx);
    if (stampOutputs) {
        for (auto &ov : outs) ov = marshalMToNk(ov, true);
    }
    return outs;
}

keel::Array<Value> NkVm::callStdMod(keel::StringRef modName, keel::StringRef fnName, NkTypeId typeArg,
                                    keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                    keel::u32 nRequested)
{
    keel::Array<Value> out;
    auto ret1 = [&](Value v) { out.push_back(keel::move(v)); return keel::move(out); };

    if (modName == "task") return callTaskMod(fnName, typeArg, args, argNames, nRequested);
    if (modName == "ffi") return callFfiMod(fnName, typeArg, args, argNames, nRequested);
    if (modName == "json") {
        if (fnName == "encode") return ret1(evalJsonEncode(typeArg, args, argNames));
        if (fnName == "decode") return ret1(evalJsonDecode(typeArg, args));
        throw Error(keel::format("Unknown json function '{}'", fnName), 0, 0, "", "", "nk:unknown_member");
    }
    if (modName == "bin") {
        if (fnName == "pack") return ret1(evalBinPack(typeArg, args, argNames));
        if (fnName == "unpack") return evalBinUnpack(typeArg, args, argNames, nRequested);
        throw Error(keel::format("Unknown bin function '{}'", fnName), 0, 0, "", "", "nk:unknown_member");
    }
    if (modName == "ui") {
        return callUiStdMod(fnName, args, argNames, nRequested);
    }

    if (modName == "io") {
        auto &fsc = eng_.session->fsContext();
        if (fnName == "exists" && !args.empty()) {
            const auto rp = eng_.session->resolvePath(args[0].toString().as_ref());
            return ret1(Value::logicalScalar(rp.fs && rp.fs->exists(rp.path.as_ref())));
        }
        if (fnName == "readText" && !args.empty()) {
            const auto rp = eng_.session->resolvePath(args[0].toString().as_ref());
            if (!rp.fs || !rp.fs->exists(rp.path.as_ref()))
                throw Error(keel::format("File not found: {}", args[0].toString()), 0, 0, "", "", "nk:io_not_found");
            return ret1(nkMakeStr(rp.fs->readFile(rp.path.as_ref())));
        }
        if (fnName == "writeText" && args.size() >= 2u) {
            const auto rp = eng_.session->resolvePath(args[0].toString().as_ref());
            if (rp.fs) rp.fs->writeFile(rp.path.as_ref(), args[1].toString().as_ref());
            return out;
        }
        if (fnName == "readBytes" && !args.empty()) {
            const auto rp = eng_.session->resolvePath(args[0].toString().as_ref());
            if (!rp.fs || !rp.fs->exists(rp.path.as_ref()))
                throw Error(keel::format("File not found: {}", args[0].toString()), 0, 0, "", "", "nk:io_not_found");
            const keel::String raw = rp.fs->readFileBytes(rp.path.as_ref());
            Value m = Value::nkMatrixUninit(1u, raw.size(), ValueType::UINT8);
            for (keel::usize i = 0u; i < raw.size(); ++i) nkSetElem(m, i, Value::intScalar(keel::as<keel::u8>(raw[i])));
            return ret1(m);
        }
        if (fnName == "writeBytes" && args.size() >= 2u) {
            const auto rp = eng_.session->resolvePath(args[0].toString().as_ref());
            keel::String raw;
            for (keel::usize i = 0u; i < args[1].numel(); ++i)
                raw.push_back(keel::as<char>(keel::as<keel::u8>(nkReadU64(nkGetElem(args[1], i)))));
            if (rp.fs) rp.fs->writeFileBytes(rp.path.as_ref(), raw.as_ref());
            return out;
        }
        if (fnName == "open" && !args.empty()) {
            const keel::String path = args[0].toString();
            const keel::String mode = args.size() >= 2u ? args[1].toString() : keel::String::from("r");
            const auto rp = eng_.session->resolvePath(path.as_ref());
            auto st = keel::make_arc<NkIoFileState>();
            st->isOpen = true;
            st->vfs = rp.fs;
            st->path = rp.path.clone();
            st->mode = mode.clone();
            st->binary = (mode.as_ref().find('b') != keel::npos);
            st->appendMode = (mode.as_ref().find('a') != keel::npos);
            st->writable = (mode.as_ref().find('w') != keel::npos || st->appendMode);
            if (!st->writable) {
                if (!rp.fs || !rp.fs->exists(rp.path.as_ref()))
                    throw Error(keel::format("File not found: {}", path), 0, 0, "", "", "nk:io_not_found");
                st->readBuf = st->binary ? rp.fs->readFileBytes(rp.path.as_ref()) : rp.fs->readFile(rp.path.as_ref());
            } else {
                if (st->appendMode && rp.fs && rp.fs->exists(rp.path.as_ref()))
                    st->writeBuf = st->binary ? rp.fs->readFileBytes(rp.path.as_ref()) : rp.fs->readFile(rp.path.as_ref());
                if (mode.as_ref().find('w') != keel::npos)
                    st->dirty = true;
            }
            keel::discard(fsc);
            return ret1(makeNkIoFile(keel::move(st)));
        }
    }

    // Standard numerical modules bridged to Engine C++ toolboxes with handle poisoning guard
    keel::Array<keel::Arc<bool>> tempAliveFlags;
    keel::Array<Value> fwdArgs;
    for (keel::usize i = 0u; i < args.size(); ++i) {
        if (i < argNames.size() && !argNames[i].empty()) fwdArgs.push_back(Value::fromString(argNames[i].as_ref()));
        if (const auto *bp = nkTryPayload(args[i]); bp && bp->nkTag() == NkPayloadTag::Closure) {
            PoisonableCb cb = registerPoisonableCallback(eng_, *this, args[i]);
            tempAliveFlags.push_back(cb.alive);
            fwdArgs.push_back(fn_handle::create(cb.name.as_ref()));
        } else {
            fwdArgs.push_back(args[i]);
        }
    }
    struct MultiGuard {
        const keel::Array<keel::Arc<bool>> &flags;
        ~MultiGuard() noexcept {
            for (const auto &f : flags) if (f) *f = false;
        }
    } guard{tempAliveFlags};

    keel::StringRef engName = fnName;
    if (modName == "linalg" && fnName == "solve") engName = "mldivide";
    else if (modName == "signal" && fnName == "welch") engName = "pwelch";
    else if (modName == "dsp") {
        auto makeSymWindow = [](keel::StringRef kind, keel::usize n) -> Value {
            Value w = Value::nkMatrixUninit(n, 1u, ValueType::DOUBLE);
            if (n == 0u) return w;
            if (n == 1u) { nkSetElem(w, 0u, Value::scalar(1.0)); return w; }
            const keel::f64 denom = keel::as<keel::f64>(n - 1u);
            for (keel::usize k = 0u; k < n; ++k) {
                const keel::f64 ph = (2.0 * keel::kPi * keel::as<keel::f64>(k)) / denom;
                keel::f64 val = 1.0;
                if (kind == "hann" || kind == "hanning") val = 0.5 * (1.0 - keel::cos(ph));
                else if (kind == "hamming") val = 0.54 - 0.46 * keel::cos(ph);
                else if (kind == "blackman") val = 0.42 - 0.5 * keel::cos(ph) + 0.08 * keel::cos(2.0 * ph);
                nkSetElem(w, k, Value::scalar(val));
            }
            return w;
        };
        if (fnName == "window" && args.size() >= 2u) {
            const keel::String wName = args[0].toString();
            if (eng_.funcs->state().externalFuncs.get(wName.as_ref())) {
                Value wArg[1] = {args[1]};
                return invokeEngineExternal(wName.as_ref(), keel::ArrayRef<Value>(wArg, 1), nRequested, true);
            }
            const keel::usize n = keel::as<keel::usize>(keel::max<keel::i64>(0, nkRequireI64Index(args[1], "dsp.window")));
            return ret1(makeSymWindow(wName.as_ref(), n));
        }
        if ((fnName == "hann" || fnName == "hamming" || fnName == "blackman") && !args.empty()
            && !eng_.funcs->state().externalFuncs.get(fnName)) {
            const keel::usize n = keel::as<keel::usize>(keel::max<keel::i64>(0, nkRequireI64Index(args[0], fnName)));
            return ret1(makeSymWindow(fnName, n));
        }
        if (fnName == "rms" && !args.empty() && !eng_.funcs->state().externalFuncs.get(fnName)) {
            const keel::usize n = args[0].numel();
            if (n == 0u) return ret1(Value::scalar(keel::kNaN));
            keel::f64 sumSq = 0.0;
            for (keel::usize i = 0u; i < n; ++i) {
                const keel::c64 z = nkReadC64(nkGetElem(args[0], i));
                sumSq += z.re * z.re + z.im * z.im;
            }
            return ret1(Value::scalar(keel::sqrt(sumSq / keel::as<keel::f64>(n))));
        }
        if ((fnName == "db2mag" || fnName == "mag2db") && !args.empty()
            && !eng_.funcs->state().externalFuncs.get(fnName)) {
            auto conv1 = [&](const Value &el) -> Value {
                const keel::f64 x = nkReadF64(el);
                if (fnName == "db2mag") return Value::scalar(keel::pow(10.0, x / 20.0));
                return Value::scalar(x < 0.0 ? keel::kNaN : 20.0 * keel::log10(x));
            };
            if (!args[0].isNkMatrix() && args[0].numel() <= 1u) return ret1(conv1(args[0]));
            Value res = Value::likeUninit(args[0], ValueType::DOUBLE);
            for (keel::usize i = 0u; i < args[0].numel(); ++i) nkSetElem(res, i, conv1(nkGetElem(args[0], i)));
            return ret1(res);
        }
        if ((fnName == "fft" || fnName == "ifft") && !args.empty()
            && !eng_.funcs->state().externalFuncs.get(fnName)) {
            const Value &in = args[0];
            const keel::usize nIn = in.numel();
            const keel::usize n = args.size() >= 2u
                ? keel::as<keel::usize>(keel::max<keel::i64>(0, nkRequireI64Index(args[1], fnName)))
                : nIn;
            const bool isRow = (in.dims().rows() == 1u && in.dims().cols() >= 1u);
            Value res = Value::nkMatrixUninit(isRow ? 1u : n, isRow ? n : 1u, ValueType::COMPLEX);
            if (n == 0u) return ret1(res);
            keel::Array<keel::c64> buf;
            buf.resize(n, keel::c64{0.0, 0.0});
            const keel::usize copyN = keel::min(n, nIn);
            for (keel::usize i = 0u; i < copyN; ++i) buf[i] = nkReadC64(nkGetElem(in, i));
            const keel::f64 sign = (fnName == "ifft") ? 1.0 : -1.0;
            const bool pow2 = (n & (n - 1u)) == 0u;
            if (pow2 && n > 1u) {
                for (keel::usize i = 1u, j = 0u; i < n; ++i) {
                    keel::usize bit = n >> 1u;
                    for (; j & bit; bit >>= 1u) j ^= bit;
                    j ^= bit;
                    if (i < j) { const keel::c64 tmp = buf[i]; buf[i] = buf[j]; buf[j] = tmp; }
                }
                for (keel::usize len = 2u; len <= n; len <<= 1u) {
                    const keel::f64 ang = sign * (2.0 * keel::kPi) / keel::as<keel::f64>(len);
                    const keel::c64 wlen{keel::cos(ang), keel::sin(ang)};
                    for (keel::usize i = 0u; i < n; i += len) {
                        keel::c64 w{1.0, 0.0};
                        const keel::usize half = len >> 1u;
                        for (keel::usize j = 0u; j < half; ++j) {
                            const keel::c64 u = buf[i + j];
                            const keel::c64 b = buf[i + j + half];
                            const keel::c64 v{b.re * w.re - b.im * w.im, b.re * w.im + b.im * w.re};
                            buf[i + j] = keel::c64{u.re + v.re, u.im + v.im};
                            buf[i + j + half] = keel::c64{u.re - v.re, u.im - v.im};
                            w = keel::c64{w.re * wlen.re - w.im * wlen.im, w.re * wlen.im + w.im * wlen.re};
                        }
                    }
                }
                if (fnName == "ifft") {
                    const keel::f64 invN = 1.0 / keel::as<keel::f64>(n);
                    for (keel::usize i = 0u; i < n; ++i) { buf[i].re *= invN; buf[i].im *= invN; }
                }
                for (keel::usize i = 0u; i < n; ++i) nkSetElem(res, i, Value::complexScalar(buf[i].re, buf[i].im));
            } else {
                const keel::f64 invN = (fnName == "ifft") ? (1.0 / keel::as<keel::f64>(n)) : 1.0;
                for (keel::usize k = 0u; k < n; ++k) {
                    keel::c64 acc{0.0, 0.0};
                    for (keel::usize t = 0u; t < n; ++t) {
                        const keel::f64 ang = sign * (2.0 * keel::kPi * keel::as<keel::f64>(k * t)) / keel::as<keel::f64>(n);
                        const keel::f64 cs = keel::cos(ang), sn = keel::sin(ang);
                        acc.re += buf[t].re * cs - buf[t].im * sn;
                        acc.im += buf[t].re * sn + buf[t].im * cs;
                    }
                    nkSetElem(res, k, Value::complexScalar(acc.re * invN, acc.im * invN));
                }
            }
            return ret1(res);
        }
    }
    auto res = invokeEngineExternal(engName, fwdArgs.as_ref(), nRequested, true);
    if ((modName == "linalg" && fnName == "rank") || (modName == "plot" && fnName == "figure")) {
        if (!res.empty() && nkIsDouble(res[0])) res[0] = Value::intScalar(keel::as<keel::i64>(nkReadF64(res[0])));
    }
    return res;
}

keel::Array<Value> NkVm::callMFile(NkModuleId mModId, keel::StringRef memName,
                                   keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                   keel::u32 nRequested)
{
    const NkCompiledModule &mod = prog_->modules[mModId];
    struct OriginScope {
        SessionContext &sess;
        bool pushed = false;
        ~OriginScope() noexcept { if (pushed) sess.popScriptOrigin(); }
    } oscope{*eng_.session, false};
    if (!mod.canonicalPath.empty()) {
        eng_.session->pushScriptOrigin("native", keel::path_dirname(mod.canonicalPath.as_ref()), mod.canonicalPath.as_ref());
        oscope.pushed = true;
    }
    keel::Array<Value> mArgs;
    for (keel::usize i = 0u; i < args.size(); ++i) {
        if (i < argNames.size() && !argNames[i].empty() && mod.mfileSig.hasVarargin)
            mArgs.push_back(Value::fromString(argNames[i].as_ref()));
        mArgs.push_back(marshalNkToM(args[i]));
    }
    keel::String target = memName.empty() ? mod.mfileSig.primaryName.clone() : keel::String::from(memName);
    if (mod.mfileSig.isClassDef && !memName.empty() && memName != mod.mfileSig.primaryName.as_ref())
        target = keel::format("{}.{}", mod.mfileSig.primaryName, memName);
    const Value handle = fn_handle::create(target.as_ref());
    auto outs = eng_.eval->callFunctionHandleMulti(handle, mArgs.as_ref(), keel::max<keel::usize>(1u, nRequested));
    for (auto &v : outs) v = marshalMToNk(v, false);
    return outs;
}

keel::Array<Value> NkVm::callBroadcast(const Value &fnVal, keel::StringRef /*fnName*/,
                                       keel::u64 unpackedMask, keel::ArrayRef<Value> args,
                                       keel::u32 nRequested)
{
    keel::usize totalElems = 1u;
    Dims shape(1u, 1u);
    keel::u8 outRank = 2u;
    bool useList = false;
    for (keel::usize i = 0u; i < args.size(); ++i) {
        const bool unpack = (unpackedMask == 0ULL) || ((unpackedMask & (1ULL << i)) != 0ULL);
        if (!unpack) continue;
        if (const auto *bp = nkTryPayload(args[i])) {
            if (bp->nkTag() == NkPayloadTag::List) {
                useList = true;
                totalElems = static_cast<const NkListPayload *>(bp)->storage->items.size();
                break;
            }
            if (bp->nkTag() == NkPayloadTag::Range) {
                totalElems = keel::as<keel::usize>(static_cast<const NkRangePayload *>(bp)->len);
                shape = Dims(1u, totalElems);
                break;
            }
        }
        if (args[i].numel() > 1u || args[i].isNkMatrix()) {
            totalElems = args[i].numel();
            shape = args[i].dims();
            outRank = effectiveRank(args[i]);
            break;
        }
    }
    const keel::u32 nOut = keel::max<keel::u32>(1u, nRequested);
    keel::Array<keel::Array<Value>> cols;
    cols.resize(nOut);
    for (keel::u32 o = 0u; o < nOut; ++o) cols[o].reserve(totalElems);

    keel::Array<Value> callArgs;
    callArgs.resize(args.size());
    for (keel::usize k = 0u; k < totalElems; ++k) {
        for (keel::usize i = 0u; i < args.size(); ++i) {
            const bool unpack = (unpackedMask == 0ULL) || ((unpackedMask & (1ULL << i)) != 0ULL);
            if (!unpack) { callArgs[i] = args[i]; continue; }
            if (const auto *bp = nkTryPayload(args[i])) {
                if (bp->nkTag() == NkPayloadTag::List) {
                    callArgs[i] = static_cast<const NkListPayload *>(bp)->storage->items[k];
                    continue;
                }
                if (bp->nkTag() == NkPayloadTag::Range) {
                    callArgs[i] = static_cast<const NkRangePayload *>(bp)->at1Based(keel::as<keel::i64>(k + 1u));
                    continue;
                }
            }
            callArgs[i] = (args[i].numel() == 1u) ? nkGetElem(args[i], 0u) : nkGetElem(args[i], k);
        }
        auto r = invokeValueSync(fnVal, callArgs.as_ref(), nOut);
        for (keel::u32 o = 0u; o < nOut; ++o) cols[o].push_back(o < r.size() ? r[o] : Value::none());
    }

    keel::Array<Value> outs;
    outs.reserve(nOut);
    for (keel::u32 o = 0u; o < nOut; ++o) {
        if (useList) { outs.push_back(makeNkList(kNkTypeAny, keel::move(cols[o]))); continue; }
        if (totalElems == 0u) { outs.push_back(Value::nkMatrix(shape, ValueType::DOUBLE, outRank)); continue; }
        const ValueType vt0 = cols[o][0].type();
        bool allSameDense = !cols[o][0].isObject() && !cols[o][0].isNone();
        for (keel::usize k = 1u; k < totalElems && allSameDense; ++k) {
            if (cols[o][k].isObject() || cols[o][k].isNone() || cols[o][k].type() != vt0)
                allSameDense = false;
        }
        if (allSameDense) {
            Value m = Value::nkMatrixUninit(shape, vt0, outRank);
            for (keel::usize k = 0u; k < totalElems; ++k) nkSetElem(m, k, cols[o][k]);
            outs.push_back(keel::move(m));
        } else {
            keel::SmallArray<keel::usize, 4> d;
            for (keel::usize ax = 0u; ax < outRank; ++ax) d.push_back(shape.dim(ax));
            outs.push_back(makeNkBoxedMat(kNkTypeAny, "any", d.as_ref(), outRank, keel::move(cols[o])));
        }
    }
    return outs;
}

// ── Public nk_runtime.hpp entry points ───────────────────────────────────
Value evalNkSource(Engine &engine, keel::StringRef source, const NkExecOptions &opts)
{
    auto &ei = engineImpl(engine);
    NkResolveOptions ro;
    ro.denyWarnings = opts.denyWarnings;
    ro.isRepl = opts.isRepl;
    ro.allowInternalModuleAccess = opts.allowInternalModuleAccess;
    ro.entryVirtualPath = opts.entryVirtualPath.clone();
    ro.fs = &ei.session->fsContext();
    ro.virtualFiles = opts.virtualFiles;
    NkResolvedProgram resolved = resolveNkSource(source, ro, ei.mr);
    if (resolved.hasErrors()) {
        for (const auto &d : resolved.diagnostics) {
            if (d.severity == NkDiagSeverity::Error)
                throw Error(d.message, keel::as<keel::i32>(d.line), keel::as<keel::i32>(d.col),
                            "", "", d.code);
        }
    }
    auto compiled = keel::make_arc<NkCompiledProgram>(compileNkProgram(keel::move(resolved), ei.mr));
    Value res = ei.nkVm->executeProgram(compiled, opts.allowInternalModuleAccess);
    if (!opts.allowInternalModuleAccess)
        ei.nkVm->syncEntryGlobalsToWorkspace();
    return res;
}

Value evalNkFile(Engine &engine, keel::StringRef filePath, const NkExecOptions &opts)
{
    auto textRes = keel::fs_read_text(filePath);
    if (!textRes.is_ok())
        throw Error(keel::format("Cannot open .nk file '{}'", filePath), 0, 0, "", "", "nk:io_not_found");
    NkExecOptions eff;
    eff.denyWarnings = opts.denyWarnings;
    eff.isRepl = opts.isRepl;
    eff.allowInternalModuleAccess = opts.allowInternalModuleAccess;
    eff.suppressEntryDisplay = opts.suppressEntryDisplay;
    eff.entryVirtualPath = opts.entryVirtualPath.empty() ? keel::String::from(filePath) : opts.entryVirtualPath.clone();
    eff.virtualFiles = opts.virtualFiles;
    return evalNkSource(engine, textRes.value().as_ref(), eff);
}

Engine::EvalResult evalNkSourceSafe(Engine &engine, keel::StringRef source, const NkExecOptions &opts)
{
    Engine::EvalResult r;
    try {
        r.value = evalNkSource(engine, source, opts);
    } catch (const Error &e) {
        r.ok = false;
        r.errorMessage.assign(e.what());
        r.errorId = keel::String::from(e.identifier().as_ref());
        r.errorLine = e.line();
        r.errorCol = e.col();
        r.errorFile = opts.entryVirtualPath.clone();
    } catch (const keel::Exception &e) {
        r.ok = false;
        r.errorMessage.assign(e.what());
        r.errorFile = opts.entryVirtualPath.clone();
    }
    return r;
}

Engine::EvalResult evalNkFileSafe(Engine &engine, keel::StringRef filePath, const NkExecOptions &opts)
{
    Engine::EvalResult r;
    try {
        r.value = evalNkFile(engine, filePath, opts);
    } catch (const Error &e) {
        r.ok = false;
        r.errorMessage.assign(e.what());
        r.errorId = keel::String::from(e.identifier().as_ref());
        r.errorLine = e.line();
        r.errorCol = e.col();
        r.errorFile = keel::String::from(filePath);
    } catch (const keel::Exception &e) {
        r.ok = false;
        r.errorMessage.assign(e.what());
        r.errorFile = keel::String::from(filePath);
    }
    return r;
}

} // namespace numkit
