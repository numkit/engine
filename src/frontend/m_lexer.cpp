#include <keel/core.h>
#include <keel/format.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "frontend/m_lexer_scanner.hpp"
#include <numkit/engine/m_lexer.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

// ─── safe ctype wrappers ────────────────────────────────────────────────

bool LexerScanner::isDigit(char c)
{
    return keel::is_ascii_digit(c);
}

bool LexerScanner::isAlpha(char c)
{
    return keel::is_ascii_alpha(c);
}

bool LexerScanner::isAlnum(char c)
{
    return keel::is_ascii_alnum(c);
}

bool LexerScanner::isXDigit(char c)
{
    return keel::is_ascii_hex_digit(c);
}

// ─── error helpers ──────────────────────────────────────────────────────

void LexerScanner::error(keel::StringRef msg)
{
    error(msg, line_, col_);
}

void LexerScanner::error(keel::StringRef msg, keel::i32 line, keel::i32 col)
{
    keel::String err = keel::format("{} at line {} col {}", msg, line, col);
    throw numkit::Error(err.c_str());
}

// ─── constructor / basic methods ────────────────────────────────────────

Lexer::Lexer(keel::StringRef source, keel::i32 initialLine)
    : initialLine_(initialLine >= 1 ? initialLine : 1)
{
    if (source.size() >= 3
        && keel::as<keel::u8>(source[0]) == 0xEF
        && keel::as<keel::u8>(source[1]) == 0xBB
        && keel::as<keel::u8>(source[2]) == 0xBF) {
        source = source.substr(3);
    }
    if (source.find('\r') != keel::kInvalidIndex) {
        src_.reserve(source.size());
        for (keel::usize i = 0; i < source.size(); ++i) {
            if (source[i] == '\r') {
                src_.push_back('\n');
                if (i + 1 < source.size() && source[i + 1] == '\n')
                    ++i;
            } else {
                src_.push_back(source[i]);
            }
        }
    } else {
        src_.assign(source);
    }
}

char LexerScanner::peek() const
{
    return pos_ < src_.size() ? src_[pos_] : '\0';
}

char LexerScanner::peek(keel::i32 offset) const
{
    keel::i64 p = keel::as<keel::i64>(pos_) + offset;
    if (p < 0 || keel::as<keel::usize>(p) >= src_.size())
        return '\0';
    return src_[keel::as<keel::usize>(p)];
}

char LexerScanner::advance()
{
    if (pos_ >= src_.size())
        return '\0';
    char c = src_[pos_++];
    if (c == '\n') {
        line_++;
        col_ = 1;
    } else {
        col_++;
    }
    return c;
}

void LexerScanner::addToken(TokenType type, keel::StringRef val, keel::i32 line, keel::i32 col)
{
    tokens_.push_back(Token{type, keel::String::from(val), line, col, line_, col_});
}

// ─── bracket tracking ──────────────────────────────────────────────────

keel::i32 LexerScanner::bracketDepth() const
{
    return keel::as<keel::i32>(bracketStack_.size());
}

bool LexerScanner::inMatrixContext() const
{
    return !bracketStack_.empty() && (bracketStack_.back() == '[' || bracketStack_.back() == '{');
}

char LexerScanner::closingFor(char open)
{
    switch (open) {
    case '(':
        return ')';
    case '[':
        return ']';
    case '{':
        return '}';
    default:
        return '?';
    }
}

void LexerScanner::pushBracket(char open)
{
    bracketStack_.push_back(open);
}

void LexerScanner::popBracket(char expected)
{
    if (bracketStack_.empty()) {
        keel::String msg = keel::format("Unexpected closing '{}' without matching open", expected);
        error(msg);
    }
    char open = bracketStack_.back();
    char expectedClosing = closingFor(open);
    if (expected != expectedClosing) {
        keel::String msg = keel::format("Mismatched bracket: expected '{}' but found '{}'",
                                        expectedClosing, expected);
        error(msg);
    }
    bracketStack_.pop_back();
}

// ─── line-start check ───────────────────────────────────────────────────

bool LexerScanner::isAtLineStart() const
{
    return isAtLineStart(pos_);
}

bool LexerScanner::isAtLineStart(keel::usize position) const
{
    if (position == 0)
        return true;

    for (keel::usize i = position; i > 0; i--) {
        char ch = src_[i - 1];
        if (ch == '\n')
            return true;
        if (ch != ' ' && ch != '\t')
            return false;
    }
    return true;
}

bool LexerScanner::isBlockCommentDelimiterLine(keel::usize position) const
{
    if (!isAtLineStart(position))
        return false;
    for (keel::usize i = position + 2; i < src_.size(); ++i) {
        char ch = src_[i];
        if (ch == '\n')
            return true;
        if (ch != ' ' && ch != '\t' && ch != '\r')
            return false;
    }
    return true;
}

