// modules/numkit/src/engine/object_subsref_chain.cpp
// Generalized multi-level subsref / subsasgn / numArgumentsFromSubscript and bypass control.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/tensor_ops.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include <numkit/value/coercions.hpp>
#include "common/user_function.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "vm/vm.hpp"

namespace numkit {

namespace {

bool isColonStr(const Value &v) noexcept
{
    return v.isChar() && v.numel() == 1u && v.data<char>()[0] == ':';
}

keel::Array<keel::usize> resolveSubsForDim(const Value &sub, keel::usize dimLen, bool uncheckedGrow)
{
    if (isColonStr(sub)) {
        keel::Array<keel::usize> out;
        out.resize_uninit(dimLen);
        keel::iota(out.begin(), out.end(), keel::usize{0});
        return out;
    }
    return uncheckedGrow ? resolveIndicesUnchecked(sub)
                         : resolveIndices(sub, dimLen);
}

Value getStructSubField(const Value &S, keel::usize k, keel::StringRef fname)
{
    if (structs::isArray(S) || S.dims().numel() > 1u) {
        const auto &elem = structs::arrayElem(S, k);
        const Value *vp = elem.get(fname);
        if (!vp)
            throw numkit::Error(keel::format("Subscript struct missing field '{}'", fname).c_str());
        return *vp;
    }
    return structs::field(S, fname);
}

Value extractSubsCell(const Value &subsField, keel::Allocator *mr)
{
    if (subsField.isCell())
        return subsField;
    Value c = cells::create(1, 1, mr);
    cells::atMut(c, 0) = subsField;
    return c;
}

bool hasClassProp(const BuiltinClass &cls, keel::StringRef name) noexcept
{
    for (const auto &pn : cls.propNames)
        if (pn == name)
            return true;
    return false;
}

Value builtinSubsrefOne(const Value &cur, keel::StringRef kind, const Value &subsVal,
                        bool &multiOutCsl, ClassSystem &classes, Environment *env)
{
    auto &eng = classes.engine();
    keel::Allocator *mr = eng.mr;
    multiOutCsl = false;

    if (kind == ".") {
        const keel::StringRef fname = subsVal.asStringRef();
        if (cur.isObject()) {
            const keel::usize n = objects::count(cur);
            if (n != 1u) {
                if (n == 0u) {
                    multiOutCsl = true;
                    return cells::createCsl(0, mr);
                }
                Value csl = cells::createCsl(n, mr);
                for (keel::usize i = 0; i < n; ++i) {
                    Value el = objects::subArray(cur, keel::ArrayRef<keel::usize>(&i, 1), mr);
                    cells::cslAtMut(csl, i) = classes.objectPropGet(el, fname, env);
                }
                multiOutCsl = true;
                return csl;
            }
            return classes.objectPropGet(cur, fname, env);
        }
        if (cur.isStruct()) {
            if (structs::isArray(cur) || cur.numel() == 0u) {
                const keel::usize n = cur.numel();
                Value csl = cells::createCsl(n, mr);
                for (keel::usize i = 0; i < n; ++i) {
                    const Value *vp = structs::arrayElem(cur, i).get(fname);
                    if (!vp)
                        throw numkit::Error(keel::format("Reference to non-existent field '{}'", fname).c_str());
                    cells::cslAtMut(csl, i) = *vp;
                }
                multiOutCsl = true;
                return csl;
            }
            return structs::field(cur, fname);
        }
        throw numkit::Error("Dot indexing is not supported for variables of this type.");
    }

    Value subCell = extractSubsCell(subsVal, mr);
    const keel::usize nd = subCell.numel();
    if (kind == "{}") {
        if (cur.isObject()) {
            const BuiltinClass *cls = classes.findClass(objects::classNameRef(cur));
            if (cls) {
                if (const auto *bg = cls->methods.get("__brace_get")) {
                    keel::Array<Value> args(nd);
                    for (keel::usize i = 0; i < nd; ++i)
                        args[i] = cells::at(subCell, i);
                    Value self = cur;
                    Value out[1];
                    CallContext ctx{&eng.facade, env};
                    (*bg)(self, args.as_ref(), 1, keel::MutArrayRef<Value>(out, 1), ctx);
                    return out[0];
                }
            }
            throw numkit::Error(
                keel::format("Brace indexing is not supported for class '{}'",
                             objects::classNameRef(cur)).c_str());
        }
        if (!cur.isCell())
            throw numkit::Error("Brace indexing requires a cell array.");
        if (nd == 1u) {
            auto ids = resolveSubsForDim(cells::at(subCell, 0), cur.numel(), false);
            if (ids.size() == 1u) {
                const Value &v = cells::at(cur, ids[0]);
                return v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, mr) : v;
            }
            Value csl = cells::createCsl(ids.size(), mr);
            for (keel::usize k = 0; k < ids.size(); ++k) {
                const Value &v = cells::at(cur, ids[k]);
                cells::cslAtMut(csl, k) = v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, mr) : v;
            }
            multiOutCsl = true;
            return csl;
        }
        if (nd == 2u) {
            auto rids = resolveSubsForDim(cells::at(subCell, 0), cur.dims().rows(), false);
            auto cids = resolveSubsForDim(cells::at(subCell, 1), cur.dims().cols(), false);
            const keel::usize tot = rids.size() * cids.size();
            if (tot == 1u) {
                const Value &v = cells::at(cur, cur.dims().sub2ind(rids[0], cids[0]));
                return v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, mr) : v;
            }
            Value csl = cells::createCsl(tot, mr);
            keel::usize k = 0;
            for (keel::usize c : cids) {
                for (keel::usize r : rids) {
                    const Value &v = cells::at(cur, cur.dims().sub2ind(r, c));
                    cells::cslAtMut(csl, k++) = v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, mr) : v;
                }
            }
            multiOutCsl = true;
            return csl;
        }
        keel::usize lin = 0, stride = 1;
        for (keel::usize i = 0; i < nd; ++i) {
            const keel::usize si = checkedScalarIndex(cells::at(subCell, i).toScalar());
            lin += si * stride;
            stride *= cur.dims().dim(keel::as<keel::i32>(i));
        }
        const Value &v = cells::at(cur, lin);
        return v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, mr) : v;
    }

    if (kind == "()") {
        if (nd == 1u) {
            if (isColonStr(cells::at(subCell, 0))) {
                if (cur.isObject()) {
                    keel::Array<keel::usize> all(objects::count(cur));
                    keel::iota(all.begin(), all.end(), keel::usize{0});
                    return objects::subArray(cur, all.as_ref(), mr);
                }
                if (cur.isCell()) {
                    Value col = cells::create(cur.numel(), 1, mr);
                    for (keel::usize i = 0; i < cur.numel(); ++i)
                        cells::atMut(col, i) = cells::at(cur, i);
                    return col;
                }
                return reshapeDims(cur, Dims(cur.numel(), 1u), mr);
            }
            if (cur.isObject()) {
                auto idxs = resolveIndices(cells::at(subCell, 0), objects::count(cur));
                return objects::subArray(cur, idxs.as_ref(), mr);
            }
            if (cur.isCell()) {
                auto idxs = resolveIndices(cells::at(subCell, 0), cur.numel());
                Value out = cells::create(idxs.size() > 0 ? 1u : 0u, idxs.size(), mr);
                for (keel::usize i = 0; i < idxs.size(); ++i)
                    cells::atMut(out, i) = cells::at(cur, idxs[i]);
                return out;
            }
            auto idxs = resolveIndices(cells::at(subCell, 0), cur.numel());
            Value r = indexGet(cur, idxs.data(), idxs.size(), mr);
            const Dims &subD = cells::at(subCell, 0).dims();
            if (!cells::at(subCell, 0).isLogical() && cur.dims().isVector() && subD.isVector()
                && idxs.size() > 1u && cur.dims().rows() > 1u && subD.cols() > 1u) {
                r = reshapeDims(r, Dims(idxs.size(), 1u), mr);
            }
            return r;
        }
        if (nd == 2u) {
            auto rids = resolveSubsForDim(cells::at(subCell, 0), cur.dims().rows(), false);
            auto cids = resolveSubsForDim(cells::at(subCell, 1), cur.dims().cols(), false);
            return indexGet2D(cur, rids.data(), rids.size(), cids.data(), cids.size(), mr);
        }
        keel::Array<keel::Array<keel::usize>> lists;
        lists.reserve(nd);
        keel::Array<const keel::usize *> ptrs(nd);
        keel::Array<keel::usize> counts(nd);
        for (keel::usize i = 0; i < nd; ++i) {
            const keel::usize lim = (keel::as<keel::i32>(i) < cur.dims().ndim())
                                        ? cur.dims().dim(keel::as<keel::i32>(i))
                                        : 1u;
            lists.push_back(resolveSubsForDim(cells::at(subCell, i), lim, false));
            ptrs[i] = lists.back().data();
            counts[i] = lists.back().size();
        }
        return indexGetND(cur, ptrs.data(), counts.data(), keel::as<keel::i32>(nd), mr);
    }

    throw numkit::Error("Invalid subscript type (expected '.', '()', or '{}').");
}

