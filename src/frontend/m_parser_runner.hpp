// src/frontend/m_parser_runner.hpp
//
// Stack-allocated recursive-descent parser runner behind the sealed numkit::Parser facade.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/engine/m_parser.hpp>

namespace numkit {

class ParserRunner
{
public:
    explicit ParserRunner(keel::ArrayRef<Token> tokens)
        : tokens_(tokens)
    {
        skipPastComments();
    }

    ASTNodePtr parse();

private:
    keel::ArrayRef<Token> tokens_;
    keel::usize pos_ = 0;
    keel::usize nestingDepth_ = 0;
    static constexpr keel::usize MAX_NESTING_DEPTH = 200;
    keel::usize stmtOrdinal_ = 0;
    bool inMethodsBlock_ = false;

    struct NestingGuard
    {
        ParserRunner &p;
        explicit NestingGuard(ParserRunner &parser);
        ~NestingGuard() { --p.nestingDepth_; }
    };

    struct SourceLoc
    {
        keel::i32 line;
        keel::i32 col;
    };
    SourceLoc loc() const;

    const Token &current() const;
    const Token &peekToken(keel::i32 off = 0) const;
    bool isAtEnd() const;
    bool check(TokenType t) const;
    bool match(TokenType t);
    Token consume(TokenType t, keel::StringRef msg = "");
    void skipNewlines();
    void skipTerminators();
    bool consumeStmtTerminator(ASTNode &node);

    void advance();
    void skipPastComments();

    bool isTerminator(keel::ArrayRef<TokenType> terminators) const;

    static keel::f64 parseDouble(keel::StringRef text, keel::i32 line, keel::i32 col);
    static void parseNumberLiteral(keel::StringRef text, ASTNode &dst, keel::i32 line, keel::i32 col);

    bool isCommandStyleCall() const;
    ASTNodePtr parseCommandStyleCall();

    ASTNodePtr parseStatement();
    ASTNodePtr parseExpressionStatement();
    ASTNodePtr tryMultiAssign();
    ASTNodePtr parseIf();
    ASTNodePtr parseFor();
    ASTNodePtr parseWhile();
    ASTNodePtr parseSwitch();
    ASTNodePtr parseFunctionDef();
    ASTNodePtr parseClassDef();
    bool isArgumentsBlockStart() const;
    ASTNodePtr parseArgumentsBlock();
    ASTNodePtr parseTryCatch();
    ASTNodePtr parseGlobalPersistent();
    ASTNodePtr parseBlock(keel::ArrayRef<TokenType> terminators);

    ASTNodePtr parseExpression();
    ASTNodePtr parseShortCircuitOr();
    ASTNodePtr parseShortCircuitAnd();
    ASTNodePtr parseElementOr();
    ASTNodePtr parseElementAnd();
    ASTNodePtr parseComparison();
    ASTNodePtr parseColon();
    ASTNodePtr parseAddSub();
    ASTNodePtr parseMulDiv();
    ASTNodePtr parseUnary();
    ASTNodePtr parsePower();
    ASTNodePtr parsePostfix();
    ASTNodePtr parsePrimary();

    ASTNodePtr parseArrayLiteral(TokenType open, TokenType close, NodeType nodeType);
    ASTNodePtr parseMatrixLiteral();
    ASTNodePtr parseCellLiteral();
    ASTNodePtr parseAnonFunc();
    keel::String reconstructAnonSource(keel::usize from, keel::usize to) const;

    bool probeHasOutputSignature() const;
};

} // namespace numkit
