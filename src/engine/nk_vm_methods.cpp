// src/engine/nk_vm_methods.cpp
// Core .nk instance/static methods (str, list, dict, range, iter, io.File, struct methods).
#include "engine/nk_vm.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"

#include <keel/format.h>
#include <keel/number.h>
#include <keel/utf8.h>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

keel::usize countUtf8Chars(keel::StringRef s) noexcept
{
    keel::usize cnt = 0u;
    for (keel::usize i = 0u; i < s.size(); ++i) {
        if ((keel::as<keel::u8>(s[i]) & 0xC0u) != 0x80u) ++cnt;
    }
    return cnt;
}

bool isValidUtf8(keel::StringRef s) noexcept
{
    for (keel::usize i = 0u; i < s.size(); ) {
        const keel::u8 b = keel::as<keel::u8>(s[i]);
        keel::usize need = 0u;
        if (b < 0x80u) need = 1u;
        else if ((b & 0xE0u) == 0xC0u) need = 2u;
        else if ((b & 0xF0u) == 0xE0u) need = 3u;
        else if ((b & 0xF8u) == 0xF0u) need = 4u;
        else return false;
        if (i + need > s.size()) return false;
        for (keel::usize k = 1u; k < need; ++k)
            if ((keel::as<keel::u8>(s[i + k]) & 0xC0u) != 0x80u) return false;
        i += need;
    }
    return true;
}

keel::String toAsciiCase(keel::StringRef s, bool upper)
{
    keel::String out;
    out.reserve(s.size());
    for (char ch : s) {
        if (upper && ch >= 'a' && ch <= 'z') out.push_back(keel::as<char>(ch - 32));
        else if (!upper && ch >= 'A' && ch <= 'Z') out.push_back(keel::as<char>(ch + 32));
        else out.push_back(ch);
    }
    return out;
}

} // namespace