Value builtinSubsasgnOne(Value cur, keel::StringRef kind, const Value &subsVal,
                         const Value &rhsVal, ClassSystem &classes, Environment *env)
{
    auto &eng = classes.engine();
    keel::Allocator *mr = eng.mr;
    if (kind == ".") {
        const keel::StringRef fname = subsVal.asStringRef();
        if (cur.isObject()) {
            const keel::String cn = keel::String::from(objects::classNameRef(cur));
            if (const UserFunction *s = classes.classSetter(cn, fname)) {
                classes.enforcePropSetAccess(cn, fname);
                Value callArgs[2] = {cur, rhsVal};
                auto r = classes.invokeClassMethod(*s, keel::ArrayRef<Value>(callArgs, 2),
                                                   s->returns.empty() ? 0u : 1u);
                if (!r.empty() && r[0].isObject())
                    return keel::move(r[0]);
                return cur;
            }
            classes.objectPropSet(cur, fname, rhsVal, env);
            return cur;
        }
        if (cur.isEmpty() || cur.isUnset())
            cur = structs::create(mr);
        if (!cur.isStruct())
            throw numkit::Error("Dot assignment requires a struct or object.");
        if (structs::isArray(cur)) {
            if (rhsVal.isCsl()) {
                if (cells::cslCount(rhsVal) != cur.numel())
                    throw numkit::Error("Number of items on left and right sides differ.");
                for (keel::usize i = 0; i < cur.numel(); ++i)
                    structs::setField(cur, i, fname, cells::cslAt(rhsVal, i));
            } else {
                structs::setFieldAll(cur, fname, rhsVal);
            }
        } else {
            structs::fieldMut(cur, fname) = rhsVal.isCsl() ? cells::cslAt(rhsVal, 0u) : rhsVal;
        }
        return cur;
    }

    Value subCell = extractSubsCell(subsVal, mr);
    const keel::usize nd = subCell.numel();
    if (kind == "{}") {
        if (cur.isObject()) {
            const BuiltinClass *cls = classes.findClass(objects::classNameRef(cur));
            if (cls) {
                if (const auto *bs = cls->methods.get("__brace_set")) {
                    keel::Array<Value> args(nd + 1u);
                    for (keel::usize i = 0; i < nd; ++i)
                        args[i] = cells::at(subCell, i);
                    args[nd] = rhsVal;
                    Value out[1];
                    CallContext ctx{&eng.facade, env};
                    (*bs)(cur, args.as_ref(), 0, keel::MutArrayRef<Value>(out, 1), ctx);
                    return cur;
                }
            }
            throw numkit::Error(
                keel::format("Brace assignment is not supported for class '{}'",
                             objects::classNameRef(cur)).c_str());
        }
        if (cur.isEmpty() || cur.isUnset())
            cur = cells::create(0, 0, mr);
        if (!cur.isCell())
            throw numkit::Error("Cell indexing requires a cell array.");
        if (nd == 1u) {
            const Value &idx = cells::at(subCell, 0);
            if (!idx.isLogical() && !isColonStr(idx) && idx.isScalar()) {
                const keel::usize i = checkedScalarIndex(idx.toScalar());
                if (i >= cur.numel())
                    cells::growTo(cur, &i, 1, mr);
                cells::atMut(cur, i) = rhsVal.isCsl() ? cells::cslAt(rhsVal, 0u) : rhsVal;
                return cur;
            }
            if (!idx.isLogical() && !isColonStr(idx)) {
                keel::usize maxLen = cur.numel();
                keel::ArenaTemp scratch = keel::get_scratch(mr);
                for (keel::f64 raw : coerce::viewDouble(idx, scratch)) {
                    const keel::usize pos = checkedScalarIndex(raw);
                    if (pos + 1u > maxLen)
                        maxLen = pos + 1u;
                }
                if (maxLen > cur.numel()) {
                    const keel::usize last = maxLen - 1u;
                    cells::growTo(cur, &last, 1, mr);
                }
            }
            auto ids = resolveIndices(idx, cur.numel());
            if (rhsVal.isCsl()) {
                if (cells::cslCount(rhsVal) != ids.size())
                    throw numkit::Error("Number of items on left and right sides differ.");
                for (keel::usize k = 0; k < ids.size(); ++k)
                    cells::atMut(cur, ids[k]) = cells::cslAt(rhsVal, k);
            } else {
                for (keel::usize pos : ids)
                    cells::atMut(cur, pos) = rhsVal;
            }
            return cur;
        }
        if (nd == 2u) {
            const keel::usize r = checkedScalarIndex(cells::at(subCell, 0).toScalar());
            const keel::usize c = checkedScalarIndex(cells::at(subCell, 1).toScalar());
            const keel::usize nr = cur.dims().rows(), nc = cur.dims().cols();
            if (r + 1u > nr || c + 1u > nc) {
                const keel::usize newR = keel::max(nr, r + 1u), newC = keel::max(nc, c + 1u);
                Value grown = cells::create(newR, newC, mr);
                for (keel::usize cc = 0; cc < nc; ++cc)
                    for (keel::usize rr = 0; rr < nr; ++rr)
                        cells::atMut(grown, cc * newR + rr) = cells::at(cur, cc * nr + rr);
                cur = keel::move(grown);
            }
            cells::atMut(cur, cur.dims().sub2ind(r, c)) = rhsVal.isCsl() ? cells::cslAt(rhsVal, 0u) : rhsVal;
            return cur;
        }
        keel::Array<keel::usize> coords(nd);
        for (keel::usize i = 0; i < nd; ++i)
            coords[i] = checkedScalarIndex(cells::at(subCell, i).toScalar());
        const keel::usize lin = cells::growTo(cur, coords.data(), keel::as<keel::i32>(nd), mr);
        cells::atMut(cur, lin) = rhsVal.isCsl() ? cells::cslAt(rhsVal, 0u) : rhsVal;
        return cur;
    }

    if (kind == "()") {
        if (classes.prepareObjectArrayStore(cur, rhsVal)) {
            keel::Array<keel::Array<keel::usize>> perDim(nd);
            for (keel::usize i = 0; i < nd; ++i) {
                const keel::usize dLen = (cur.isObject() && objects::count(cur) > 0u)
                    ? (nd == 1u ? objects::count(cur)
                                : (keel::as<keel::i32>(i) < cur.dims().ndim()
                                       ? cur.dims().dim(keel::as<keel::i32>(i))
                                       : 1u))
                    : 0u;
                perDim[i] = resolveSubsForDim(cells::at(subCell, i), dLen, true);
            }
            classes.objectStoreSlice(cur, perDim.as_ref(), rhsVal, env);
            return cur;
        }
        if (nd == 1u) {
            if (isColonStr(cells::at(subCell, 0))) {
                const keel::usize n = cur.numel();
                indexSet(cur, nullptr, n, rhsVal);
            } else {
                indexSet1D(cur, cells::at(subCell, 0), rhsVal, mr);
            }
            return cur;
        }
        if (nd == 2u) {
            auto rids = resolveSubsForDim(cells::at(subCell, 0), cur.dims().rows(), true);
            auto cids = resolveSubsForDim(cells::at(subCell, 1), cur.dims().cols(), true);
            indexSet2D(cur, rids.data(), rids.size(), cids.data(), cids.size(), rhsVal);
            return cur;
        }
        keel::Array<keel::Array<keel::usize>> lists;
        lists.reserve(nd);
        keel::Array<const keel::usize *> ptrs(nd);
        keel::Array<keel::usize> counts(nd);
        for (keel::usize i = 0; i < nd; ++i) {
            const keel::usize lim = (keel::as<keel::i32>(i) < cur.dims().ndim())
                                        ? cur.dims().dim(keel::as<keel::i32>(i))
                                        : 1u;
            lists.push_back(resolveSubsForDim(cells::at(subCell, i), lim, true));
            ptrs[i] = lists.back().data();
            counts[i] = lists.back().size();
        }
        indexSetND(cur, ptrs.data(), counts.data(), keel::as<keel::i32>(nd), rhsVal);
        return cur;
    }

    throw numkit::Error("Invalid subscript type (expected '.', '()', or '{}').");
}

} // namespace

