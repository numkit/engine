// src/engine/nk_vm_static_fns.cpp
// .nk static type methods (f64.parse, i64.parse, str.fromUtf8, str.join, list.from, mat.row/col/fill)
// and matrix geometry helpers (repmat, droprows, dropcols, stack, blockmat).
#include "engine/nk_vm.hpp"

#include <keel/format.h>
#include <keel/number.h>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

ValueType scalarVtForStatic(NkTypeId id) noexcept
{
    switch (id) {
    case kNkTypeBool: return ValueType::LOGICAL;
    case kNkTypeI8:   return ValueType::INT8;
    case kNkTypeI16:  return ValueType::INT16;
    case kNkTypeI32:  return ValueType::INT32;
    case kNkTypeI64:  return ValueType::INT64;
    case kNkTypeU8:   return ValueType::UINT8;
    case kNkTypeU16:  return ValueType::UINT16;
    case kNkTypeU32:  return ValueType::UINT32;
    case kNkTypeU64:  return ValueType::UINT64;
    case kNkTypeF32:  return ValueType::SINGLE;
    case kNkTypeC32:  return ValueType::COMPLEX_SINGLE;
    case kNkTypeC64:  return ValueType::COMPLEX;
    default:          return ValueType::DOUBLE;
    }
}

void collectSeqValues(const Value &src, keel::Array<Value> &out)
{
    if (const auto *bp = nkTryPayload(src)) {
        if (bp->nkTag() == NkPayloadTag::List) {
            out = static_cast<const NkListPayload *>(bp)->storage->items.clone();
            return;
        }
        if (bp->nkTag() == NkPayloadTag::Range) {
            const auto *rp = static_cast<const NkRangePayload *>(bp);
            for (keel::i64 k = 1; k <= rp->len; ++k) out.push_back(rp->at1Based(k));
            return;
        }
        if (bp->nkTag() == NkPayloadTag::Iter) {
            auto *cur = static_cast<const NkIterPayload *>(bp)->cursor.get();
            while (true) {
                Value nv = cur->next();
                if (nv.isNone()) break;
                out.push_back(nv);
            }
            return;
        }
        if (bp->nkTag() == NkPayloadTag::BoxedMat) {
            out = static_cast<const NkBoxedMatPayload *>(bp)->buf->elems.clone();
            return;
        }
    }
    for (keel::usize i = 0u; i < src.numel(); ++i) out.push_back(nkGetElem(src, i));
}

} // namespace

