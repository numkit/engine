// src/frontend/m_lexer_scanner.hpp
//
// Stack-allocated scanner state behind the sealed numkit::Lexer facade.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/engine/m_lexer.hpp>

namespace numkit {

class LexerScanner
{
public:
    explicit LexerScanner(keel::StringRef source, keel::i32 initialLine = 1) noexcept
        : src_(source)
        , initialLine_(initialLine >= 1 ? initialLine : 1)
        , line_(initialLine_)
    {}

    keel::Array<Token> tokenize();

private:
    keel::StringRef src_;
    keel::usize pos_ = 0;
    keel::i32 initialLine_ = 1;
    keel::i32 line_ = 1;
    keel::i32 col_ = 1;
    keel::Array<Token> tokens_;
    keel::Array<char> bracketStack_;

    char peek() const;
    char peek(keel::i32 offset) const;
    char advance();

    keel::i32 bracketDepth() const;
    bool inMatrixContext() const;
    void pushBracket(char open);
    void popBracket(char expected);

    bool isAtLineStart() const;
    bool isAtLineStart(keel::usize position) const;
    bool isBlockCommentDelimiterLine(keel::usize position) const;

    void skipSpacesAndComments();
    void skipBlockComment();
    void addToken(TokenType type, keel::StringRef val, keel::i32 line, keel::i32 col);
    bool isValueToken(TokenType t) const;
    bool isTransposeContext() const;

    void readNumber();
    void validateUnderscores(keel::usize start, keel::usize end, keel::i32 startLine, keel::i32 startCol);
    void readString(keel::i32 startLine, keel::i32 startCol);
    void readDoubleQuotedString(keel::i32 startLine, keel::i32 startCol);
    void readIdentifier();
    bool readOperator();

    void insertImplicitComma();

    [[noreturn]] void error(keel::StringRef msg);
    [[noreturn]] void error(keel::StringRef msg, keel::i32 line, keel::i32 col);

    static bool isDigit(char c);
    static bool isAlpha(char c);
    static bool isAlnum(char c);
    static bool isXDigit(char c);
    static char closingFor(char open);
};

} // namespace numkit