bool ClassSystem::shouldBypassCustomSubs(keel::StringRef className) const
{
    if (state_.builtinBypassDepth > 0)
        return true;
    const keel::StringRef active = currentClassCtx();
    return !active.empty() && active == className;
}

const BytecodeChunk *ClassSystem::resolveSubsStructChunk(const Value &self, const Value &S,
                                                         bool isAssign, const Value &rhsVal,
                                                         keel::String &ownerClassOut,
                                                         keel::Array<Value> &argsOut)
{
    if (!self.isObject())
        return nullptr;
    const keel::StringRef cn = objects::classNameRef(self);
    if (shouldBypassCustomSubs(cn))
        return nullptr;
    const BuiltinClass *cls = findClass(cn);
    const keel::StringRef mname = isAssign ? "subsasgn" : "subsref";
    if (!cls || !(isAssign ? cls->subsasgn : cls->subsref))
        return nullptr;
    const auto *mfp = cls->methodFns.get(mname);
    if (!mfp)
        return nullptr;
    const BytecodeChunk *cc = ensureClassMethodChunk(**mfp);
    if (!cc)
        return nullptr;
    argsOut.clear();
    argsOut.reserve(isAssign ? 3u : 2u);
    argsOut.push_back(self);
    argsOut.push_back(S);
    if (isAssign)
        argsOut.push_back(rhsVal);
    ownerClassOut.assign((*mfp)->ownerClass.empty() ? cn : (*mfp)->ownerClass.as_ref());
    return cc;
}

