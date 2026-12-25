// src/engine/nk_vm_json.cpp
// Pure-keel RFC 8259 JSON encoder/decoder for .nk `use("json")` (§4.5.1).
// Does not include <keel/json.h> to preserve modules/engine L2 purity.
#include "engine/nk_vm.hpp"
#include "engine/nk_vm_json.hpp"

#include <keel/array.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/number.h>
#include <keel/string.h>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

using nk_json_detail::JsonDoc;
using nk_json_detail::JsonKind;
using nk_json_detail::JsonNode;

void appendUtf8(keel::String &out, keel::u32 cp)
{
    if (cp <= 0x7Fu) {
        out.push_back(keel::as<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(keel::as<char>(0xC0u | (cp >> 6u)));
        out.push_back(keel::as<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(keel::as<char>(0xE0u | (cp >> 12u)));
        out.push_back(keel::as<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(keel::as<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(keel::as<char>(0xF0u | (cp >> 18u)));
        out.push_back(keel::as<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
        out.push_back(keel::as<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(keel::as<char>(0x80u | (cp & 0x3Fu)));
    }
}

class JsonParser
{
public:
    explicit JsonParser(keel::StringRef text) noexcept : s_(text) {}

    JsonDoc parse()
    {
        skipWs();
        doc_.root = parseValue(0u);
        skipWs();
        if (pos_ != s_.size())
            throw Error("Unexpected trailing characters in JSON input", 0, 0, "", "", "nk:json_parse_error");
        return keel::move(doc_);
    }

private:
    keel::StringRef s_;
    keel::usize pos_ = 0u;
    JsonDoc doc_{};

    void skipWs() noexcept
    {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    char peek() const noexcept { return pos_ < s_.size() ? s_[pos_] : '\0'; }

    bool matchLit(keel::StringRef lit) noexcept
    {
        if (pos_ + lit.size() <= s_.size() && s_.substr(pos_, lit.size()) == lit) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    keel::u32 parseHex4()
    {
        if (pos_ + 4u > s_.size())
            throw Error("Truncated \\uXXXX escape in JSON string", 0, 0, "", "", "nk:json_parse_error");
        keel::u32 v = 0u;
        for (keel::usize i = 0u; i < 4u; ++i) {
            const char c = s_[pos_++];
            v <<= 4u;
            if (c >= '0' && c <= '9') v |= keel::as<keel::u32>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= keel::as<keel::u32>(10 + (c - 'a'));
            else if (c >= 'A' && c <= 'F') v |= keel::as<keel::u32>(10 + (c - 'A'));
            else throw Error("Invalid hex digit in \\uXXXX escape", 0, 0, "", "", "nk:json_parse_error");
        }
        return v;
    }

    keel::String parseString()
    {
        if (peek() != '"')
            throw Error("Expected '\"' in JSON string", 0, 0, "", "", "nk:json_parse_error");
        ++pos_;
        keel::String out;
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return out;
            if (keel::as<keel::u8>(c) < 0x20u)
                throw Error("Unescaped control character in JSON string", 0, 0, "", "", "nk:json_parse_error");
            if (c != '\\') { out.push_back(c); continue; }
            if (pos_ >= s_.size())
                throw Error("Unterminated escape in JSON string", 0, 0, "", "", "nk:json_parse_error");
            const char e = s_[pos_++];
            switch (e) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                keel::u32 cp = parseHex4();
                if (cp >= 0xD800u && cp <= 0xDBFFu) {
                    if (pos_ + 2u > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1u] != 'u')
                        throw Error("Missing low surrogate in JSON string", 0, 0, "", "", "nk:json_parse_error");
                    pos_ += 2u;
                    const keel::u32 lo = parseHex4();
                    if (lo < 0xDC00u || lo > 0xDFFFu)
                        throw Error("Invalid low surrogate in JSON string", 0, 0, "", "", "nk:json_parse_error");
                    cp = 0x10000u + (((cp - 0xD800u) << 10u) | (lo - 0xDC00u));
                } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                    throw Error("Unexpected lone low surrogate in JSON string", 0, 0, "", "", "nk:json_parse_error");
                }
                appendUtf8(out, cp);
                break;
            }
            default:
                throw Error("Invalid escape sequence in JSON string", 0, 0, "", "", "nk:json_parse_error");
            }
        }
        throw Error("Unterminated JSON string", 0, 0, "", "", "nk:json_parse_error");
    }

    JsonNode parseNumber()
    {
        const keel::usize start = pos_;
        bool isFloat = false;
        bool isNeg = false;
        if (peek() == '-') { isNeg = true; ++pos_; }
        if (pos_ >= s_.size())
            throw Error("Invalid JSON number", 0, 0, "", "", "nk:json_parse_error");
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        } else {
            throw Error("Invalid JSON number", 0, 0, "", "", "nk:json_parse_error");
        }
        if (peek() == '.') {
            isFloat = true;
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9')
                throw Error("Invalid fractional part in JSON number", 0, 0, "", "", "nk:json_parse_error");
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        if (peek() == 'e' || peek() == 'E') {
            isFloat = true;
            ++pos_;
            if (peek() == '+' || peek() == '-') ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9')
                throw Error("Invalid exponent in JSON number", 0, 0, "", "", "nk:json_parse_error");
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        const keel::StringRef tok = s_.substr(start, pos_ - start);
        JsonNode n;
        if (!isFloat) {
            if (!isNeg) {
                if (auto ir = keel::parse_i64(tok); ir.is_ok()) {
                    n.kind = JsonKind::Int;
                    n.i = ir.value();
                    return n;
                }
                if (auto ur = keel::parse_u64(tok); ur.is_ok()) {
                    n.kind = JsonKind::UInt;
                    n.u = ur.value();
                    return n;
                }
            } else {
                if (auto ir = keel::parse_i64(tok); ir.is_ok()) {
                    n.kind = JsonKind::Int;
                    n.i = ir.value();
                    return n;
                }
            }
        }
        auto fr = keel::parse_f64(tok);
        if (!fr.is_ok())
            throw Error("Failed to parse JSON number", 0, 0, "", "", "nk:json_parse_error");
        n.kind = JsonKind::Float;
        n.f = fr.value();
        return n;
    }

    keel::u32 parseValue(keel::u32 depth)
    {
        if (depth > 512u)
            throw Error("JSON nesting depth exceeded 512", 0, 0, "", "", "nk:json_parse_error");
        skipWs();
        const char c = peek();
        if (c == '\0')
            throw Error("Unexpected end of JSON input", 0, 0, "", "", "nk:json_parse_error");
        if (c == '"') {
            JsonNode n; n.kind = JsonKind::Str; n.s = parseString(); return doc_.alloc(keel::move(n));
        }
        if (c == 't' && matchLit("true")) {
            JsonNode n; n.kind = JsonKind::Bool; n.b = true; return doc_.alloc(keel::move(n));
        }
        if (c == 'f' && matchLit("false")) {
            JsonNode n; n.kind = JsonKind::Bool; n.b = false; return doc_.alloc(keel::move(n));
        }
        if (c == 'n' && matchLit("null")) {
            return doc_.alloc(JsonNode{});
        }
        if (c == 'N' && matchLit("NaN")) {
            JsonNode n; n.kind = JsonKind::Float; n.f = keel::kNaN; return doc_.alloc(keel::move(n));
        }
        if (c == 'I' && matchLit("Infinity")) {
            JsonNode n; n.kind = JsonKind::Float; n.f = keel::kInf; return doc_.alloc(keel::move(n));
        }
        if (c == '-' && matchLit("-Infinity")) {
            JsonNode n; n.kind = JsonKind::Float; n.f = -keel::kInf; return doc_.alloc(keel::move(n));
        }
        if (c == '[') {
            ++pos_;
            keel::Array<keel::u32> items;
            skipWs();
            if (peek() == ']') {
                ++pos_;
                JsonNode n; n.kind = JsonKind::Array; n.arr = keel::move(items);
                return doc_.alloc(keel::move(n));
            }
            for (;;) {
                items.push_back(parseValue(depth + 1u));
                skipWs();
                if (peek() == ',') { ++pos_; continue; }
                if (peek() == ']') {
                    ++pos_;
                    JsonNode n; n.kind = JsonKind::Array; n.arr = keel::move(items);
                    return doc_.alloc(keel::move(n));
                }
                throw Error("Expected ',' or ']' in JSON array", 0, 0, "", "", "nk:json_parse_error");
            }
        }
        if (c == '{') {
            ++pos_;
            keel::Array<keel::Pair<keel::String, keel::u32>> pairs;
            skipWs();
            if (peek() == '}') {
                ++pos_;
                JsonNode n; n.kind = JsonKind::Object; n.obj = keel::move(pairs);
                return doc_.alloc(keel::move(n));
            }
            for (;;) {
                skipWs();
                keel::String key = parseString();
                skipWs();
                if (peek() != ':')
                    throw Error("Expected ':' after JSON object key", 0, 0, "", "", "nk:json_parse_error");
                ++pos_;
                const keel::u32 valId = parseValue(depth + 1u);
                pairs.push_back(keel::Pair<keel::String, keel::u32>{keel::move(key), valId});
                skipWs();
                if (peek() == ',') { ++pos_; continue; }
                if (peek() == '}') {
                    ++pos_;
                    JsonNode n; n.kind = JsonKind::Object; n.obj = keel::move(pairs);
                    return doc_.alloc(keel::move(n));
                }
                throw Error("Expected ',' or '}' in JSON object", 0, 0, "", "", "nk:json_parse_error");
            }
        }
        if (c == '-' || (c >= '0' && c <= '9')) return doc_.alloc(parseNumber());
        throw Error("Unexpected token in JSON input", 0, 0, "", "", "nk:json_parse_error");
    }
};

void writeEscapedJsonStr(keel::String &out, keel::StringRef s)
{
    out.push_back('"');
    for (keel::usize i = 0u; i < s.size(); ++i) {
        const keel::u8 ch = keel::as<keel::u8>(s[i]);
        switch (ch) {
        case '"':  out.append("\\\""); break;
        case '\\': out.append("\\\\"); break;
        case '\b': out.append("\\b"); break;
        case '\f': out.append("\\f"); break;
        case '\n': out.append("\\n"); break;
        case '\r': out.append("\\r"); break;
        case '\t': out.append("\\t"); break;
        default:
            if (ch < 0x20u) out.append(keel::format("\\u{:04x}", keel::as<keel::u32>(ch)).as_ref());
            else out.push_back(keel::as<char>(ch));
            break;
        }
    }
    out.push_back('"');
}

void writeIndent(keel::String &out, bool pretty, keel::u32 depth)
{
    if (!pretty) return;
    out.push_back('\n');
    for (keel::u32 i = 0u; i < depth * 2u; ++i) out.push_back(' ');
}

void writeFloatJson(keel::String &out, keel::f64 x, bool allowNonFinite)
{
    if (!keel::is_finite(x)) {
        if (!allowNonFinite)
            throw Error("Non-finite float (NaN/Inf) in json.encode; pass .allowNonFinite = true",
                        0, 0, "", "", "nk:json_non_finite");
        if (keel::is_nan(x)) out.append("\"NaN\"");
        else if (x > 0.0) out.append("\"Infinity\"");
        else out.append("\"-Infinity\"");
        return;
    }
    if (x == 0.0) x = 0.0; // avoid -0
    out.append(keel::format("{}", x).as_ref());
}

void encodeValueJson(const Value &v, keel::String &out, bool pretty, bool allowNonFinite, keel::u32 depth)
{
    if (depth > 512u)
        throw Error("JSON encode depth exceeded 512", 0, 0, "", "", "nk:json_not_serializable");
    if (v.isNone()) { out.append("null"); return; }

    if (const auto *bp = nkTryPayload(v)) {
        switch (bp->nkTag()) {
        case NkPayloadTag::Enum:
            writeEscapedJsonStr(out, static_cast<const NkEnumPayload *>(bp)->variantName.as_ref());
            return;
        case NkPayloadTag::List: {
            const auto *lp = static_cast<const NkListPayload *>(bp);
            const keel::usize n = lp->storage ? lp->storage->items.size() : 0u;
            out.push_back('[');
            for (keel::usize i = 0u; i < n; ++i) {
                if (i > 0u) out.push_back(',');
                if (pretty) writeIndent(out, true, depth + 1u);
                encodeValueJson(lp->storage->items[i], out, pretty, allowNonFinite, depth + 1u);
            }
            if (pretty && n > 0u) writeIndent(out, true, depth);
            out.push_back(']');
            return;
        }
        case NkPayloadTag::Dict: {
            const auto *dp = static_cast<const NkDictPayload *>(bp);
            out.push_back('{');
            keel::usize emitted = 0u;
            if (dp->storage) {
                for (const auto &en : dp->storage->entries) {
                    if (!en.alive) continue;
                    if (!en.key.isText() || en.key.isNkMatrix())
                        throw Error("JSON object keys must be 'str'", 0, 0, "", "", "nk:json_invalid_key");
                    if (emitted > 0u) out.push_back(',');
                    if (pretty) writeIndent(out, true, depth + 1u);
                    writeEscapedJsonStr(out, en.key.toString().as_ref());
                    out.append(pretty ? ": " : ":");
                    encodeValueJson(en.val, out, pretty, allowNonFinite, depth + 1u);
                    ++emitted;
                }
            }
            if (pretty && emitted > 0u) writeIndent(out, true, depth);
            out.push_back('}');
            return;
        }
        case NkPayloadTag::Struct: {
            const auto *sp = static_cast<const NkStructPayload *>(bp);
            const keel::usize n = (sp->fieldNames && sp->storage)
                ? keel::min(sp->fieldNames->size(), sp->storage->fields.size()) : 0u;
            out.push_back('{');
            for (keel::usize i = 0u; i < n; ++i) {
                if (i > 0u) out.push_back(',');
                if (pretty) writeIndent(out, true, depth + 1u);
                writeEscapedJsonStr(out, (*sp->fieldNames)[i].as_ref());
                out.append(pretty ? ": " : ":");
                encodeValueJson(sp->storage->fields[i], out, pretty, allowNonFinite, depth + 1u);
            }
            if (pretty && n > 0u) writeIndent(out, true, depth);
            out.push_back('}');
            return;
        }
        case NkPayloadTag::ErrorVal: {
            const auto *ep = static_cast<const NkErrorPayload *>(bp);
            out.push_back('{');
            auto emitField = [&](bool first, keel::StringRef k, const Value &fv) {
                if (!first) out.push_back(',');
                if (pretty) writeIndent(out, true, depth + 1u);
                writeEscapedJsonStr(out, k);
                out.append(pretty ? ": " : ":");
                encodeValueJson(fv, out, pretty, allowNonFinite, depth + 1u);
            };
            emitField(true, "id", nkMakeStr(ep->id.as_ref()));
            emitField(false, "message", nkMakeStr(ep->message.as_ref()));
            emitField(false, "file", nkMakeStr(ep->file.as_ref()));
            emitField(false, "line", Value::intScalar(ep->line));
            emitField(false, "stack", ep->stackList);
            if (pretty) writeIndent(out, true, depth);
            out.push_back('}');
            return;
        }
        case NkPayloadTag::BoxedMat: {
            const auto *bm = static_cast<const NkBoxedMatPayload *>(bp);
            const keel::usize n = bm->numel();
            if (bm->nkRank == 2u && bm->dim(0) == 1u) {
                out.push_back('[');
                for (keel::usize i = 0u; i < n; ++i) {
                    if (i > 0u) out.push_back(',');
                    if (pretty) writeIndent(out, true, depth + 1u);
                    encodeValueJson(bm->buf->elems[i], out, pretty, allowNonFinite, depth + 1u);
                }
                if (pretty && n > 0u) writeIndent(out, true, depth);
                out.push_back(']');
                return;
            }
            out.append("{\"dims\":[");
            for (keel::usize d = 0u; d < bm->nkRank; ++d) {
                if (d > 0u) out.push_back(',');
                out.append(keel::format("{}", bm->dim(d)).as_ref());
            }
            out.append("],\"data\":[");
            for (keel::usize i = 0u; i < n; ++i) {
                if (i > 0u) out.push_back(',');
                encodeValueJson(bm->buf->elems[i], out, pretty, allowNonFinite, depth + 1u);
            }
            out.append("]}");
            return;
        }
        default:
            throw Error("Value is not JSON-serializable (fn/box/iter/handle)",
                        0, 0, "", "", "nk:json_not_serializable");
        }
    }

    if (v.isObject() || v.isFuncHandle())
        throw Error("Object/handle is not JSON-serializable", 0, 0, "", "", "nk:json_not_serializable");

    if (v.isText() && !v.isNkMatrix()) {
        writeEscapedJsonStr(out, v.toString().as_ref());
        return;
    }

    const bool isMat = v.isNkMatrix() || v.numel() > 1u || v.dims().ndim() > 2u || v.type() == ValueType::EMPTY;
    if (isMat) {
        const keel::u8 rank = v.isNkMatrix() && v.nkRank() >= 2u
            ? v.nkRank() : keel::max<keel::u8>(2u, keel::as<keel::u8>(v.dims().ndim()));
        const keel::usize n = v.numel();
        const bool isCpx = (v.type() == ValueType::COMPLEX || v.type() == ValueType::COMPLEX_SINGLE);
        if (!isCpx && rank == 2u && nkDim(v.dims(), 0u) == 1u) {
            out.push_back('[');
            for (keel::usize i = 0u; i < n; ++i) {
                if (i > 0u) out.push_back(',');
                encodeValueJson(nkGetElem(v, i), out, pretty, allowNonFinite, depth + 1u);
            }
            out.push_back(']');
            return;
        }
        out.append("{\"dims\":[");
        for (keel::usize d = 0u; d < rank; ++d) {
            if (d > 0u) out.push_back(',');
            out.append(keel::format("{}", nkDim(v.dims(), d)).as_ref());
        }
        out.append("],\"data\":[");
        if (isCpx) {
            for (keel::usize i = 0u; i < n; ++i) {
                if (i > 0u) out.push_back(',');
                writeFloatJson(out, nkReadC64(nkGetElem(v, i)).re, allowNonFinite);
            }
            out.append("],\"imag\":[");
            for (keel::usize i = 0u; i < n; ++i) {
                if (i > 0u) out.push_back(',');
                writeFloatJson(out, nkReadC64(nkGetElem(v, i)).im, allowNonFinite);
            }
        } else {
            for (keel::usize i = 0u; i < n; ++i) {
                if (i > 0u) out.push_back(',');
                encodeValueJson(nkGetElem(v, i), out, pretty, allowNonFinite, depth + 1u);
            }
        }
        out.append("]}");
        return;
    }

    switch (v.type()) {
    case ValueType::LOGICAL: out.append(v.toBool() ? "true" : "false"); return;
    case ValueType::INT8: case ValueType::INT16: case ValueType::INT32: case ValueType::INT64:
        out.append(keel::format("{}", nkReadI64(v)).as_ref()); return;
    case ValueType::UINT8: case ValueType::UINT16: case ValueType::UINT32: case ValueType::UINT64:
        out.append(keel::format("{}", nkReadU64(v)).as_ref()); return;
    case ValueType::SINGLE:
    case ValueType::DOUBLE:
        writeFloatJson(out, nkReadF64(v), allowNonFinite); return;
    case ValueType::COMPLEX_SINGLE:
    case ValueType::COMPLEX: {
        const keel::c64 z = nkReadC64(v);
        out.append("{\"re\":");
        writeFloatJson(out, z.re, allowNonFinite);
        out.append(",\"im\":");
        writeFloatJson(out, z.im, allowNonFinite);
        out.push_back('}');
        return;
    }
    case ValueType::STRING:
    case ValueType::CHAR:
        writeEscapedJsonStr(out, v.toString().as_ref()); return;
    default:
        out.append("null"); return;
    }
}

} // namespace

namespace nk_json_detail {

JsonDoc parseJsonDom(keel::StringRef text)
{
    JsonParser parser(text);
    return parser.parse();
}

} // namespace nk_json_detail

Value NkVm::evalJsonEncode(NkTypeId /*staticTy*/, keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames)
{
    if (args.empty()) throw Error("json.encode requires a value argument", 0, 0, "", "", "nk:missing_arg");
    bool pretty = false;
    bool allowNonFinite = false;
    keel::usize pos = 0u;
    for (keel::usize i = 0u; i < args.size(); ++i) {
        const keel::StringRef nm = (i < argNames.size()) ? argNames[i].as_ref() : keel::StringRef{};
        if (nm == "pretty") pretty = args[i].toBool();
        else if (nm == "allowNonFinite") allowNonFinite = args[i].toBool();
        else if (nm.empty()) {
            if (pos == 1u) pretty = args[i].toBool();
            else if (pos == 2u) allowNonFinite = args[i].toBool();
            ++pos;
        }
    }
    keel::String out;
    encodeValueJson(args[0], out, pretty, allowNonFinite, 0u);
    return nkMakeStr(out.as_ref());
}

} // namespace numkit
