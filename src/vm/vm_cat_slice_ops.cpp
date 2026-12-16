// src/vm.cpp
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/atomic.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/complex.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/optional.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <keel/thread_pool.h>
#include <keel/utf8.h>
#include "vm/vm.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/tensor_ops.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include <keel/vmath.h>

#include "vm/vm_internal.hpp"

namespace numkit {


void VM::execCatOp(const Instruction &I, Value *R, const BytecodeChunk &chunk)
{
    switch (I.op) {
            case OpCode::HORZCAT: {
                if (I.c == 1) {
                    R[I.a] = R[I.b];
                    break;
                }
                bool handled = false;
                for (keel::u16 k = 0; k < I.c; ++k) {
                    if (R[I.b + k].isObject()) {
                        const BuiltinClass *cls = host_.findClass(objects::classNameRef(R[I.b + k]));
                        if (cls) {
                            if (const auto *catOp = cls->ops.get("horzcat")) {
                                Value self = R[I.b];
                                Value out[1];
                                CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                                (*catOp)(self, keel::ArrayRef<Value>(&R[I.b + 1], I.c - 1), 1,
                                         keel::MutArrayRef<Value>(out, 1), ctx);
                                R[I.a] = keel::move(out[0]);
                                handled = true;
                            }
                        }
                        break;
                    }
                }
                if (!handled)
                    R[I.a] = horzcat(keel::ArrayRef<Value>(&R[I.b], I.c), host_.allocator());
                break;
            }
            case OpCode::HORZCAT_APPEND: {
                Value &dst = R[I.a];
                const Value &val = R[I.b];
                if (dst.isUnset()) {
                    dst = val;
                    break;
                }
                if ((vm::isDoubleScalar(val) || (vm::isHeapDouble(val) && val.numel() == 1))
                    && vm::heapRefCount(dst) == 1
                    && (dst.isEmpty()
                        || (vm::isHeapDouble(dst) && dst.dims().rows() == 1))) {
                    appendScalar(dst, val.toScalar(), host_.allocator());
                    break;
                }
                Value elems[2] = { dst, val };
                if (dst.isObject() || val.isObject()) {
                    const Value &obj = dst.isObject() ? dst : val;
                    const BuiltinClass *cls = host_.findClass(objects::classNameRef(obj));
                    if (cls) {
                        if (const auto *catOp = cls->ops.get("horzcat")) {
                            Value self = dst;
                            Value out[1];
                            CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                            (*catOp)(self, keel::ArrayRef<Value>(&elems[1], 1), 1,
                                     keel::MutArrayRef<Value>(out, 1), ctx);
                            R[I.a] = keel::move(out[0]);
                            break;
                        }
                    }
                }
                R[I.a] = horzcat(keel::ArrayRef<Value>(elems, 2), host_.allocator());
                break;
            }
            case OpCode::VERTCAT: {
                if (I.c == 1) {
                    R[I.a] = R[I.b];
                    break;
                }
                bool handled = false;
                for (keel::u16 k = 0; k < I.c; ++k) {
                    if (R[I.b + k].isObject()) {
                        const BuiltinClass *cls = host_.findClass(objects::classNameRef(R[I.b + k]));
                        if (cls) {
                            if (const auto *catOp = cls->ops.get("vertcat")) {
                                Value self = R[I.b];
                                Value out[1];
                                CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                                (*catOp)(self, keel::ArrayRef<Value>(&R[I.b + 1], I.c - 1), 1,
                                         keel::MutArrayRef<Value>(out, 1), ctx);
                                R[I.a] = keel::move(out[0]);
                                handled = true;
                            }
                        }
                        break;
                    }
                }
                if (!handled)
                    R[I.a] = vertcat(keel::ArrayRef<Value>(&R[I.b], I.c), host_.allocator());
                break;
            }
            case OpCode::VERTCAT_APPEND: {
                // dst = [dst; val] — vertical twin of HORZCAT_APPEND:
                // appendScalarCol fast path when dst is an (or empty)
                // uniquely-owned column and val a real scalar; generic
                // two-element vertcat otherwise.
                Value &dst = R[I.a];
                const Value &val = R[I.b];
                if ((vm::isDoubleScalar(val) || (vm::isHeapDouble(val) && val.numel() == 1))
                    && vm::heapRefCount(dst) == 1
                    && (dst.isEmpty()
                        || (vm::isHeapDouble(dst) && dst.dims().cols() == 1))) {
                    appendScalarCol(dst, val.toScalar(), host_.allocator());
                    break;
                }
                Value elems[2] = { dst, val };
                if (dst.isObject() || val.isObject()) {
                    const Value &obj = dst.isObject() ? dst : val;
                    const BuiltinClass *cls = host_.findClass(objects::classNameRef(obj));
                    if (cls) {
                        if (const auto *catOp = cls->ops.get("vertcat")) {
                            Value self = dst;
                            Value out[1];
                            CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                            (*catOp)(self, keel::ArrayRef<Value>(&elems[1], 1), 1,
                                     keel::MutArrayRef<Value>(out, 1), ctx);
                            R[I.a] = keel::move(out[0]);
                            break;
                        }
                    }
                }
                R[I.a] = vertcat(keel::ArrayRef<Value>(elems, 2), host_.allocator());
                break;
            }
            case OpCode::HORZCAT_APPEND_CSL: {
                // a = dst (in/out), b = struct array source, d = nameIdx.
                // Expand `[dst, src(0).f, ..., src(N-1).f]` in one
                // horzcat to avoid quadratic growth.
                const keel::String &fname = chunk.strings[I.d];
                Value &dst = R[I.a];
                const Value &src = R[I.b];
                keel::Array<Value> elems;
                if (!dst.isUnset())
                    elems.push_back(dst);
                if (src.isStruct()) {
                    keel::usize n = src.numel();
                    if (n == 0 && !structs::hasField(src, fname))
                        throw numkit::Error(
                            keel::format("Reference to non-existent field '{}'", fname).c_str());
                    elems.reserve(n + 1);
                    for (keel::usize i = 0; i < n; ++i) {
                        const auto &m = structs::arrayElem(src, i);
                        const Value *vp = m.get(fname);
                        if (!vp)
                            throw numkit::Error(
                                keel::format("Reference to non-existent field '{}'", fname).c_str());
                        elems.push_back(*vp);
                    }
                } else if (src.isObject()) {
                    // OBJECT array CSL: [arr.prop] expands prop over each
                    // element via the class propGet hook.
                    const BuiltinClass *cls = host_.findClass(objects::classNameRef(src));
                    keel::usize n = objects::count(src);
                    elems.reserve(n + 1);
                    CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                    for (keel::usize i = 0; i < n; ++i) {
                        keel::usize idx = i;
                        Value elem = objects::subArray(src, keel::ArrayRef<keel::usize>(&idx, 1), host_.allocator());
                        Value out;
                        if (!cls || !cls->propGet || !cls->propGet(elem, fname, out, ctx))
                            throw numkit::Error(
                                keel::format("No appropriate property '{}' for class '{}'",
                                             fname, objects::classNameRef(src))
                                    .c_str());
                        elems.push_back(keel::move(out));
                    }
                } else {
                    throw numkit::Error(
                        "Comma-separated list expansion needs a struct or object");
                }
                if (elems.empty())
                    dst = Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator());
                else if (elems.size() == 1)
                    dst = keel::move(elems[0]);
                else
                    dst = horzcat(keel::ArrayRef<Value>(elems.data(), elems.size()), host_.allocator());
                break;
            }
            case OpCode::HORZCAT_APPEND_FLATTEN: {
                // a=dst (in/out), b=elem. First-class concat builder: if R[elem] is a
                // comma-separated list, horzcat-append each item; else append the one
                // value. Driven by the runtime value, so [a, c{idx}, b] flattens for any
                // subscript. See dev-docs/memory/csl_first_class.md.
                Value             &dst  = R[I.a];
                const Value       &elem = R[I.b];
                keel::Array<Value> elems;
                if (!dst.isUnset())
                    elems.push_back(dst);
                if (elem.isCsl())
                    for (keel::usize k = 0; k < cells::cslCount(elem); ++k)
                        elems.push_back(cells::cslAt(elem, k));
                else
                    elems.push_back(elem);
                if (elems.empty())
                    dst = Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator());
                else if (elems.size() == 1)
                    dst = keel::move(elems[0]);
                else
                    dst = horzcat(keel::ArrayRef<Value>(elems.data(), elems.size()), host_.allocator());
                break;
            }