keel::Array<Value> ClassSystem::evalSubsrefChain(const Value &obj, const Value &S, keel::usize nout,
                                                  bool bypassCustom, Environment *env)
{
    keel::Allocator *mr = eng_.mr;
    if (!S.isStruct() || S.numel() == 0u) {
        keel::Array<Value> r;
        r.push_back(obj);
        return r;
    }
    const keel::usize K = S.numel();
    const bool bypassFirst = bypassCustom || shouldBypassCustomSubs(
        obj.isObject() ? objects::classNameRef(obj) : keel::StringRef{});
    if (!bypassFirst && obj.isObject()) {
        if (const BuiltinClass *cls = findClass(objects::classNameRef(obj)); cls && cls->subsref) {
            const keel::usize callNout = keel::max<keel::usize>(nout, 1u);
            if (const auto *mfp = cls->methodFns.get("subsref")) {
                Value callArgs[2] = {obj, S};
                auto r = invokeClassMethod(**mfp, keel::ArrayRef<Value>(callArgs, 2), callNout);
                keel::Array<Value> outs(callNout);
                for (keel::usize i = 0; i < r.size() && i < callNout; ++i)
                    outs[i] = keel::move(r[i]);
                return outs;
            }
            if (getStructSubField(S, 0u, "type").asStringRef() == "()") {
                Value subCell = extractSubsCell(getStructSubField(S, 0u, "subs"), mr);
                keel::Array<Value> margs(subCell.numel());
                for (keel::usize i = 0; i < subCell.numel(); ++i)
                    margs[i] = cells::at(subCell, i);
                keel::Array<Value> outs(callNout);
                Value self = obj;
                CallContext ctx{&eng_.facade, env};
                cls->subsref(self, margs.as_ref(), callNout, outs.as_mut_ref(), ctx);
                if (K == 1u)
                    return outs;
                Value tail = structs::createArray(1u, K - 1u, mr);
                for (keel::usize r = 0; r < K - 1u; ++r) {
                    structs::setField(tail, r, "type", getStructSubField(S, 1u + r, "type"));
                    structs::setField(tail, r, "subs", getStructSubField(S, 1u + r, "subs"));
                }
                return evalSubsrefChain(outs[0], tail, callNout, /*bypassCustom=*/false, env);
            }
        }
    }

    Value cur = obj;
    bool lastWasCsl = false;
    keel::usize idx = 0u;
    while (idx < K) {
        const Value typeV = getStructSubField(S, idx, "type");
        const Value subsV = getStructSubField(S, idx, "subs");
        const keel::StringRef kind = typeV.asStringRef();

        // Check custom subsref for nested object encountered mid-chain (when not bypassed).
        if (idx > 0u && !bypassCustom && cur.isObject() && !shouldBypassCustomSubs(objects::classNameRef(cur))) {
            if (const BuiltinClass *cls = findClass(objects::classNameRef(cur)); cls && cls->subsref) {
                Value rem = structs::createArray(1, K - idx, mr);
                for (keel::usize r = 0; r < K - idx; ++r) {
                    structs::setField(rem, r, "type", getStructSubField(S, idx + r, "type"));
                    structs::setField(rem, r, "subs", getStructSubField(S, idx + r, "subs"));
                }
                const keel::usize callNout = keel::max<keel::usize>(nout, 1u);
                if (const auto *mfp = cls->methodFns.get("subsref")) {
                    Value callArgs[2] = {cur, rem};
                    auto r = invokeClassMethod(**mfp, keel::ArrayRef<Value>(callArgs, 2), callNout);
                    keel::Array<Value> outs(callNout);
                    for (keel::usize i = 0; i < r.size() && i < callNout; ++i)
                        outs[i] = keel::move(r[i]);
                    return outs;
                }
                if (kind == "()") {
                    Value subCell = extractSubsCell(subsV, mr);
                    keel::Array<Value> margs(subCell.numel());
                    for (keel::usize i = 0; i < subCell.numel(); ++i)
                        margs[i] = cells::at(subCell, i);
                    keel::Array<Value> outs(callNout);
                    CallContext ctx{&eng_.facade, env};
                    cls->subsref(cur, margs.as_ref(), callNout, outs.as_mut_ref(), ctx);
                    if (idx + 1u == K)
                        return outs;
                    cur = keel::move(outs[0]);
                    lastWasCsl = false;
                    ++idx;
                    continue;
                }
            }
        }

        // Builtin `obj.method(args...)`: S(idx)='.' name, S(idx+1)='()' {args...} on scalar object method.
        if (kind == "." && cur.isObject() && idx + 1u < K
            && getStructSubField(S, idx + 1u, "type").asStringRef() == "()") {
            const keel::StringRef mname = subsV.asStringRef();
            const BuiltinClass *cls = findClass(objects::classNameRef(cur));
            const bool isProp = cls && hasClassProp(*cls, mname);
            if (cls && !isProp && cls->methods.contains(mname)) {
                Value callSubs = extractSubsCell(getStructSubField(S, idx + 1u, "subs"), mr);
                keel::Array<Value> margs(callSubs.numel());
                for (keel::usize ai = 0; ai < callSubs.numel(); ++ai)
                    margs[ai] = cells::at(callSubs, ai);
                const keel::usize callNout = (idx + 2u == K) ? keel::max<keel::usize>(nout, 1u) : 1u;
                keel::Array<Value> mouts(callNout);
                CallContext ctx{&eng_.facade, env};
                (*cls->methods.get(mname))(cur, margs.as_ref(), callNout, mouts.as_mut_ref(), ctx);
                if (idx + 2u == K)
                    return mouts;
                cur = keel::move(mouts[0]);
                lastWasCsl = false;
                idx += 2u;
                continue;
            }
        }

        cur = builtinSubsrefOne(cur, kind, subsV, lastWasCsl, *this, env);
        ++idx;
        if (idx < K && lastWasCsl && cur.isCsl())
            cur = cells::collapseCsl(keel::move(cur));
    }

    if (lastWasCsl && cur.isCsl()) {
        if (cells::cslCount(cur) < nout)
            throw numkit::Error("Too many output arguments.");
        const keel::usize emitN = keel::max<keel::usize>(nout, 1u);
        keel::Array<Value> res;
        res.reserve(keel::min(emitN, cells::cslCount(cur)));
        for (keel::usize i = 0; i < emitN && i < cells::cslCount(cur); ++i)
            res.push_back(cells::cslAt(cur, i));
        return res;
    }
    keel::Array<Value> res;
    res.push_back(keel::move(cur));
    return res;
}

