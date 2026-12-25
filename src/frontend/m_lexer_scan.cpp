#include <keel/core.h>
#include <keel/format.h>
#include <keel/ref.h>
#include <keel/utf8.h>
#include "frontend/m_lexer_scanner.hpp"
#include <numkit/engine/m_lexer.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

TokenType lookupKeyword(keel::StringRef word) noexcept
{
    // Note: `true` and `false` are NOT keywords. The reference engine treats them
    // as built-in functions (registered in toolboxes/builtin), so the
    // lexer emits IDENTIFIER for them. Bare `true` resolves to a
    // 0-arg function call → logical scalar 1; `true(M, N)` is a
    // proper function call → MxN logical array. See BUGS.md #30.
    //
    // `classdef` is reserved in the reference engine. `properties`/`methods`/`events`/
    // `enumeration` are NOT keywords (they're introspection builtins);
    // the classdef parser recognises them contextually as section heads.
    switch (word.size()) {
    case 2:
        if (word == "if")
            return TokenType::KW_IF;
        break;
    case 3:
        if (word == "end")
            return TokenType::KW_END;
        if (word == "for")
            return TokenType::KW_FOR;
        if (word == "try")
            return TokenType::KW_TRY;
        break;
    case 4:
        if (word == "else")
            return TokenType::KW_ELSE;
        if (word == "case")
            return TokenType::KW_CASE;
        break;
    case 5:
        if (word == "while")
            return TokenType::KW_WHILE;
        if (word == "break")
            return TokenType::KW_BREAK;
        if (word == "catch")
            return TokenType::KW_CATCH;
        break;
    case 6:
        if (word == "elseif")
            return TokenType::KW_ELSEIF;
        if (word == "parfor")
            return TokenType::KW_FOR;
        if (word == "return")
            return TokenType::KW_RETURN;
        if (word == "switch")
            return TokenType::KW_SWITCH;
        if (word == "global")
            return TokenType::KW_GLOBAL;
        break;
    case 8:
        if (word == "continue")
            return TokenType::KW_CONTINUE;
        if (word == "function")
            return TokenType::KW_FUNCTION;
        if (word == "classdef")
            return TokenType::KW_CLASSDEF;
        break;
    case 9:
        if (word == "otherwise")
            return TokenType::KW_OTHERWISE;
        break;
    case 10:
        if (word == "persistent")
            return TokenType::KW_PERSISTENT;
        break;
    default:
        break;
    }
    return TokenType::IDENTIFIER;
}

} // namespace

// ─── underscore validation in numbers ───────────────────────────────────

void LexerScanner::validateUnderscores(keel::usize start, keel::usize end, keel::i32 startLine, keel::i32 startCol)
{
    if (start >= end)
        return;

    if (src_[start] == '_')
        error("Number literal cannot start digit group with underscore", startLine, startCol);

    if (src_[end - 1] == '_')
        error("Number literal cannot end with underscore", startLine, startCol);

    for (keel::usize i = start; i + 1 < end; i++) {
        if (src_[i] == '_' && src_[i + 1] == '_')
            error("Number literal cannot have consecutive underscores", startLine, startCol);
    }
}

// ─── read number ────────────────────────────────────────────────────────

