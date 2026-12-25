#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/string.h>

namespace numkit {

enum class TokenType {
    NUMBER,
    IMAG_NUMBER,
    STRING,
    IDENTIFIER,
    PLUS,
    MINUS,
    STAR,
    SLASH,
    BACKSLASH,
    DOT_BACKSLASH,
    CARET,
    DOT_STAR,
    DOT_SLASH,
    DOT_CARET,
    DOT_APOSTROPHE,
    EQ,
    NEQ,
    LT,
    GT,
    LEQ,
    GEQ,
    AND,
    OR,
    TILDE,
    AND_SHORT,
    OR_SHORT,
    ASSIGN,
    LPAREN,
    RPAREN,
    LBRACKET,
    RBRACKET,
    LBRACE,
    RBRACE,
    COMMA,
    SEMICOLON,
    COLON,
    DOT,
    NEWLINE,
    APOSTROPHE,
    AT,
    QUESTION,
    ELLIPSIS,
    KW_IF,
    KW_ELSEIF,
    KW_ELSE,
    KW_END,
    KW_FOR,
    KW_WHILE,
    KW_BREAK,
    KW_CONTINUE,
    KW_RETURN,
    KW_FUNCTION,
    KW_TRUE,
    KW_FALSE,
    KW_SWITCH,
    KW_CASE,
    KW_OTHERWISE,
    KW_TRY,
    KW_CATCH,
    KW_GLOBAL,
    KW_PERSISTENT,
    KW_CLASSDEF,
    DQSTRING,
    COMMENT,
    RAW_CHAR,
    END_OF_INPUT
};

struct Token
{
    TokenType type = TokenType::END_OF_INPUT;
    keel::String value;
    keel::i32 line = 0;
    keel::i32 col = 0;
    keel::i32 endLine = 0;
    keel::i32 endCol = 0;

    Token clone(keel::Allocator *alloc = nullptr) const
    {
        Token cp;
        cp.type = type;
        cp.value = value.clone(alloc);
        cp.line = line;
        cp.col = col;
        cp.endLine = endLine;
        cp.endCol = endCol;
        return cp;
    }
};

class Lexer
{
public:
    explicit Lexer(keel::StringRef source, keel::i32 initialLine = 1);
    keel::Array<Token> tokenize();

private:
    keel::String src_;
    keel::i32 initialLine_ = 1;
};

using MLexer = Lexer;

} // namespace numkit