Value ClassSystem::evalSubsasgnChain(Value obj, const Value &S, const Value &rhsVal,
                                     bool bypassCustom, Environment *env)
{
    if (!S.isStruct() || S.numel() == 0u)
        return rhsVal;
    const keel::usize K = S.numel();

    auto recurseAt = [&](auto &selfRef, Value cur, keel::usize sIdx, bool bypassThis) -> Value {
        if (!bypassThis && cur.isObject() && !shouldBypassCustomSubs(objects::classNameRef(cur))) {
            if (const BuiltinClass *cls = findClass(objects::classNameRef(cur)); cls && cls->subsasgn) {
                keel::Allocator *mr = eng_.mr;
                Value rem = structs::createArray(1, K - sIdx, mr);
                for (keel::usize r = 0; r < K - sIdx; ++r) {
                    structs::setField(rem, r, "type", getStructSubField(S, sIdx + r, "type"));
                    structs::setField(rem, r, "subs", getStructSubField(S, sIdx + r, "subs"));
                }
                if (const auto *mfp = cls->methodFns.get("subsasgn")) {
                    Value callArgs[3] = {cur, rem, rhsVal};
                    auto res = invokeClassMethod(**mfp, keel::ArrayRef<Value>(callArgs, 3), 1u);
                    return (!res.empty() && res[0].isObject()) ? keel::move(res[0]) : keel::move(cur);
                }
                if (getStructSubField(S, sIdx, "type").asStringRef() == "()") {
                    Value subCell = extractSubsCell(getStructSubField(S, sIdx, "subs"), mr);
                    Value leafVal = rhsVal;
                    if (sIdx + 1u < K) {
                        bool dummyCsl = false;
                        Value child = builtinSubsrefOne(cur, "()", getStructSubField(S, sIdx, "subs"),
                                                      dummyCsl, *this, env);
                        if (dummyCsl && child.isCsl())
                            child = cells::collapseCsl(keel::move(child));
                        leafVal = selfRef(selfRef, keel::move(child), sIdx + 1u, false);
                    }
                    keel::Array<Value> aargs(subCell.numel() + 1u);
                    for (keel::usize i = 0; i < subCell.numel(); ++i)
                        aargs[i] = cells::at(subCell, i);
                    aargs[subCell.numel()] = leafVal;
                    Value out[1];
                    CallContext ctx{&eng_.facade, env};
                    cls->subsasgn(cur, aargs.as_ref(), 1, keel::MutArrayRef<Value>(out, 1), ctx);
                    return keel::move(cur);
                }
            }
        }
        const Value typeV = getStructSubField(S, sIdx, "type");
        const Value subsV = getStructSubField(S, sIdx, "subs");
        const keel::StringRef kind = typeV.asStringRef();
        if (sIdx + 1u >= K)
            return builtinSubsasgnOne(keel::move(cur), kind, subsV, rhsVal, *this, env);

        bool dummyCsl = false;
        Value child = builtinSubsrefOne(cur, kind, subsV, dummyCsl, *this, env);
        if (dummyCsl && child.isCsl())
            child = cells::collapseCsl(keel::move(child));
        child = selfRef(selfRef, keel::move(child), sIdx + 1u, false);
        return builtinSubsasgnOne(keel::move(cur), kind, subsV, child, *this, env);
    };

    const bool bypassFirst = bypassCustom || shouldBypassCustomSubs(
        obj.isObject() ? objects::classNameRef(obj) : keel::StringRef{});
    return recurseAt(recurseAt, keel::move(obj), 0u, bypassFirst);
}