// ─── context checks ────────────────────────────────────────────────────

bool LexerScanner::isValueToken(TokenType t) const
{
    switch (t) {
    case TokenType::NUMBER:
    case TokenType::IMAG_NUMBER:
    case TokenType::STRING:
    case TokenType::DQSTRING:
    case TokenType::IDENTIFIER:
    case TokenType::RPAREN:
    case TokenType::RBRACKET:
    case TokenType::RBRACE:
    case TokenType::APOSTROPHE:
    case TokenType::DOT_APOSTROPHE:
    case TokenType::KW_END:
    case TokenType::KW_TRUE:
    case TokenType::KW_FALSE:
        return true;
    default:
        return false;
    }
}

bool LexerScanner::isTransposeContext() const
{
    if (tokens_.empty())
        return false;
    const Token &prev = tokens_.back();
    if (!isValueToken(prev.type))
        return false;
    // The reference engine: the transpose operators are GLUED to their operand - x' is
    // transpose, while "x '" (spaced) is a parse error in the reference engine and a
    // quote after whitespace starts a STRING (command syntax: disp 'abc').
    // Whitespace = a gap between the previous token's end column and this
    // quote's column (verified on R2025b: y = x ' -> Invalid expression).
    return line_ == prev.endLine && col_ == prev.endCol;
}

// ─── implicit comma inside [] and {} ────────────────────────────────────

void LexerScanner::insertImplicitComma()
{
    if (!inMatrixContext() || tokens_.empty())
        return;

    keel::i32 prevIdx = keel::as<keel::i32>(tokens_.size()) - 1;
    while (prevIdx >= 0 && tokens_[prevIdx].type == TokenType::COMMENT)
        --prevIdx;
    if (prevIdx < 0)
        return;

    auto prev = tokens_[prevIdx].type;
    if (!isValueToken(prev))
        return;

    if (prev == TokenType::RPAREN) {
        keel::i32 depth = 0;
        for (keel::i32 i = prevIdx; i >= 0; --i) {
            if (tokens_[i].type == TokenType::RPAREN)
                depth++;
            else if (tokens_[i].type == TokenType::LPAREN)
                depth--;
            if (depth == 0) {
                if (i > 0 && tokens_[i - 1].type == TokenType::AT)
                    return;
                break;
            }
        }
    }

    keel::usize scanPos = pos_;

    while (scanPos < src_.size()) {
        if (src_[scanPos] == ' ' || src_[scanPos] == '\t') {
            scanPos++;
        } else if (src_[scanPos] == '.' && scanPos + 2 < src_.size()
                   && src_[scanPos + 1] == '.' && src_[scanPos + 2] == '.') {
            while (scanPos < src_.size() && src_[scanPos] != '\n')
                scanPos++;
            if (scanPos < src_.size())
                scanPos++;
        } else {
            break;
        }
    }

    if (scanPos >= src_.size())
        return;

    char next = src_[scanPos];

    if (next == '+' || next == '-') {
        keel::usize afterOp = scanPos + 1;
        bool spaceAfterOp = (afterOp < src_.size()
                             && (src_[afterOp] == ' ' || src_[afterOp] == '\t'));
        if (!spaceAfterOp) {
            addToken(TokenType::COMMA, ",", line_, col_);
        }
        return;
    }

    if (next == '.') {
        char afterDot = (scanPos + 1 < src_.size()) ? src_[scanPos + 1] : '\0';
        if (!isDigit(afterDot))
            return;
    }

    if (next == '~' && scanPos + 1 < src_.size() && src_[scanPos + 1] == '=')
        return;

    bool nextIsValue = isDigit(next) || isAlpha(next) || next == '(' || next == '[' || next == '{'
                       || next == '\'' || next == '"' || next == '~' || next == '@' || next == '?' || next == '.';

    if (nextIsValue) {
        addToken(TokenType::COMMA, ",", line_, col_);
    }
}

// ─── block comment %{ ... %} ───────────────────────────────────────────

void LexerScanner::skipBlockComment()
{
    // Capture start position + raw text so we can emit a single
    // COMMENT token spanning the whole block. The parser silently
    // skips COMMENT tokens; downstream tools (script-graph viewer,
    // formatters, doc extractors) recover the original text.
    keel::i32 startLine = line_, startCol = col_;
    keel::usize startPos = pos_;

    advance(); // '%'
    advance(); // '{'

    while (pos_ < src_.size() && peek() != '\n')
        advance();
    if (pos_ < src_.size())
        advance(); // '\n'

    keel::i32 depth = 1;
    while (pos_ < src_.size() && depth > 0) {
        if (peek() == '%' && peek(1) == '}' && isBlockCommentDelimiterLine(pos_)) {
            depth--;
            advance(); // '%'
            advance(); // '}'
        } else if (peek() == '%' && peek(1) == '{' && isBlockCommentDelimiterLine(pos_)) {
            depth++;
            advance(); // '%'
            advance(); // '{'
            while (pos_ < src_.size() && peek() != '\n')
                advance();
            if (pos_ < src_.size())
                advance(); // '\n'
        } else {
            advance();
        }
    }

    if (depth > 0)
        error("Unterminated block comment");

    while (pos_ < src_.size() && peek() != '\n')
        advance();

    addToken(TokenType::COMMENT,
             src_.substr(startPos, pos_ - startPos),
             startLine, startCol);
}