            // ── Array indexing ───────────────────────────────────
    default:
        break;
    }
}

bool VM::execSlice2DBinOpSet(const Instruction &I, Value *R)
{
                if (host_.fusionEnabled()) {
                    Value &dst = R[I.a];
                    const Value &va = R[I.b];
                    const Value &vb = R[I.b + 1];
                    keel::usize rank = keel::as<keel::usize>(I.c >> 4u);
                    if (rank == 0u) rank = 2u;
                    const keel::u16 opKind = keel::as<keel::u16>(I.c & 0xFu);
                    const bool allDbl = vm::isHeapDouble(dst) && vm::isHeapDouble(va) && vm::isHeapDouble(vb);
                    const bool allSgl = vm::isHeapType(dst, ValueType::SINGLE)
                                        && vm::isHeapType(va, ValueType::SINGLE)
                                        && vm::isHeapType(vb, ValueType::SINGLE);
                    bool shapeOk = false;
                    if (rank >= 1u && rank <= 4u && vm::heapRefCount(dst) == 1 && (allDbl || allSgl)
                        && dst.rawData() != va.rawData() && dst.rawData() != vb.rawData()) {
                        if (rank == 1u) {
                            shapeOk = dst.dims().isVector() && va.dims().isVector() && vb.dims().isVector();
                        } else {
                            const keel::i32 rI32 = keel::as<keel::i32>(rank);
                            shapeOk = (vm::heapDims(dst).ndim() == rI32
                                       && vm::heapDims(va).ndim() == rI32
                                       && vm::heapDims(vb).ndim() == rI32);
                        }
                    }
                    if (shapeOk) {
                        const keel::usize nTotalSubs = 3u * rank;
                        keel::usize dimLimits[12] = {};
                        if (rank == 1u) {
                            dimLimits[0] = dst.numel();
                            dimLimits[1] = va.numel();
                            dimLimits[2] = vb.numel();
                        } else {
                            for (keel::usize d = 0u; d < rank; ++d) {
                                const keel::i32 di = keel::as<keel::i32>(d);
                                dimLimits[d]             = vm::heapDims(dst).dim(di);
                                dimLimits[rank + d]      = vm::heapDims(va).dim(di);
                                dimLimits[2u * rank + d] = vm::heapDims(vb).dim(di);
                            }
                        }
                        keel::usize start0[12] = {};
                        keel::usize spanLen[12] = {};
                        bool boundsOk = true;
                        for (keel::usize k = 0u; k < nTotalSubs; ++k) {
                            if ((I.d & (1 << k)) != 0) {
                                start0[k] = 0u;
                                spanLen[k] = dimLimits[k];
                            } else {
                                const Value &vLo = R[I.b + 2 + 2 * k];
                                const Value &vHi = R[I.b + 2 + 2 * k + 1];
                                if (!isArithScalar(vLo) || !isArithScalar(vHi)) { boundsOk = false; return false; }
                                const keel::f64 dLo = asScalar(vLo);
                                const keel::f64 dHi = asScalar(vHi);
                                if (!keel::is_finite(dLo) || !keel::is_finite(dHi) || dLo < 1.0 || dHi < dLo) {
                                    boundsOk = false;
                                    return false;
                                }
                                const keel::usize uLo = keel::as<keel::usize>(dLo);
                                const keel::usize uHi = keel::as<keel::usize>(dHi);
                                if (keel::as<keel::f64>(uLo) != dLo || keel::as<keel::f64>(uHi) != dHi
                                    || uHi > dimLimits[k]) {
                                    boundsOk = false;
                                    return false;
                                }
                                start0[k] = uLo - 1u;
                                spanLen[k] = uHi - uLo + 1u;
                            }
                        }
                        for (keel::usize d = 0u; d < rank && boundsOk; ++d) {
                            if (spanLen[d] == 0u
                                || spanLen[d] != spanLen[rank + d]
                                || spanLen[d] != spanLen[2u * rank + d]) {
                                boundsOk = false;
                            }
                        }
                        if (boundsOk) {
                            keel::vmath::BinaryOp bop = keel::vmath::BinaryOp::Add;
                            switch (opKind) {
                            case 0: bop = keel::vmath::BinaryOp::Add; break;
                            case 1: bop = keel::vmath::BinaryOp::Sub; break;
                            case 2: bop = keel::vmath::BinaryOp::Mul; break;
                            case 3: bop = keel::vmath::BinaryOp::Div; break;
                            default: return false;
                            }
                            auto runSpan = [bop]<typename R>(const R *ap, const R *bp,
                                                            R *op, keel::usize len) noexcept {
                                switch (bop) {
                                case keel::vmath::BinaryOp::Add: keel::vmath::add<R>(ap, bp, op, len); break;
                                case keel::vmath::BinaryOp::Sub: keel::vmath::sub<R>(ap, bp, op, len); break;
                                case keel::vmath::BinaryOp::Mul: keel::vmath::mul<R>(ap, bp, op, len); break;
                                case keel::vmath::BinaryOp::Div: keel::vmath::div<R>(ap, bp, op, len); break;
                                }
                            };

                            if (rank == 1u) {
                                const keel::usize len = spanLen[0];
                                if (allDbl) {
                                    runSpan(vm::doubleDataFast(va) + start0[1],
                                            vm::doubleDataFast(vb) + start0[2],
                                            vm::doubleDataMutFast(dst) + start0[0], len);
                                } else {
                                    runSpan(va.data<keel::f32>() + start0[1],
                                            vb.data<keel::f32>() + start0[2],
                                            dst.dataMut<keel::f32>() + start0[0], len);
                                }
                            } else {
                                const keel::usize n0 = spanLen[0];
                                keel::usize outerCount = 1u;
                                for (keel::usize d = 1u; d < rank; ++d) outerCount *= spanLen[d];

                                keel::usize dstSt[4] = {1u, 1u, 1u, 1u};
                                keel::usize aSt[4]   = {1u, 1u, 1u, 1u};
                                keel::usize bSt[4]   = {1u, 1u, 1u, 1u};
                                for (keel::usize d = 1u; d < rank; ++d) {
                                    dstSt[d] = dstSt[d - 1u] * dimLimits[d - 1u];
                                    aSt[d]   = aSt[d - 1u]   * dimLimits[rank + d - 1u];
                                    bSt[d]   = bSt[d - 1u]   * dimLimits[2u * rank + d - 1u];
                                }
                                keel::usize dstBase = start0[0];
                                keel::usize aBase   = start0[rank];
                                keel::usize bBase   = start0[2u * rank];
                                for (keel::usize d = 1u; d < rank; ++d) {
                                    dstBase += start0[d] * dstSt[d];
                                    aBase   += start0[rank + d] * aSt[d];
                                    bBase   += start0[2u * rank + d] * bSt[d];
                                }
                                const keel::ArrayRef<keel::usize> outerDims(&spanLen[1], rank - 1u);
                                const keel::ArrayRef<keel::usize> aOuterSt(&aSt[1], rank - 1u);
                                const keel::ArrayRef<keel::usize> bOuterSt(&bSt[1], rank - 1u);
                                const keel::ArrayRef<keel::usize> dstOuterSt(&dstSt[1], rank - 1u);

                                if (allDbl) {
                                    keel::vmath::binary_op_strided_outer<keel::f64>(
                                        bop,
                                        vm::doubleDataFast(va) + aBase,
                                        vm::doubleDataFast(vb) + bBase,
                                        vm::doubleDataMutFast(dst) + dstBase,
                                        n0, n0, n0, outerCount,
                                        outerDims, aOuterSt, bOuterSt, dstOuterSt);
                                } else {
                                    keel::vmath::binary_op_strided_outer<keel::f32>(
                                        bop,
                                        va.data<keel::f32>() + aBase,
                                        vb.data<keel::f32>() + bBase,
                                        dst.dataMut<keel::f32>() + dstBase,
                                        n0, n0, n0, outerCount,
                                        outerDims, aOuterSt, bOuterSt, dstOuterSt);
                                }
                            }

                            host_.noteFusionHit();
                            return true;
                        }
                    }
                }
                return false;
}