keel::usize ClassSystem::evalNumArgsFromSubscript(const Value &obj, const Value &S, const Value &ctxArg,
                                                  bool bypassCustom, Environment *env)
{
    if (!bypassCustom && obj.isObject() && !shouldBypassCustomSubs(objects::classNameRef(obj))) {
        if (const BuiltinClass *cls = findClass(objects::classNameRef(obj))) {
            if (const auto *m = cls->methods.get("numArgumentsFromSubscript")) {
                Value self = obj;
                Value args[2] = {S, ctxArg};
                Value out[1];
                CallContext ctx{&eng_.facade, env};
                (*m)(self, keel::ArrayRef<Value>(args, 2), 1, keel::MutArrayRef<Value>(out, 1), ctx);
                if (!out[0].isUnset() && !out[0].isEmpty())
                    return keel::as<keel::usize>(keel::max<keel::i64>(0, keel::round_i64(out[0].toScalar())));
            }
        }
    }
    if (!S.isStruct() || S.numel() == 0u)
        return 1u;
    const Value typeV = getStructSubField(S, 0u, "type");
    const Value subsV = getStructSubField(S, 0u, "subs");
    const keel::StringRef kind = typeV.asStringRef();
    if (kind == "{}") {
        if (!obj.isCell())
            return 1u;
        Value subCell = extractSubsCell(subsV, eng_.mr);
        if (subCell.numel() == 1u) {
            auto ids = resolveSubsForDim(cells::at(subCell, 0), obj.numel(), false);
            return ids.size();
        }
        if (subCell.numel() == 2u) {
            auto rids = resolveSubsForDim(cells::at(subCell, 0), obj.dims().rows(), false);
            auto cids = resolveSubsForDim(cells::at(subCell, 1), obj.dims().cols(), false);
            return rids.size() * cids.size();
        }
        return 1u;
    }
    if (kind == ".") {
        if (obj.isStruct())
            return obj.numel();
        if (obj.isObject())
            return objects::count(obj);
        return 1u;
    }
    return 1u;
}

} // namespace numkit