// ─── skip spaces, comments, line continuation ──────────────────────────

void LexerScanner::skipSpacesAndComments()
{
    while (pos_ < src_.size()) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r' || c == '\x1a') {
            if (inMatrixContext() && (c == ' ' || c == '\t')) {
                while (pos_ < src_.size() && (peek() == ' ' || peek() == '\t'))
                    advance();
                insertImplicitComma();
                continue;
            }
            advance();
        } else if (c == '%') {
            if (peek(1) == '{' && isBlockCommentDelimiterLine(pos_)) {
                skipBlockComment();
            } else {
                // Line comment `% ...` — emit as a COMMENT token so
                // downstream consumers (script-graph viewer, future
                // formatters) can position around it. Parser ignores.
                keel::i32 startLine = line_, startCol = col_;
                keel::usize startPos = pos_;
                while (pos_ < src_.size() && peek() != '\n')
                    advance();
                addToken(TokenType::COMMENT,
                         src_.substr(startPos, pos_ - startPos),
                         startLine, startCol);
            }
        } else if (c == '.' && peek(1) == '.' && peek(2) == '.') {
            // Line continuation — stays silent (syntactic, not lexical
            // info; consumers that care can recover it from the source
            // text directly).
            while (pos_ < src_.size() && peek() != '\n')
                advance();
            if (pos_ < src_.size())
                advance();
            if (inMatrixContext()) {
                while (pos_ < src_.size() && (peek() == ' ' || peek() == '\t'))
                    advance();
                insertImplicitComma();
            }
        } else {
            break;
        }
    }
}

// ─── main tokenization loop ────────────────────────────────────────────

keel::Array<Token> LexerScanner::tokenize()
{
    tokens_.clear();
    bracketStack_.clear();
    pos_ = 0;
    line_ = initialLine_;
    col_ = 1;

    while (pos_ < src_.size()) {
        skipSpacesAndComments();
        if (pos_ >= src_.size())
            break;

        char c = peek();

        if (c == '\n') {
            keel::i32 nl = line_;
            keel::i32 nc = col_;

            if (bracketDepth() > 0) {
                if (inMatrixContext()) {
                    keel::i32 prevIdx = keel::as<keel::i32>(tokens_.size()) - 1;
                    while (prevIdx >= 0 && tokens_[prevIdx].type == TokenType::COMMENT)
                        --prevIdx;
                    if (prevIdx >= 0 && isValueToken(tokens_[prevIdx].type)) {
                        addToken(TokenType::SEMICOLON, ";", nl, nc);
                    }
                }
            } else {
                addToken(TokenType::NEWLINE, "\\n", nl, nc);
            }
            advance();
            continue;
        }

        if (isDigit(c)
            || (c == '.' && pos_ + 1 < src_.size() && isDigit(src_[pos_ + 1])
                && !isTransposeContext())) {
            readNumber();
            continue;
        }

        if (c == '\'') {
            if (isTransposeContext()) {
                keel::i32 al = line_, ac = col_;
                advance();
                addToken(TokenType::APOSTROPHE, "'", al, ac);
                continue;
            }
            readString(line_, col_);
            continue;
        }

        if (c == '"') {
            readDoubleQuotedString(line_, col_);
            continue;
        }

        if (isAlpha(c) || c == '_') {
            readIdentifier();
            continue;
        }

        if (readOperator())
            continue;

        if (keel::as<keel::u8>(c) > 0x20u && keel::as<keel::u8>(c) != 0x7fu) {
            const keel::i32 al = line_, ac = col_;
            const char raw[2] = {c, '\0'};
            advance();
            addToken(TokenType::RAW_CHAR, raw, al, ac);
            continue;
        }

        keel::String msg = keel::format("Unexpected character '{}'", c);
        error(msg);
    }

    if (!bracketStack_.empty()) {
        keel::String msg = keel::format("Unclosed bracket '{}'", bracketStack_.back());
        error(msg);
    }

    addToken(TokenType::END_OF_INPUT, "", line_, col_);
    return keel::move(tokens_);
}

keel::Array<Token> Lexer::tokenize()
{
    LexerScanner scanner(src_.as_ref(), initialLine_);
    return scanner.tokenize();
}

} // namespace numkit