bool VM::execCallTransposedTry(const Instruction &I, Value *&R, CallFrame &frame,
                               keel::Array<CallCacheEntry> &resolvedFuncs)
{
                if (host_.tieredJitHook() && !frames_.empty() && debugCtl() == nullptr
                    && I.c >= 1 && I.c <= 15) {
                    const BytecodeChunk &curChunk  = *frame.chunk;
                    const keel::String  &rawSymbol = curChunk.strings[I.d];
                    const keel::usize    hashPos   = rawSymbol.rfind('#');
                    const keel::StringRef baseRef =
                        (hashPos != keel::kInvalidIndex) ? rawSymbol.substr(0, hashPos)
                                                         : rawSymbol.as_ref();
                    const keel::StringRef viewTag =
                        (hashPos != keel::kInvalidIndex) ? rawSymbol.substr(hashPos)
                                                         : keel::StringRef("#T");
                    keel::i32 expectedRank = 0;
                    if (viewTag == "#T") {
                        expectedRank = 2;
                    } else if (viewTag.size() >= 4u && viewTag.size() <= 10u && viewTag[1] == 'P') {
                        expectedRank = keel::as<keel::i32>(viewTag.size() - 2u);
                    }

                    bool      argsOk   = (expectedRank >= 2 && !baseRef.empty());
                    bool      anyArr   = false;
                    ValueType arrDtype = ValueType::EMPTY;
                    for (keel::u16 k = 0; k < I.c && argsOk; ++k) {
                        const Value &av = R[I.b + k];
                        const bool wasPermuted =
                            (I.e & keel::as<keel::u16>(1u << k)) != 0;
                        if (!wasPermuted) {
                            if (vm::isDoubleScalar(av)
                                || (av.isScalar() && !av.isComplex()
                                    && (av.isNumeric() || av.isLogical()))) {
                                continue;
                            }
                            argsOk = false;
                            return false;
                        }
                        const bool isFloatHeap =
                            vm::isHeapDouble(av) || vm::isHeapType(av, ValueType::SINGLE);
                        if (!isFloatHeap || vm::heapDims(av).ndim() != expectedRank || av.numel() <= 1u) {
                            argsOk = false;
                            return false;
                        }
                        if (expectedRank == 2 && (vm::heapDims(av).rows() <= 1u || vm::heapDims(av).cols() <= 1u)) {
                            argsOk = false;
                            return false;
                        }
                        if (arrDtype == ValueType::EMPTY)
                            arrDtype = av.type();
                        else if (av.type() != arrDtype) {
                            argsOk = false;
                            return false;
                        }
                        anyArr = true;
                    }
                    if (argsOk && anyArr) {
                        const keel::String funcName = keel::String::from(baseRef);
                        if (!findDynLocalVar(curChunk, frame, R, funcName)) {
                            const keel::u64    curEpoch = host_.callCacheEpoch();
                            const Environment *scopeForImports = frame.isScriptFrame
                                ? &frameScriptEnv(frame)
                                : frame.env.get();
                            const bool hasImports =
                                scopeForImports && scopeForImports->hasAnyActiveImports();
                            const bool originStable =
                                curChunk.originKnown || !host_.currentScriptDir()
                                || host_.currentScriptDir()->empty();

                            const BytecodeChunk *tc = nullptr;
                            if (I.d < keel::as<keel::i32>(resolvedFuncs.size())
                                && resolvedFuncs[I.d].epoch == curEpoch
                                && resolvedFuncs[I.d].userChunk != nullptr) {
                                tc = resolvedFuncs[I.d].userChunk;
                            }
                            if (!tc) {
                                if (const BytecodeChunk *found = host_.code().find(funcName)) {
                                    if (I.d >= keel::as<keel::i32>(resolvedFuncs.size()))
                                        resolvedFuncs.resize(I.d + 1);
                                    resolvedFuncs[I.d] = {found, nullptr, curEpoch};
                                    tc = found;
                                } else if (!host_.findClass(funcName)) {
                                    if (auto *uf = host_.lookupUserFunction(
                                            funcName, currentCallEnv())) {
                                        const BytecodeChunk *mc = host_.code().find(uf->name);
                                        if (!mc)
                                            mc = host_.ensureClassMethodChunk(*uf);
                                        if (mc && !hasImports && originStable) {
                                            if (I.d >= keel::as<keel::i32>(resolvedFuncs.size()))
                                                resolvedFuncs.resize(I.d + 1);
                                            resolvedFuncs[I.d] = {mc, nullptr, curEpoch};
                                        }
                                        tc = mc;
                                    }
                                }
                            }
                            if (tc && tc->sourceCode && !tc->sourceCode->empty()
                                && tc->returnNames.size() == 1
                                && tc->returnNames[0] != "varargout"
                                && tc->upvalueParamRegs.empty()
                                && (tc->paramNames.empty()
                                    || tc->paramNames.back() != "varargin")
                                && I.c == tc->numParams
                                && tc->globalNames.empty()
                                && tc->persistentNames.empty()
                                && !tc->mayUseInputname) {
                                Value smallArgs[16];
                                for (keel::u16 k = 0; k < I.c; ++k)
                                    smallArgs[k] = R[I.b + k];
                                Value        outVal;
                                keel::String tName = keel::format("{}{}", tc->name, viewTag);
                                if (host_.tieredJitHook()(
                                        host_.engineForCallback(), tName.as_ref(), tc->sourceCode->as_ref(),
                                        keel::ArrayRef<Value>(smallArgs, I.c), 1,
                                        keel::MutArrayRef<Value>(&outVal, 1))) {
                                    R       = frames_.back().R;
                                    R_      = R;
                                    R[I.a]  = keel::move(outVal);
                                    return true;
                                }
                                R  = frames_.back().R;
                                R_ = R;
                            }
                        }
                    }
                }
                return false;
}

} // namespace numkit