void LexerScanner::readNumber()
{
    keel::i32 startLine = line_;
    keel::i32 startCol = col_;
    keel::usize start = pos_;

    auto emitRadixToken = [&]() {
        if (pos_ < src_.size() && (peek() == 's' || peek() == 'u')) {
            keel::usize len = 0;
            if (peek(1) == '8')
                len = 2;
            else if ((peek(1) == '1' && peek(2) == '6')
                     || (peek(1) == '3' && peek(2) == '2')
                     || (peek(1) == '6' && peek(2) == '4'))
                len = 3;
            if (len > 0) {
                char after = peek(keel::as<keel::i32>(len));
                if (!isAlnum(after) && after != '_') {
                    for (keel::usize k = 0; k < len; ++k)
                        advance();
                    addToken(TokenType::NUMBER,
                             src_.substr(start, pos_ - start),
                             startLine,
                             startCol);
                    return;
                }
            }
        }
        if (pos_ < src_.size() && (peek() == 'i' || peek() == 'j')) {
            char afterSuffix = peek(1);
            if (!isAlnum(afterSuffix) && afterSuffix != '_') {
                advance();
                addToken(TokenType::IMAG_NUMBER,
                         src_.substr(start, pos_ - start),
                         startLine,
                         startCol);
                return;
            }
        }
        addToken(TokenType::NUMBER, src_.substr(start, pos_ - start), startLine, startCol);
    };

    // ── Hex: 0x... ──
    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
        advance();
        advance();
        if (pos_ >= src_.size() || !isXDigit(peek()))
            error("Invalid hex literal", startLine, startCol);
        keel::usize digitStart = pos_;
        while (pos_ < src_.size() && (isXDigit(peek()) || peek() == '_'))
            advance();
        validateUnderscores(digitStart, pos_, startLine, startCol);
        emitRadixToken();
        return;
    }

    // ── Binary: 0b... ──
    if (peek() == '0' && (peek(1) == 'b' || peek(1) == 'B')) {
        advance();
        advance();
        if (pos_ >= src_.size() || (peek() != '0' && peek() != '1'))
            error("Invalid binary literal", startLine, startCol);
        keel::usize digitStart = pos_;
        while (pos_ < src_.size() && (peek() == '0' || peek() == '1' || peek() == '_'))
            advance();
        validateUnderscores(digitStart, pos_, startLine, startCol);
        emitRadixToken();
        return;
    }

    // ── Octal: 0o... ──
    if (peek() == '0' && (peek(1) == 'o' || peek(1) == 'O')) {
        advance();
        advance();
        if (pos_ >= src_.size() || peek() < '0' || peek() > '7')
            error("Invalid octal literal", startLine, startCol);
        keel::usize digitStart = pos_;
        while (pos_ < src_.size() && ((peek() >= '0' && peek() <= '7') || peek() == '_'))
            advance();
        validateUnderscores(digitStart, pos_, startLine, startCol);
        emitRadixToken();
        return;
    }

    // ── Decimal / floating-point ──
    bool hasDigits = false;

    keel::usize intStart = pos_;
    while (pos_ < src_.size() && (isDigit(peek()) || (peek() == '_' && !isAlpha(peek(1))))) {
        if (peek() != '_')
            hasDigits = true;
        advance();
    }
    if (pos_ > intStart)
        validateUnderscores(intStart, pos_, startLine, startCol);

    // fractional part
    if (pos_ < src_.size() && peek() == '.') {
        char next = peek(1);

        bool isDotOperator = (next == '*' || next == '/' || next == '^' || next == '\''
                              || next == '\\' || next == '.');

        bool isExponent = (next == 'e' || next == 'E')
                          && (isDigit(peek(2))
                              || ((peek(2) == '+' || peek(2) == '-') && isDigit(peek(3))));
        bool isFieldAccess = isAlpha(next) && !isExponent;

        if (!isDotOperator && !isFieldAccess) {
            advance(); // '.'
            keel::usize fracStart = pos_;
            while (pos_ < src_.size() && (isDigit(peek()) || (peek() == '_' && !isAlpha(peek(1))))) {
                if (peek() != '_')
                    hasDigits = true;
                advance();
            }
            if (pos_ > fracStart)
                validateUnderscores(fracStart, pos_, startLine, startCol);
        }
    }

    if (!hasDigits)
        error("Invalid number literal", startLine, startCol);

    // exponent
    if (pos_ < src_.size() && (peek() == 'e' || peek() == 'E')) {
        advance();
        if (pos_ < src_.size() && (peek() == '+' || peek() == '-'))
            advance();
        if (pos_ >= src_.size() || !isDigit(peek()))
            error("Invalid number exponent", startLine, startCol);
        keel::usize expStart = pos_;
        while (pos_ < src_.size() && (isDigit(peek()) || (peek() == '_' && !isAlpha(peek(1)))))
            advance();
        if (pos_ > expStart)
            validateUnderscores(expStart, pos_, startLine, startCol);
    }

    // imaginary suffix
    if (pos_ < src_.size() && (peek() == 'i' || peek() == 'j')) {
        char afterSuffix = peek(1);
        if (!isAlnum(afterSuffix) && afterSuffix != '_') {
            advance();
            addToken(TokenType::IMAG_NUMBER, src_.substr(start, pos_ - start), startLine, startCol);
            return;
        }
    }

    addToken(TokenType::NUMBER, src_.substr(start, pos_ - start), startLine, startCol);
}

// ─── read single-quoted string ──────────────────────────────────────────

void LexerScanner::readString(keel::i32 startLine, keel::i32 startCol)
{
    advance();
    keel::String s;
    while (pos_ < src_.size()) {
        if (peek() == '\'') {
            if (peek(1) == '\'') {
                s.push_back('\'');
                advance();
                advance();
            } else {
                advance();
                addToken(TokenType::STRING, s, startLine, startCol);
                return;
            }
        } else if (peek() == '\n') {
            error("Unterminated string literal", startLine, startCol);
        } else {
            s.push_back(advance());
        }
    }
    error("Unterminated string literal", startLine, startCol);
}

// ─── read double-quoted string (with escape sequences) ──────────────────