keel::Array<Value> NkVm::callMethod(Value &self, keel::StringRef method,
                                    keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                    keel::u32 nRequested, NkTypeId typeArg)
{
    keel::Array<Value> out;
    auto ret1 = [&](Value v) { out.push_back(keel::move(v)); return keel::move(out); };

    // Struct methods compiled into NkCompiledProgram
    if (const auto *bp = nkTryPayload(self)) {
        if (bp->nkTag() == NkPayloadTag::UiCanvas)
            return callUiCanvasMethod(self, method, args, argNames);
        if (bp->nkTag() == NkPayloadTag::TaskHandle || bp->nkTag() == NkPayloadTag::TaskChannel
            || bp->nkTag() == NkPayloadTag::TaskMutex)
            return callTaskMethod(self, method, args, argNames, nRequested);
        if (bp->nkTag() == NkPayloadTag::FfiLib || bp->nkTag() == NkPayloadTag::FfiCallback)
            return callFfiMethod(self, method, typeArg, args, argNames, nRequested);
        if (bp->nkTag() == NkPayloadTag::Struct) {
            const auto *sp = static_cast<const NkStructPayload *>(bp);
            if (prog_) {
                const keel::u64 key = (keel::as<keel::u64>(sp->typeId) << 32)
                    | (keel::fnv1a64_chars(method.data(), method.size()) & 0xFFFFFFFFULL);
                if (const keel::u32 *cid = prog_->methodChunks.get(key)) {
                    keel::Array<Value> fullArgs;
                    fullArgs.reserve(1u + args.size());
                    fullArgs.push_back(self);
                    for (const auto &a : args) fullArgs.push_back(a);
                    return invokeChunkSync(*prog_, *cid, fullArgs.as_ref(), nRequested);
                }
            }
        }
        if (bp->nkTag() == NkPayloadTag::List) {
            const auto *lpConst = static_cast<const NkListPayload *>(bp);
            if (method == "push" && !args.empty()) {
                lpConst->ensureUnpinned("push");
                static_cast<NkListPayload *>(nkTryPayloadMut(self))->push(args[0]);
                return out;
            }
            if (method == "pop") {
                lpConst->ensureUnpinned("pop");
                return ret1(static_cast<NkListPayload *>(nkTryPayloadMut(self))->pop());
            }
            if (method == "insert" && args.size() >= 2u) {
                lpConst->ensureUnpinned("insert");
                static_cast<NkListPayload *>(nkTryPayloadMut(self))->insert(nkRequireI64Index(args[0], "list.insert"), args[1]);
                return out;
            }
            if (method == "removeAt" && !args.empty()) {
                lpConst->ensureUnpinned("removeAt");
                return ret1(static_cast<NkListPayload *>(nkTryPayloadMut(self))->removeAt(nkRequireI64Index(args[0], "list.removeAt")));
            }
            if (method == "swap" && args.size() >= 2u) {
                static_cast<NkListPayload *>(nkTryPayloadMut(self))->swap(
                    nkRequireI64Index(args[0], "list.swap"), nkRequireI64Index(args[1], "list.swap"));
                return out;
            }
            if (method == "clear") {
                lpConst->ensureUnpinned("clear");
                static_cast<NkListPayload *>(nkTryPayloadMut(self))->clear();
                return out;
            }
        }
        if (bp->nkTag() == NkPayloadTag::Dict) {
            const auto *dp = static_cast<const NkDictPayload *>(bp);
            if (method == "get" && !args.empty()) return ret1(dp->getOpt(args[0]));
            if (method == "getOr" && args.size() >= 2u) {
                const Value v = dp->getOpt(args[0]);
                return ret1(v.isNone() ? args[1] : v);
            }
            if (method == "has" && !args.empty()) return ret1(Value::logicalScalar(dp->has(args[0])));
            if (method == "remove" && !args.empty()) {
                if (dp->storage && dp->storage->borrowPinCount > 0u)
                    throw Error("Cannot remove key from dict while an element is borrowed via '&'",
                                0, 0, "", "", "nk:pinned_container_mutation");
                return ret1(Value::logicalScalar(static_cast<NkDictPayload *>(nkTryPayloadMut(self))->remove(args[0])));
            }
            if (method == "clear") {
                if (dp->storage && dp->storage->borrowPinCount > 0u)
                    throw Error("Cannot clear dict while an element is borrowed via '&'",
                                0, 0, "", "", "nk:pinned_container_mutation");
                static_cast<NkDictPayload *>(nkTryPayloadMut(self))->clear();
                return out;
            }
            if (method == "keys") return ret1(dp->keys());
            if (method == "values") return ret1(dp->values());
        }
        if (bp->nkTag() == NkPayloadTag::Range) {
            if (method == "toMat") return ret1(static_cast<const NkRangePayload *>(bp)->toMat());
        }
        if (bp->nkTag() == NkPayloadTag::Enum) {
            if (method == "value") return ret1(static_cast<const NkEnumPayload *>(bp)->underlyingValue());
        }
        if (bp->nkTag() == NkPayloadTag::Iter) {
            if (method == "next") return ret1(static_cast<const NkIterPayload *>(bp)->cursor->next());
        }
        if (bp->nkTag() == NkPayloadTag::IoFile) {
            auto *fp = static_cast<const NkIoFilePayload *>(bp);
            if (method == "close") { if (fp->file) fp->file->close(); return out; }
            if (method == "flush") { if (fp->file) fp->file->flushToDisk(); return out; }
            if (method == "read") {
                if (!fp->file || !fp->file->isOpen)
                    throw Error("File is closed", 0, 0, "", "", "nk:io_closed");
                if (fp->file->binary) {
                    const keel::usize n = fp->file->readBuf.size() - fp->file->readPos;
                    Value m = Value::nkMatrixUninit(1u, n, ValueType::UINT8);
                    for (keel::usize i = 0u; i < n; ++i)
                        nkSetElem(m, i, Value::intScalar(keel::as<keel::u8>(fp->file->readBuf[fp->file->readPos + i])));
                    fp->file->readPos = fp->file->readBuf.size();
                    return ret1(m);
                }
                const keel::StringRef rem = fp->file->readBuf.as_ref().substr(fp->file->readPos);
                fp->file->readPos = fp->file->readBuf.size();
                return ret1(nkMakeStr(rem));
            }
            if (method == "write" && !args.empty()) {
                if (!fp->file || !fp->file->isOpen)
                    throw Error("File is closed", 0, 0, "", "", "nk:io_closed");
                if (args[0].isText()) fp->file->writeBuf.append(args[0].toString());
                else {
                    for (keel::usize i = 0u; i < args[0].numel(); ++i)
                        fp->file->writeBuf.push_back(keel::as<char>(keel::as<keel::u8>(nkReadU64(nkGetElem(args[0], i)))));
                }
                fp->file->dirty = true;
                return out;
            }
            if (method == "lines") {
                auto cur = keel::make_arc<NkIterCursor>();
                cur->kind = NkIterKind::FileLines;
                cur->text = fp->file ? fp->file->readBuf.clone() : keel::String{};
                return ret1(makeNkIter(kNkTypeStr, keel::move(cur)));
            }
        }
    }

    // String instance methods
    if (self.isText() && !self.isNkMatrix()) {
        const keel::String s = self.toString();
        if (method == "byteLen") return ret1(Value::intScalar(keel::as<keel::i64>(s.size())));
        if (method == "charLen") return ret1(Value::intScalar(keel::as<keel::i64>(countUtf8Chars(s.as_ref()))));
        if (method == "bytes") {
            Value m = Value::nkMatrixUninit(1u, s.size(), ValueType::UINT8);
            for (keel::usize i = 0u; i < s.size(); ++i) nkSetElem(m, i, Value::intScalar(keel::as<keel::u8>(s[i])));
            return ret1(m);
        }
        if (method == "chars" || method == "charIndices") {
            auto cur = keel::make_arc<NkIterCursor>();
            cur->kind = (method == "chars") ? NkIterKind::Utf8Chars : NkIterKind::Utf8CharIndices;
            cur->text = s.clone();
            return ret1(makeNkIter(method == "chars" ? kNkTypeStr : kNkTypeI64, keel::move(cur)));
        }
        if (method == "trim") return ret1(nkMakeStr(s.as_ref().trim()));
        if (method == "toLower") return ret1(nkMakeStr(toAsciiCase(s.as_ref(), false)));
        if (method == "toUpper") return ret1(nkMakeStr(toAsciiCase(s.as_ref(), true)));
        if (method == "contains" && !args.empty()) return ret1(Value::logicalScalar(s.as_ref().find(args[0].toString().as_ref()) != keel::npos));
        if (method == "startsWith" && !args.empty()) return ret1(Value::logicalScalar(s.as_ref().starts_with(args[0].toString().as_ref())));
        if (method == "endsWith" && !args.empty()) return ret1(Value::logicalScalar(s.as_ref().ends_with(args[0].toString().as_ref())));
        if (method == "indexOf" && !args.empty()) {
            const keel::usize from = args.size() >= 2u ? keel::as<keel::usize>(keel::max<keel::i64>(0, nkRequireI64Index(args[1], "indexOf") - 1)) : 0u;
            const keel::usize pos = s.as_ref().find(args[0].toString().as_ref(), from);
            return ret1(pos == keel::npos ? Value::none() : Value::intScalar(keel::as<keel::i64>(pos + 1u)));
        }
        if (method == "lastIndexOf" && !args.empty()) {
            const keel::usize pos = s.as_ref().rfind(args[0].toString().as_ref());
            return ret1(pos == keel::npos ? Value::none() : Value::intScalar(keel::as<keel::i64>(pos + 1u)));
        }
        if (method == "replace" && args.size() >= 2u) {
            const keel::String oldS = args[0].toString(), newS = args[1].toString();
            keel::String res;
            if (oldS.empty()) return ret1(self);
            keel::usize pos = 0u;
            while (pos < s.size()) {
                const keel::usize hit = s.as_ref().find(oldS.as_ref(), pos);
                if (hit == keel::npos) { res.append(s.as_ref().substr(pos)); break; }
                res.append(s.as_ref().substr(pos, hit - pos));
                res.append(newS);
                pos = hit + oldS.size();
            }
            return ret1(nkMakeStr(res));
        }
        if (method == "split" && !args.empty()) {
            const keel::String sep = args[0].toString();
            keel::Array<Value> parts;
            if (sep.empty()) {
                parts.push_back(self);
                return ret1(makeNkList(kNkTypeStr, keel::move(parts)));
            }
            keel::usize pos = 0u;
            while (true) {
                const keel::usize hit = s.as_ref().find(sep.as_ref(), pos);
                if (hit == keel::npos) { parts.push_back(nkMakeStr(s.as_ref().substr(pos))); break; }
                parts.push_back(nkMakeStr(s.as_ref().substr(pos, hit - pos)));
                pos = hit + sep.size();
            }
            return ret1(makeNkList(kNkTypeStr, keel::move(parts)));
        }
        // Static-like calls on string type tags
        if (method == "fromUtf8" && !args.empty()) {
            keel::String bytes;
            for (keel::usize i = 0u; i < args[0].numel(); ++i)
                bytes.push_back(keel::as<char>(keel::as<keel::u8>(nkReadU64(nkGetElem(args[0], i)))));
            if (!isValidUtf8(bytes.as_ref())) throw Error("Invalid UTF-8 byte sequence", 0, 0, "", "", "nk:invalid_utf8");
            return ret1(nkMakeStr(bytes));
        }
        if (method == "join" && args.size() >= 2u) {
            const auto *lp = nkTryPayload(args[0]);
            if (!lp || lp->nkTag() != NkPayloadTag::List) return ret1(nkMakeStr(""));
            const auto *items = &static_cast<const NkListPayload *>(lp)->storage->items;
            const keel::String sep = args[1].toString();
            keel::String res;
            for (keel::usize i = 0u; i < items->size(); ++i) {
                if (i > 0u) res.append(sep);
                res.append((*items)[i].toString());
            }
            return ret1(nkMakeStr(res));
        }
    }

    // .m classdef object method fallback
    if (self.isObject() && !nkTryPayload(self)) {
        const keel::String cls = objects::className(self);
        keel::Array<Value> mArgs;
        mArgs.reserve(1u + args.size());
        mArgs.push_back(self);
        for (const auto &a : args) mArgs.push_back(marshalNkToM(a));
        auto res = invokeEngineExternal(keel::format("{}.{}", cls, method), mArgs.as_ref(), nRequested, false);
        for (auto &v : res) v = marshalMToNk(v, false);
        return res;
    }

    throw Error(keel::format("Unknown method '{}'", method), 0, 0, "", "", "nk:unknown_method");
}

} // namespace numkit