bool NkVm::tryCallStaticBuiltin(keel::StringRef name, NkTypeId typeArg,
                                keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> /*argNames*/,
                                keel::u32 /*nRequested*/, keel::Array<Value> &out)
{
    if (name == "f64.parse" && !args.empty()) {
        const keel::String s = args[0].toString();
        const keel::StringRef tr = s.as_ref().trim();
        if (tr.empty()) { out.push_back(Value::none()); return true; }
        auto pr = keel::parse_f64(tr);
        out.push_back(pr.is_ok() ? Value::scalar(pr.value()) : Value::none());
        return true;
    }
    if (name == "i64.parse" && !args.empty()) {
        const keel::String s = args[0].toString();
        keel::StringRef tr = s.as_ref().trim();
        keel::i64 base = (args.size() >= 2u) ? nkRequireI64Index(args[1], "i64.parse") : 10;
        if (tr.empty() || base < 2 || base > 36) { out.push_back(Value::none()); return true; }
        bool neg = false;
        if (tr[0] == '-' || tr[0] == '+') { neg = (tr[0] == '-'); tr.remove_prefix(1u); }
        if (tr.empty()) { out.push_back(Value::none()); return true; }
        const keel::u64 maxMag = neg ? 9223372036854775808ULL : 9223372036854775807ULL;
        const keel::u64 ub = keel::as<keel::u64>(base);
        keel::u64 acc = 0ULL;
        for (char c : tr) {
            keel::u64 d = 36ULL;
            if (c >= '0' && c <= '9') d = keel::as<keel::u64>(c - '0');
            else if (c >= 'a' && c <= 'z') d = keel::as<keel::u64>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'Z') d = keel::as<keel::u64>(c - 'A' + 10);
            if (d >= ub || acc > (maxMag - d) / ub) { out.push_back(Value::none()); return true; }
            acc = acc * ub + d;
        }
        out.push_back(Value::intScalar(neg ? keel::as<keel::i64>(0ULL - acc) : keel::as<keel::i64>(acc)));
        return true;
    }
    if (name == "str.fromUtf8" && !args.empty()) {
        keel::String bytes;
        for (keel::usize i = 0u; i < args[0].numel(); ++i)
            bytes.push_back(keel::as<char>(keel::as<keel::u8>(nkReadU64(nkGetElem(args[0], i)))));
        for (keel::usize i = 0u; i < bytes.size(); ) {
            const keel::u8 b = keel::as<keel::u8>(bytes[i]);
            keel::usize need = (b < 0x80u) ? 1u : ((b & 0xE0u) == 0xC0u) ? 2u : ((b & 0xF0u) == 0xE0u) ? 3u : ((b & 0xF8u) == 0xF0u) ? 4u : 0u;
            if (need == 0u || i + need > bytes.size()) throw Error("Invalid UTF-8 byte sequence", 0, 0, "", "", "nk:invalid_utf8");
            for (keel::usize k = 1u; k < need; ++k)
                if ((keel::as<keel::u8>(bytes[i + k]) & 0xC0u) != 0x80u) throw Error("Invalid UTF-8 byte sequence", 0, 0, "", "", "nk:invalid_utf8");
            i += need;
        }
        out.push_back(nkMakeStr(bytes));
        return true;
    }
    if (name == "str.join" && args.size() >= 2u) {
        const auto *lp = nkTryPayload(args[0]);
        if (!lp || lp->nkTag() != NkPayloadTag::List) { out.push_back(nkMakeStr("")); return true; }
        const auto &items = static_cast<const NkListPayload *>(lp)->storage->items;
        const keel::String sep = args[1].toString();
        keel::String res;
        for (keel::usize i = 0u; i < items.size(); ++i) {
            if (i > 0u) res.append(sep);
            res.append(items[i].toString());
        }
        out.push_back(nkMakeStr(res));
        return true;
    }
    if (name == "list.from" && !args.empty()) {
        keel::Array<Value> items;
        collectSeqValues(args[0], items);
        out.push_back(makeNkList(typeArg != kNkTypeInvalid ? typeArg : kNkTypeAny, keel::move(items)));
        return true;
    }
    if ((name == "mat.row" || name == "mat.col") && !args.empty()) {
        keel::Array<Value> vals;
        collectSeqValues(args[0], vals);
        const bool isRow = (name == "mat.row");
        const keel::usize n = vals.size();
        const keel::usize r = isRow ? 1u : n, c = isRow ? n : 1u;
        const ValueType vt = (typeArg != kNkTypeInvalid) ? scalarVtForStatic(typeArg)
            : (n > 0u ? vals[0].type() : ValueType::DOUBLE);
        if (n > 0u && nkTryPayload(vals[0]) != nullptr) {
            const keel::usize d[2] = {r, c};
            out.push_back(makeNkBoxedMat(kNkTypeAny, "any", keel::ArrayRef<keel::usize>(d, 2), 2u, keel::move(vals)));
            return true;
        }
        Value m = Value::nkMatrixUninit(r, c, vt);
        for (keel::usize i = 0u; i < n; ++i) nkSetElem(m, i, vals[i]);
        out.push_back(keel::move(m));
        return true;
    }
    if (name == "mat.fill" && args.size() >= 3u) {
        const keel::usize rows = keel::as<keel::usize>(keel::max<keel::i64>(0, nkRequireI64Index(args[0], "mat.fill")));
        const keel::usize cols = keel::as<keel::usize>(keel::max<keel::i64>(0, nkRequireI64Index(args[1], "mat.fill")));
        keel::Array<Value> elems;
        elems.resize(rows * cols);
        for (keel::usize c = 0u; c < cols; ++c) {
            for (keel::usize r = 0u; r < rows; ++r) {
                Value cbArgs[2] = {Value::intScalar(keel::as<keel::i64>(r + 1u)), Value::intScalar(keel::as<keel::i64>(c + 1u))};
                auto res = invokeValueSync(args[2], keel::ArrayRef<Value>(cbArgs, 2), 1u);
                elems[r + c * rows] = res.empty() ? Value::none() : res[0];
            }
        }
        const bool dense = (rows * cols > 0u) && !elems[0].isObject() && !elems[0].isNone();
        if (dense) {
            const ValueType vt = (typeArg != kNkTypeInvalid) ? scalarVtForStatic(typeArg) : elems[0].type();
            Value m = Value::nkMatrixUninit(rows, cols, vt);
            for (keel::usize i = 0u; i < elems.size(); ++i) nkSetElem(m, i, elems[i]);
            out.push_back(keel::move(m));
            return true;
        }
        const keel::usize d[2] = {rows, cols};
        out.push_back(makeNkBoxedMat(typeArg != kNkTypeInvalid ? typeArg : kNkTypeAny, "any",
                                     keel::ArrayRef<keel::usize>(d, 2), 2u, keel::move(elems)));
        return true;
    }
    if (name == "repmat" && args.size() >= 2u) {
        const Value &src = args[0];
        const keel::usize repR = keel::as<keel::usize>(keel::max<keel::i64>(0, nkRequireI64Index(args[1], "repmat")));
        const keel::usize repC = args.size() >= 3u ? keel::as<keel::usize>(keel::max<keel::i64>(0, nkRequireI64Index(args[2], "repmat"))) : repR;
        const keel::usize sr = src.dims().rows(), sc = src.dims().cols();
        Value res = Value::nkMatrixUninit(sr * repR, sc * repC, src.type());
        for (keel::usize c = 0u; c < sc * repC; ++c)
            for (keel::usize r = 0u; r < sr * repR; ++r)
                nkSetElem(res, r + c * (sr * repR), nkGetElem(src, (r % sr) + (c % sc) * sr));
        out.push_back(keel::move(res));
        return true;
    }
    if ((name == "droprows" || name == "dropcols") && args.size() >= 2u) {
        const Value &src = args[0];
        const bool isRow = (name == "droprows");
        const keel::usize sr = src.dims().rows(), sc = src.dims().cols();
        const keel::usize dropIdx = keel::as<keel::usize>(nkRequireI64Index(args[1], name) - 1);
        const keel::usize nr = isRow ? (sr > 0u ? sr - 1u : 0u) : sr;
        const keel::usize nc = isRow ? sc : (sc > 0u ? sc - 1u : 0u);
        Value res = Value::nkMatrixUninit(nr, nc, src.type());
        keel::usize dc = 0u;
        for (keel::usize c = 0u; c < sc; ++c) {
            if (!isRow && c == dropIdx) continue;
            keel::usize dr = 0u;
            for (keel::usize r = 0u; r < sr; ++r) {
                if (isRow && r == dropIdx) continue;
                nkSetElem(res, dr + dc * nr, nkGetElem(src, r + c * sr));
                ++dr;
            }
            ++dc;
        }
        out.push_back(keel::move(res));
        return true;
    }
    if (name == "stack" && !args.empty()) {
        keel::Array<Value> items;
        collectSeqValues(args[0], items);
        if (items.empty()) { out.push_back(Value::nkMatrix(0u, 0u, ValueType::DOUBLE)); return true; }
        const Value &first = items[0];
        const keel::usize n = items.size();
        const keel::usize mr = first.dims().rows(), mc = first.dims().cols();
        const keel::usize dims[3] = {mr, mc, n};
        Value res = Value::nkMatrixUninit(nkMakeDims(keel::ArrayRef<keel::usize>(dims, 3)), first.type(), 3u);
        const keel::usize sliceN = mr * mc;
        for (keel::usize k = 0u; k < n; ++k)
            for (keel::usize i = 0u; i < sliceN; ++i)
                nkSetElem(res, i + k * sliceN, nkGetElem(items[k], i));
        out.push_back(keel::move(res));
        return true;
    }
    if (name == "blockmat" && !args.empty()) {
        const auto *bp = nkTryPayload(args[0]);
        if (!bp || bp->nkTag() != NkPayloadTag::BoxedMat) { out.push_back(args[0]); return true; }
        const auto *bm = static_cast<const NkBoxedMatPayload *>(bp);
        const keel::usize br = bm->dim(0), bc = bm->dim(1);
        keel::usize totalR = 0u, totalC = 0u;
        for (keel::usize r = 0u; r < br; ++r) totalR += bm->buf->elems[r].dims().rows();
        for (keel::usize c = 0u; c < bc; ++c) totalC += bm->buf->elems[c * br].dims().cols();
        const ValueType vt = bm->numel() > 0u ? bm->buf->elems[0].type() : ValueType::DOUBLE;
        Value res = Value::nkMatrixUninit(totalR, totalC, vt);
        keel::usize cOff = 0u;
        for (keel::usize c = 0u; c < bc; ++c) {
            keel::usize rOff = 0u;
            keel::usize cw = 0u;
            for (keel::usize r = 0u; r < br; ++r) {
                const Value &blk = bm->buf->elems[r + c * br];
                const keel::usize bh = blk.dims().rows(), bw = blk.dims().cols();
                cw = bw;
                for (keel::usize cc = 0u; cc < bw; ++cc)
                    for (keel::usize rr = 0u; rr < bh; ++rr)
                        nkSetElem(res, (rOff + rr) + (cOff + cc) * totalR, nkGetElem(blk, rr + cc * bh));
                rOff += bh;
            }
            cOff += cw;
        }
        out.push_back(keel::move(res));
        return true;
    }
    return false;
}

} // namespace numkit