void LexerScanner::readDoubleQuotedString(keel::i32 startLine, keel::i32 startCol)
{
    advance();
    keel::String s;
    while (pos_ < src_.size()) {
        if (peek() == '"') {
            if (peek(1) == '"') {
                s.push_back('"');
                advance();
                advance();
            } else {
                advance();
                addToken(TokenType::DQSTRING, s, startLine, startCol);
                return;
            }
        } else if (peek() == '\\') {
            advance();
            if (pos_ >= src_.size())
                error("Unterminated string literal", startLine, startCol);
            char esc = advance();
            switch (esc) {
            case 'n':
                s.push_back('\n');
                break;
            case 't':
                s.push_back('\t');
                break;
            case 'r':
                s.push_back('\r');
                break;
            case '\\':
                s.push_back('\\');
                break;
            case '"':
                s.push_back('"');
                break;
            case '0':
                s.push_back('\0');
                break;
            case 'a':
                s.push_back('\a');
                break;
            case 'b':
                s.push_back('\b');
                break;
            case 'f':
                s.push_back('\f');
                break;
            case 'v':
                s.push_back('\v');
                break;
            default:
                s.push_back('\\');
                s.push_back(esc);
                break;
            }
        } else if (peek() == '\n') {
            error("Unterminated string literal", startLine, startCol);
        } else {
            s.push_back(advance());
        }
    }
    error("Unterminated string literal", startLine, startCol);
}

// ─── read identifier / keyword ──────────────────────────────────────────

void LexerScanner::readIdentifier()
{
    keel::i32 startLine = line_;
    keel::i32 startCol = col_;
    keel::usize start = pos_;

    while (pos_ < src_.size() && (isAlnum(peek()) || peek() == '_'))
        advance();

    keel::StringRef word = src_.substr(start, pos_ - start);
    addToken(lookupKeyword(word), word, startLine, startCol);
}

// ─── read operators / punctuation ───────────────────────────────────────

bool LexerScanner::readOperator()
{
    char c = peek();
    char c2 = peek(1);

    keel::i32 startLine = line_;
    keel::i32 startCol = col_;

    auto twoChar = [&](TokenType t, keel::StringRef s) {
        advance();
        advance();
        addToken(t, s, startLine, startCol);
        return true;
    };
    auto oneChar = [&](TokenType t, keel::StringRef s) {
        advance();
        addToken(t, s, startLine, startCol);
        return true;
    };

    switch (c) {
    case '@':
        return oneChar(TokenType::AT, "@");
    case '.':
        if (c2 == '*')
            return twoChar(TokenType::DOT_STAR, ".*");
        if (c2 == '/')
            return twoChar(TokenType::DOT_SLASH, "./");
        if (c2 == '\\')
            return twoChar(TokenType::DOT_BACKSLASH, ".\\");
        if (c2 == '^')
            return twoChar(TokenType::DOT_CARET, ".^");
        if (c2 == '\'')
            return twoChar(TokenType::DOT_APOSTROPHE, ".'");
        return oneChar(TokenType::DOT, ".");
    case '+':
        return oneChar(TokenType::PLUS, "+");
    case '-':
        return oneChar(TokenType::MINUS, "-");
    case '*':
        return oneChar(TokenType::STAR, "*");
    case '/':
        return oneChar(TokenType::SLASH, "/");
    case '\\':
        return oneChar(TokenType::BACKSLASH, "\\");
    case '^':
        return oneChar(TokenType::CARET, "^");
    case '=':
        if (c2 == '=')
            return twoChar(TokenType::EQ, "==");
        return oneChar(TokenType::ASSIGN, "=");
    case '~':
        if (c2 == '=')
            return twoChar(TokenType::NEQ, "~=");
        return oneChar(TokenType::TILDE, "~");
    case '<':
        if (c2 == '=')
            return twoChar(TokenType::LEQ, "<=");
        return oneChar(TokenType::LT, "<");
    case '>':
        if (c2 == '=')
            return twoChar(TokenType::GEQ, ">=");
        return oneChar(TokenType::GT, ">");
    case '&':
        if (c2 == '&')
            return twoChar(TokenType::AND_SHORT, "&&");
        return oneChar(TokenType::AND, "&");
    case '|':
        if (c2 == '|')
            return twoChar(TokenType::OR_SHORT, "||");
        return oneChar(TokenType::OR, "|");
    case '(':
        pushBracket('(');
        return oneChar(TokenType::LPAREN, "(");
    case ')':
        popBracket(')');
        return oneChar(TokenType::RPAREN, ")");
    case '[':
        pushBracket('[');
        return oneChar(TokenType::LBRACKET, "[");
    case ']':
        popBracket(']');
        return oneChar(TokenType::RBRACKET, "]");
    case '{':
        pushBracket('{');
        return oneChar(TokenType::LBRACE, "{");
    case '}':
        popBracket('}');
        return oneChar(TokenType::RBRACE, "}");
    case ',':
        return oneChar(TokenType::COMMA, ",");
    case ';':
        return oneChar(TokenType::SEMICOLON, ";");
    case ':':
        return oneChar(TokenType::COLON, ":");
    case '?':
        return oneChar(TokenType::QUESTION, "?");
    default:
        return false;
    }
}

} // namespace numkit
