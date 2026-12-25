#include <numkit/engine/nk_lexer.hpp>

#include <keel/format.h>
#include <keel/number.h>

namespace numkit {
namespace {

[[nodiscard]] inline bool isAsciiAlpha(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

[[nodiscard]] inline bool isAsciiDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

[[nodiscard]] inline bool isHexDigit(char c) noexcept
{
    return isAsciiDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

[[nodiscard]] inline bool isBinDigit(char c) noexcept
{
    return c == '0' || c == '1';
}

[[nodiscard]] inline bool isIdentStart(char c) noexcept
{
    return isAsciiAlpha(c) || c == '_';
}

[[nodiscard]] inline bool isIdentCont(char c) noexcept
{
    return isAsciiAlpha(c) || isAsciiDigit(c) || c == '_';
}

[[nodiscard]] inline keel::u32 hexVal(char c) noexcept
{
    if (c >= '0' && c <= '9') return keel::as<keel::u32>(c - '0');
    if (c >= 'a' && c <= 'f') return keel::as<keel::u32>(10 + (c - 'a'));
    return keel::as<keel::u32>(10 + (c - 'A'));
}

[[nodiscard]] inline bool allowsPostfixTranspose(NkTokenKind prev) noexcept
{
    switch (prev) {
    case NkTokenKind::Ident:
    case NkTokenKind::KwEnd:
    case NkTokenKind::IntLit:
    case NkTokenKind::FloatLit:
    case NkTokenKind::ImagLit:
    case NkTokenKind::RParen:
    case NkTokenKind::RBracket:
    case NkTokenKind::Apostrophe:
    case NkTokenKind::DotApostrophe:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] NkTokenKind keywordKind(keel::StringRef text) noexcept
{
    if (text == "_")        return NkTokenKind::Underscore;
    if (text == "pub")      return NkTokenKind::KwPub;
    if (text == "struct")   return NkTokenKind::KwStruct;
    if (text == "enum")     return NkTokenKind::KwEnum;
    if (text == "fn")       return NkTokenKind::KwFn;
    if (text == "ref")      return NkTokenKind::KwRef;
    if (text == "return")   return NkTokenKind::KwReturn;
    if (text == "if")       return NkTokenKind::KwIf;
    if (text == "else")     return NkTokenKind::KwElse;
    if (text == "match")    return NkTokenKind::KwMatch;
    if (text == "for")      return NkTokenKind::KwFor;
    if (text == "in")       return NkTokenKind::KwIn;
    if (text == "while")    return NkTokenKind::KwWhile;
    if (text == "break")    return NkTokenKind::KwBreak;
    if (text == "continue") return NkTokenKind::KwContinue;
    if (text == "try")      return NkTokenKind::KwTry;
    if (text == "catch")    return NkTokenKind::KwCatch;
    if (text == "defer")    return NkTokenKind::KwDefer;
    if (text == "true")     return NkTokenKind::KwTrue;
    if (text == "false")    return NkTokenKind::KwFalse;
    if (text == "none")     return NkTokenKind::KwNone;
    if (text == "end")      return NkTokenKind::KwEnd;
    return NkTokenKind::Ident;
}

void stripUnderscores(keel::StringRef raw, keel::SmallString<128> &out) noexcept
{
    out.clear();
    for (keel::usize i = 0u; i < raw.size(); ++i) {
        if (raw[i] != '_')
            out.push_back(raw[i]);
    }
}

struct NkScanner
{
    keel::StringRef src;
    keel::Allocator *alloc = nullptr;
    keel::usize pos = 0u;
    keel::u32 line = 1u;
    keel::u32 col = 1u;
    NkTokenKind prevKind = NkTokenKind::EndOfFile;
    NkLexResult res;

    NkScanner(keel::StringRef s, keel::Allocator *a)
        : src(s)
        , alloc(a ? a : keel::default_allocator())
        , res{keel::Array<NkToken>(alloc), keel::Array<NkDiagnostic>(alloc)}
    {}

    [[nodiscard]] bool atEnd() const noexcept { return pos >= src.size(); }
    [[nodiscard]] char peek(keel::usize off = 0u) const noexcept
    {
        return (pos + off < src.size()) ? src[pos + off] : '\0';
    }

    char advance() noexcept
    {
        if (pos >= src.size()) return '\0';
        const char c = src[pos++];
        if (c == '\n') {
            ++line;
            col = 1u;
        } else {
            ++col;
        }
        return c;
    }

    void pushDiag(keel::StringRef code, keel::StringRef msg,
                  keel::u32 ln, keel::u32 cl, keel::u32 off, keel::u32 len)
    {
        NkDiagnostic d;
        d.severity = NkDiagSeverity::Error;
        d.code = keel::String::from(code, alloc);
        d.message = keel::String::from(msg, alloc);
        d.line = ln;
        d.col = cl;
        d.offset = off;
        d.length = len;
        res.diagnostics.push_back(keel::move(d));
    }

    void emit(NkTokenKind kind, keel::u32 ln, keel::u32 cl, keel::u32 off)
    {
        NkToken tok;
        tok.kind = kind;
        tok.line = ln;
        tok.col = cl;
        tok.offset = off;
        tok.length = keel::as<keel::u32>(pos - off);
        res.tokens.push_back(tok);
        prevKind = kind;
    }

    void emitErr(keel::StringRef code, keel::StringRef msg,
                 keel::u32 ln, keel::u32 cl, keel::u32 off)
    {
        const keel::u32 len = keel::as<keel::u32>(pos - off);
        pushDiag(code, msg, ln, cl, off, len);
        emit(NkTokenKind::Error, ln, cl, off);
    }

    void skipWsAndComments()
    {
        for (;;) {
            if (atEnd()) return;
            const char c = peek();
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                keel::discard(advance());
                continue;
            }
            if (c == '/' && peek(1u) == '/') {
                while (!atEnd() && peek() != '\n')
                    keel::discard(advance());
                continue;
            }
            if (c == '/' && peek(1u) == '*') {
                const keel::u32 ln = line, cl = col, off = keel::as<keel::u32>(pos);
                keel::discard(advance());
                keel::discard(advance());
                bool closed = false;
                while (!atEnd()) {
                    if (peek() == '*' && peek(1u) == '/') {
                        keel::discard(advance());
                        keel::discard(advance());
                        closed = true;
                        break;
                    }
                    keel::discard(advance());
                }
                if (!closed) {
                    pushDiag("nk:lex:unterminated_comment",
                             "Unterminated block comment '/* ... */'",
                             ln, cl, off, keel::as<keel::u32>(pos - off));
                }
                continue;
            }
            return;
        }
    }

    template <typename DigitFn>
    bool scanDigitsWithUnderscore(DigitFn isDigit, bool &badUnderscore) noexcept
    {
        bool sawAny = false;
        while (!atEnd()) {
            const char c = peek();
            if (isDigit(c)) {
                sawAny = true;
                keel::discard(advance());
            } else if (c == '_') {
                if (!sawAny || !isDigit(peek(1u))) {
                    badUnderscore = true;
                    keel::discard(advance());
                } else {
                    keel::discard(advance());
                }
            } else {
                break;
            }
        }
        return sawAny;
    }

    void scanNumber(keel::u32 ln, keel::u32 cl, keel::u32 off)
    {
        bool badUnderscore = false;
        bool isFloat = false;
        bool isBasePrefix = false;
        keel::i32 base = 10;

        if (peek() == '0' && (peek(1u) == 'x' || peek(1u) == 'X' || peek(1u) == 'b' || peek(1u) == 'B')) {
            isBasePrefix = true;
            const char p = peek(1u);
            keel::discard(advance());
            keel::discard(advance());
            if (p == 'x' || p == 'X') {
                base = 16;
                if (!scanDigitsWithUnderscore(isHexDigit, badUnderscore)) {
                    emitErr("nk:lex:invalid_number", "Expected hexadecimal digits after '0x'", ln, cl, off);
                    return;
                }
            } else {
                base = 2;
                if (!scanDigitsWithUnderscore(isBinDigit, badUnderscore)) {
                    emitErr("nk:lex:invalid_number", "Expected binary digits after '0b'", ln, cl, off);
                    return;
                }
            }
        } else {
            keel::discard(scanDigitsWithUnderscore(isAsciiDigit, badUnderscore));
            if (peek() == '.') {
                const char n1 = peek(1u);
                if (isAsciiDigit(n1)) {
                    isFloat = true;
                    keel::discard(advance());
                    keel::discard(scanDigitsWithUnderscore(isAsciiDigit, badUnderscore));
                } else if (n1 != '*' && n1 != '/' && n1 != '^' && n1 != '\'' && n1 != '(' && n1 != '.') {
                    // Disallow trailing-dot float like `1.`
                    keel::discard(advance());
                    if (isIdentStart(peek())) {
                        while (!atEnd() && isIdentCont(peek())) keel::discard(advance());
                    }
                    emitErr("nk:lex:trailing_dot_number",
                            "Numeric literal cannot end with '.'; write '1.0' instead of '1.'",
                            ln, cl, off);
                    return;
                }
            }
            if (peek() == 'e' || peek() == 'E') {
                isFloat = true;
                keel::discard(advance());
                if (peek() == '+' || peek() == '-')
                    keel::discard(advance());
                if (!scanDigitsWithUnderscore(isAsciiDigit, badUnderscore)) {
                    emitErr("nk:lex:invalid_number", "Expected exponent digits in numeric literal", ln, cl, off);
                    return;
                }
            }
        }

        if (badUnderscore) {
            emitErr("nk:lex:bad_underscore",
                    "Digit separator '_' must appear strictly between two digits",
                    ln, cl, off);
            return;
        }

        // Trailing imaginary `i` (decimal only) or forbidden type suffix (`10i32`, `1.5f32`, `2j`).
        if (!isBasePrefix && peek() == 'i' && !isIdentCont(peek(1u))) {
            keel::discard(advance());
            emit(NkTokenKind::ImagLit, ln, cl, off);
            return;
        }
        if (isIdentStart(peek())) {
            const keel::StringRef numPart = src.substr(off, pos - off);
            const keel::usize sufOff = pos;
            while (!atEnd() && isIdentCont(peek()))
                keel::discard(advance());
            const keel::StringRef sufPart = src.substr(sufOff, pos - sufOff);
            if (sufPart == "j") {
                pushDiag("nk:lex:number_type_suffix",
                         keel::format_small<128>("Use 'i' for imaginary literals: write '{}i' instead of '{}j'",
                                                 numPart, numPart).c_str(),
                         ln, cl, off, keel::as<keel::u32>(pos - off));
            } else {
                pushDiag("nk:lex:number_type_suffix",
                         keel::format_small<160>("Numeric type suffixes are not used; write '{}({})' instead of '{}{}'",
                                                 sufPart, numPart, numPart, sufPart).c_str(),
                         ln, cl, off, keel::as<keel::u32>(pos - off));
            }
            emit(NkTokenKind::Error, ln, cl, off);
            return;
        }

        // Validate numeric range on clean literals.
        const keel::usize rawLen = pos - off;
        keel::SmallString<128> cleaned;
        const keel::StringRef raw = isBasePrefix ? src.substr(off + 2u, rawLen - 2u) : src.substr(off, rawLen);
        stripUnderscores(raw, cleaned);
        if (isFloat) {
            if (keel::parse_f64(cleaned.as_ref()).is_err()) {
                emitErr("nk:lex:number_overflow", "Floating-point literal is out of range", ln, cl, off);
                return;
            }
            emit(NkTokenKind::FloatLit, ln, cl, off);
        } else {
            if (keel::parse_u64(cleaned.as_ref(), base).is_err()) {
                emitErr("nk:lex:number_overflow", "Integer literal exceeds 64-bit unsigned range", ln, cl, off);
                return;
            }
            emit(NkTokenKind::IntLit, ln, cl, off);
        }
    }

    void scanDoubleQuotedString(keel::u32 ln, keel::u32 cl, keel::u32 off)
    {
        keel::discard(advance()); // opening '"'
        bool closed = false;
        while (!atEnd()) {
            const char c = peek();
            if (c == '"') {
                keel::discard(advance());
                closed = true;
                break;
            }
            if (c == '\n' || c == '\r')
                break;
            if (c == '\\') {
                keel::discard(advance());
                if (!atEnd() && peek() != '\n' && peek() != '\r')
                    keel::discard(advance());
                continue;
            }
            keel::discard(advance());
        }
        if (!closed) {
            emitErr("nk:lex:unterminated_string",
                    "Unterminated string literal; use backticks `...` for multiline raw strings",
                    ln, cl, off);
            return;
        }
        NkToken tok{NkTokenKind::StringLit, ln, cl, off, keel::as<keel::u32>(pos - off)};
        keel::String tmp(alloc), err(alloc);
        if (!decodeNkStringLiteral(tok, src, tmp, err, alloc)) {
            pushDiag("nk:lex:invalid_escape", err.as_ref(), ln, cl, off, tok.length);
            emit(NkTokenKind::Error, ln, cl, off);
            return;
        }
        res.tokens.push_back(tok);
        prevKind = NkTokenKind::StringLit;
    }

    void scanRawString(keel::u32 ln, keel::u32 cl, keel::u32 off)
    {
        keel::discard(advance()); // opening '`'
        bool closed = false;
        while (!atEnd()) {
            if (peek() == '`') {
                keel::discard(advance());
                if (peek() == '`') {
                    keel::discard(advance()); // doubled `` escape
                    continue;
                }
                closed = true;
                break;
            }
            keel::discard(advance());
        }
        if (!closed) {
            emitErr("nk:lex:unterminated_raw_string", "Unterminated raw string literal '`...`'", ln, cl, off);
            return;
        }
        emit(NkTokenKind::RawStringLit, ln, cl, off);
    }

    void scanSingleQuoteStringError(keel::u32 ln, keel::u32 cl, keel::u32 off)
    {
        keel::discard(advance()); // opening '\''
        while (!atEnd() && peek() != '\n' && peek() != '\r') {
            if (advance() == '\'')
                break;
        }
        emitErr("nk:lex:single_quote_string",
                "Strings in .nk use double quotes \"text\" or raw backticks `text`; '\'' is matrix transpose",
                ln, cl, off);
    }

    void scanToken()
    {
        const keel::u32 ln = line;
        const keel::u32 cl = col;
        const keel::u32 off = keel::as<keel::u32>(pos);
        const char c = peek();
        const char n1 = peek(1u);

        if (isIdentStart(c)) {
            while (!atEnd() && isIdentCont(peek())) keel::discard(advance());
            emit(keywordKind(src.substr(off, pos - off)), ln, cl, off);
            return;
        }
        if (isAsciiDigit(c)) {
            scanNumber(ln, cl, off);
            return;
        }
        if (c == '"') {
            scanDoubleQuotedString(ln, cl, off);
            return;
        }
        if (c == '`') {
            scanRawString(ln, cl, off);
            return;
        }
        if (c == '\'') {
            if (allowsPostfixTranspose(prevKind)) {
                keel::discard(advance());
                emit(NkTokenKind::Apostrophe, ln, cl, off);
            } else {
                scanSingleQuoteStringError(ln, cl, off);
            }
            return;
        }
        if (c == '#') {
            while (!atEnd() && peek() != '\n') keel::discard(advance());
            pushDiag("nk:lex:hash_comment",
                     "Comments in .nk start with '//' or '/*'; '$' interpolation is replaced by fmt(\"...\", x)",
                     ln, cl, off, keel::as<keel::u32>(pos - off));
            return;
        }
        if (c == '.') {
            if (isAsciiDigit(n1)) {
                keel::discard(advance());
                while (!atEnd() && (isAsciiDigit(peek()) || peek() == '_' || peek() == 'e' || peek() == 'E'))
                    keel::discard(advance());
                emitErr("nk:lex:leading_dot_number",
                        "Numeric literal cannot start with '.'; write '0.5' instead of '.5'",
                        ln, cl, off);
                return;
            }
            if (n1 == '.') {
                keel::discard(advance());
                keel::discard(advance());
                if (peek() == '.') {
                    keel::discard(advance());
                    emitErr("nk:lex:ellipsis",
                            "Line continuation '...' is not needed in .nk; expressions wrap freely across lines",
                            ln, cl, off);
                } else {
                    emitErr("nk:lex:dotdot",
                            "Ranges in .nk use ':' (e.g. '1:10'), not '..'",
                            ln, cl, off);
                }
                return;
            }
            if (n1 == '\\') {
                keel::discard(advance());
                keel::discard(advance());
                emitErr("nk:lex:dot_backslash",
                        "Element-wise left division '.\\' does not exist in .nk; write 'B ./ A'",
                        ln, cl, off);
                return;
            }
            if (n1 == '*') {
                keel::discard(advance()); keel::discard(advance());
                if (peek() == '=') { keel::discard(advance()); emit(NkTokenKind::DotStarEq, ln, cl, off); }
                else emit(NkTokenKind::DotStar, ln, cl, off);
                return;
            }
            if (n1 == '/') {
                keel::discard(advance()); keel::discard(advance());
                if (peek() == '=') { keel::discard(advance()); emit(NkTokenKind::DotSlashEq, ln, cl, off); }
                else emit(NkTokenKind::DotSlash, ln, cl, off);
                return;
            }
            if (n1 == '^') {
                keel::discard(advance()); keel::discard(advance());
                if (peek() == '=') { keel::discard(advance()); emit(NkTokenKind::DotCaretEq, ln, cl, off); }
                else emit(NkTokenKind::DotCaret, ln, cl, off);
                return;
            }
            if (n1 == '\'') {
                keel::discard(advance()); keel::discard(advance());
                emit(NkTokenKind::DotApostrophe, ln, cl, off);
                return;
            }
            if (n1 == '(') {
                keel::discard(advance()); keel::discard(advance());
                emit(NkTokenKind::DotLParen, ln, cl, off);
                return;
            }
            keel::discard(advance());
            emit(NkTokenKind::Dot, ln, cl, off);
            return;
        }

        keel::discard(advance());
        switch (c) {
        case '(': emit(NkTokenKind::LParen, ln, cl, off); return;
        case ')': emit(NkTokenKind::RParen, ln, cl, off); return;
        case '[': emit(NkTokenKind::LBracket, ln, cl, off); return;
        case ']': emit(NkTokenKind::RBracket, ln, cl, off); return;
        case '{': emit(NkTokenKind::LBrace, ln, cl, off); return;
        case '}': emit(NkTokenKind::RBrace, ln, cl, off); return;
        case ',': emit(NkTokenKind::Comma, ln, cl, off); return;
        case ';': emit(NkTokenKind::Semicolon, ln, cl, off); return;
        case '\\': emit(NkTokenKind::Backslash, ln, cl, off); return;
        case '^': emit(NkTokenKind::Caret, ln, cl, off); return;
        case ':':
            if (n1 == ':') {
                keel::discard(advance());
                emitErr("nk:lex:double_colon", "Use '.' instead of '::' (e.g. 'mod.Type')", ln, cl, off);
            } else if (n1 == '=') {
                keel::discard(advance());
                emitErr("nk:lex:walrus", "Operator ':=' does not exist in .nk; use 'x = 1;' or 'x: f64 = 1;'", ln, cl, off);
            } else {
                emit(NkTokenKind::Colon, ln, cl, off);
            }
            return;
        case '+':
            if (n1 == '+') {
                keel::discard(advance());
                emitErr("nk:lex:plus_plus", "Operator '++' does not exist in .nk; use 'i += 1;'", ln, cl, off);
            } else if (n1 == '=') {
                keel::discard(advance());
                emit(NkTokenKind::PlusEq, ln, cl, off);
            } else {
                emit(NkTokenKind::Plus, ln, cl, off);
            }
            return;
        case '-':
            if (n1 == '-') {
                keel::discard(advance());
                emitErr("nk:lex:minus_minus", "Operator '--' does not exist in .nk; use 'i -= 1;'", ln, cl, off);
            } else if (n1 == '>') {
                keel::discard(advance());
                emitErr("nk:lex:arrow", "Arrow '->' does not exist in .nk; write 'fn(x) f64' and 'p.field'", ln, cl, off);
            } else if (n1 == '=') {
                keel::discard(advance());
                emit(NkTokenKind::MinusEq, ln, cl, off);
            } else {
                emit(NkTokenKind::Minus, ln, cl, off);
            }
            return;
        case '*':
            if (n1 == '*') {
                keel::discard(advance());
                emitErr("nk:lex:star_star", "Operator '**' does not exist in .nk; use '^' or '.^' (or '*(*p)' for double deref)", ln, cl, off);
            } else if (n1 == '=') {
                keel::discard(advance());
                emit(NkTokenKind::StarEq, ln, cl, off);
            } else {
                emit(NkTokenKind::Star, ln, cl, off);
            }
            return;
        case '/':
            if (n1 == '=') { keel::discard(advance()); emit(NkTokenKind::SlashEq, ln, cl, off); }
            else emit(NkTokenKind::Slash, ln, cl, off);
            return;
        case '=':
            if (n1 == '=') { keel::discard(advance()); emit(NkTokenKind::EqEq, ln, cl, off); }
            else if (n1 == '>') {
                keel::discard(advance());
                emitErr("nk:lex:fat_arrow", "Operator '=>' does not exist in .nk; write 'match x { .A { expr } }'", ln, cl, off);
            } else emit(NkTokenKind::Assign, ln, cl, off);
            return;
        case '!':
            if (n1 == '=') { keel::discard(advance()); emit(NkTokenKind::BangEq, ln, cl, off); }
            else emit(NkTokenKind::Bang, ln, cl, off);
            return;
        case '<':
            if (n1 == '=') { keel::discard(advance()); emit(NkTokenKind::Le, ln, cl, off); }
            else emit(NkTokenKind::Lt, ln, cl, off);
            return;
        case '>':
            if (n1 == '=') { keel::discard(advance()); emit(NkTokenKind::Ge, ln, cl, off); }
            else emit(NkTokenKind::Gt, ln, cl, off);
            return;
        case '&':
            if (n1 == '&') { keel::discard(advance()); emit(NkTokenKind::AmpAmp, ln, cl, off); }
            else if (n1 == '=') { keel::discard(advance()); emit(NkTokenKind::AmpEq, ln, cl, off); }
            else emit(NkTokenKind::Amp, ln, cl, off);
            return;
        case '|':
            if (n1 == '|') { keel::discard(advance()); emit(NkTokenKind::PipePipe, ln, cl, off); }
            else if (n1 == '=') { keel::discard(advance()); emit(NkTokenKind::PipeEq, ln, cl, off); }
            else emit(NkTokenKind::Pipe, ln, cl, off);
            return;
        case '~':
            if (n1 == '=') {
                keel::discard(advance());
                emitErr("nk:lex:tilde_eq", "Operator '~=' is not used in .nk; write 'a != b'", ln, cl, off);
            } else {
                emitErr("nk:lex:tilde", "Tilde '~' is not used in .nk; write '!x', '_, i = max(x);', or 'bitnot(x)'", ln, cl, off);
            }
            return;
        case '@':
            emitErr("nk:lex:at_sign", "Symbol '@' is not used in .nk; closures are written 'fn(x) { return x ^ 2; }'", ln, cl, off);
            return;
        case '?':
            emitErr("nk:lex:question", "Ternary '?' is not used in .nk; use 'if cond { a } else { b }' or 'where(mask, a, b)'", ln, cl, off);
            return;
        case '$':
            emitErr("nk:lex:dollar", "Symbol '$' is not used in .nk; use fmt(\"...\", x) for formatting", ln, cl, off);
            return;
        default:
            emitErr("nk:lex:unexpected_char", "Unexpected character in .nk source", ln, cl, off);
            return;
        }
    }
};

} // namespace

NkLexResult lexNkSource(keel::StringRef source, keel::Allocator *alloc)
{
    NkScanner sc(source, alloc);
    for (;;) {
        sc.skipWsAndComments();
        if (sc.atEnd())
            break;
        sc.scanToken();
    }
    NkToken eof;
    eof.kind = NkTokenKind::EndOfFile;
    eof.line = sc.line;
    eof.col = sc.col;
    eof.offset = keel::as<keel::u32>(sc.pos);
    eof.length = 0u;
    sc.res.tokens.push_back(eof);
    return keel::move(sc.res);
}

} // namespace numkit
