#include <numkit/engine/nk_lexer.hpp>

#include <keel/number.h>

namespace numkit {
namespace {

[[nodiscard]] inline bool isHexDigit(char c) noexcept
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

[[nodiscard]] inline keel::u32 hexVal(char c) noexcept
{
    if (c >= '0' && c <= '9') return keel::as<keel::u32>(c - '0');
    if (c >= 'a' && c <= 'f') return keel::as<keel::u32>(10 + (c - 'a'));
    return keel::as<keel::u32>(10 + (c - 'A'));
}

void appendUtf8(keel::String &out, keel::u32 cp)
{
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

void stripUnderscores(keel::StringRef raw, keel::SmallString<128> &out) noexcept
{
    out.clear();
    for (keel::usize i = 0u; i < raw.size(); ++i) {
        if (raw[i] != '_')
            out.push_back(raw[i]);
    }
}

} // namespace

bool decodeNkStringLiteral(NkToken tok, keel::StringRef source,
                           keel::String &outUtf8, keel::String &outError,
                           keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    outUtf8 = keel::String(a);
    outError = keel::String(a);
    const keel::StringRef raw = tok.lexeme(source);
    if (tok.kind == NkTokenKind::RawStringLit) {
        if (raw.size() < 2u || raw[0] != '`' || raw[raw.size() - 1u] != '`') {
            outError = keel::String::from("Invalid raw string token", a);
            return false;
        }
        const keel::StringRef body = raw.substr(1u, raw.size() - 2u);
        for (keel::usize i = 0u; i < body.size(); ++i) {
            const char c = body[i];
            if (c == '`' && i + 1u < body.size() && body[i + 1u] == '`') {
                outUtf8.push_back('`');
                ++i;
            } else if (c == '\r' && i + 1u < body.size() && body[i + 1u] == '\n') {
                outUtf8.push_back('\n');
                ++i;
            } else {
                outUtf8.push_back(c);
            }
        }
        return true;
    }
    if (raw.size() < 2u || raw[0] != '"' || raw[raw.size() - 1u] != '"') {
        outError = keel::String::from("Invalid string literal token", a);
        return false;
    }
    const keel::StringRef body = raw.substr(1u, raw.size() - 2u);
    for (keel::usize i = 0u; i < body.size(); ++i) {
        const char c = body[i];
        if (c != '\\') {
            outUtf8.push_back(c);
            continue;
        }
        if (++i >= body.size()) {
            outError = keel::String::from("Dangling escape at end of string literal", a);
            return false;
        }
        const char e = body[i];
        switch (e) {
        case '"':  outUtf8.push_back('"'); break;
        case '\\': outUtf8.push_back('\\'); break;
        case 'n':  outUtf8.push_back('\n'); break;
        case 'r':  outUtf8.push_back('\r'); break;
        case 't':  outUtf8.push_back('\t'); break;
        case '0':  outUtf8.push_back('\0'); break;
        case 'x': {
            if (i + 2u >= body.size() || !isHexDigit(body[i + 1u]) || !isHexDigit(body[i + 2u])) {
                outError = keel::String::from("Invalid '\\xHH' escape sequence", a);
                return false;
            }
            const keel::u32 b = (hexVal(body[i + 1u]) << 4) | hexVal(body[i + 2u]);
            outUtf8.push_back(static_cast<char>(b));
            i += 2u;
            break;
        }
        case 'u': {
            if (i + 1u >= body.size() || body[i + 1u] != '{') {
                outError = keel::String::from("Expected '{' after '\\u' in escape sequence", a);
                return false;
            }
            i += 2u;
            keel::u32 cp = 0u;
            keel::usize digits = 0u;
            bool ok = false;
            while (i < body.size()) {
                if (body[i] == '}') { ok = (digits > 0u); break; }
                if (!isHexDigit(body[i]) || digits >= 6u) break;
                cp = (cp << 4) | hexVal(body[i]);
                ++digits;
                ++i;
            }
            if (!ok || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
                outError = keel::String::from("Invalid Unicode code point in '\\u{...}' escape", a);
                return false;
            }
            appendUtf8(outUtf8, cp);
            break;
        }
        default:
            outError = keel::String::from("Unsupported escape sequence in string literal", a);
            return false;
        }
    }
    return true;
}

bool parseNkIntLiteral(NkToken tok, keel::StringRef source, keel::u64 &outBits) noexcept
{
    keel::StringRef raw = tok.lexeme(source);
    if (tok.kind == NkTokenKind::ImagLit && !raw.empty() && raw[raw.size() - 1u] == 'i')
        raw = raw.substr(0u, raw.size() - 1u);
    keel::i32 base = 10;
    if (raw.size() >= 2u && raw[0] == '0') {
        if (raw[1] == 'x' || raw[1] == 'X') { base = 16; raw = raw.substr(2u); }
        else if (raw[1] == 'b' || raw[1] == 'B') { base = 2; raw = raw.substr(2u); }
    }
    keel::SmallString<128> cleaned;
    stripUnderscores(raw, cleaned);
    auto r = keel::parse_u64(cleaned.as_ref(), base);
    if (r.is_err()) return false;
    outBits = r.value();
    return true;
}

bool parseNkFloatLiteral(NkToken tok, keel::StringRef source, keel::f64 &outVal) noexcept
{
    keel::StringRef raw = tok.lexeme(source);
    if (tok.kind == NkTokenKind::ImagLit && !raw.empty() && raw[raw.size() - 1u] == 'i')
        raw = raw.substr(0u, raw.size() - 1u);
    keel::SmallString<128> cleaned;
    stripUnderscores(raw, cleaned);
    auto r = keel::parse_f64(cleaned.as_ref());
    if (r.is_err()) return false;
    outVal = r.value();
    return true;
}

keel::StringRef nkTokenKindName(NkTokenKind k) noexcept
{
    switch (k) {
    case NkTokenKind::EndOfFile:     return "EOF";
    case NkTokenKind::Error:         return "ERROR";
    case NkTokenKind::IntLit:        return "INT";
    case NkTokenKind::FloatLit:      return "FLOAT";
    case NkTokenKind::ImagLit:       return "IMAG";
    case NkTokenKind::StringLit:     return "STRING";
    case NkTokenKind::RawStringLit:  return "RAW_STRING";
    case NkTokenKind::Ident:         return "IDENT";
    case NkTokenKind::Underscore:    return "_";
    case NkTokenKind::KwPub:         return "pub";
    case NkTokenKind::KwStruct:      return "struct";
    case NkTokenKind::KwEnum:        return "enum";
    case NkTokenKind::KwFn:          return "fn";
    case NkTokenKind::KwRef:         return "ref";
    case NkTokenKind::KwReturn:      return "return";
    case NkTokenKind::KwIf:          return "if";
    case NkTokenKind::KwElse:        return "else";
    case NkTokenKind::KwMatch:       return "match";
    case NkTokenKind::KwFor:         return "for";
    case NkTokenKind::KwIn:          return "in";
    case NkTokenKind::KwWhile:       return "while";
    case NkTokenKind::KwBreak:       return "break";
    case NkTokenKind::KwContinue:    return "continue";
    case NkTokenKind::KwTry:         return "try";
    case NkTokenKind::KwCatch:       return "catch";
    case NkTokenKind::KwDefer:       return "defer";
    case NkTokenKind::KwTrue:        return "true";
    case NkTokenKind::KwFalse:       return "false";
    case NkTokenKind::KwNone:        return "none";
    case NkTokenKind::KwEnd:         return "end";
    case NkTokenKind::LParen:        return "(";
    case NkTokenKind::RParen:        return ")";
    case NkTokenKind::LBracket:      return "[";
    case NkTokenKind::RBracket:      return "]";
    case NkTokenKind::LBrace:        return "{";
    case NkTokenKind::RBrace:        return "}";
    case NkTokenKind::Comma:         return ",";
    case NkTokenKind::Semicolon:     return ";";
    case NkTokenKind::Colon:         return ":";
    case NkTokenKind::Dot:           return ".";
    case NkTokenKind::DotLParen:     return ".(";
    case NkTokenKind::Plus:          return "+";
    case NkTokenKind::Minus:         return "-";
    case NkTokenKind::Star:          return "*";
    case NkTokenKind::Slash:         return "/";
    case NkTokenKind::Backslash:     return "\\";
    case NkTokenKind::Caret:         return "^";
    case NkTokenKind::DotStar:       return ".*";
    case NkTokenKind::DotSlash:      return "./";
    case NkTokenKind::DotCaret:      return ".^";
    case NkTokenKind::Apostrophe:    return "'";
    case NkTokenKind::DotApostrophe: return ".'";
    case NkTokenKind::Bang:          return "!";
    case NkTokenKind::Amp:           return "&";
    case NkTokenKind::Pipe:          return "|";
    case NkTokenKind::AmpAmp:        return "&&";
    case NkTokenKind::PipePipe:      return "||";
    case NkTokenKind::Assign:        return "=";
    case NkTokenKind::EqEq:          return "==";
    case NkTokenKind::BangEq:        return "!=";
    case NkTokenKind::Lt:            return "<";
    case NkTokenKind::Le:            return "<=";
    case NkTokenKind::Gt:            return ">";
    case NkTokenKind::Ge:            return ">=";
    case NkTokenKind::PlusEq:        return "+=";
    case NkTokenKind::MinusEq:       return "-=";
    case NkTokenKind::StarEq:        return "*=";
    case NkTokenKind::SlashEq:       return "/=";
    case NkTokenKind::DotStarEq:     return ".*=";
    case NkTokenKind::DotSlashEq:    return "./=";
    case NkTokenKind::DotCaretEq:    return ".^=";
    case NkTokenKind::AmpEq:         return "&=";
    case NkTokenKind::PipeEq:        return "|=";
    }
    return "?";
}

} // namespace numkit
