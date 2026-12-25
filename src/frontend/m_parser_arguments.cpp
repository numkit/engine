// src/frontend/m_parser_arguments.cpp
// Parser support for function `arguments ... end` validation blocks.
#include <keel/core.h>
#include <keel/format.h>
#include "frontend/m_parser_runner.hpp"
#include <numkit/engine/m_parser.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

bool ParserRunner::isArgumentsBlockStart() const
{
    if (!check(TokenType::IDENTIFIER) || current().value != "arguments")
        return false;
    const Token &t1 = peekToken(1);
    if (t1.type == TokenType::NEWLINE || t1.type == TokenType::SEMICOLON
        || t1.type == TokenType::COMMA) {
        return true;
    }
    if (t1.type == TokenType::LPAREN) {
        const Token &t2 = peekToken(2);
        if (t2.type != TokenType::IDENTIFIER)
            return false;
        if (t2.value != "Input" && t2.value != "Output" && t2.value != "Repeating")
            return false;
        keel::i32 off = 2;
        while (true) {
            const Token &tk = peekToken(off);
            if (tk.type == TokenType::END_OF_INPUT || tk.type == TokenType::NEWLINE)
                return false;
            if (tk.type == TokenType::RPAREN) {
                const Token &after = peekToken(off + 1);
                return after.type == TokenType::NEWLINE
                    || after.type == TokenType::SEMICOLON
                    || after.type == TokenType::COMMA;
            }
            ++off;
        }
    }
    return false;
}

ASTNodePtr ParserRunner::parseArgumentsBlock()
{
    auto [ln, cl] = loc();
    auto block = makeNode(NodeType::ARGUMENTS_BLOCK, ln, cl);
    advance(); // 'arguments'

    if (check(TokenType::LPAREN)) {
        advance(); // '('
        while (!check(TokenType::RPAREN) && !isAtEnd()) {
            if (check(TokenType::IDENTIFIER)) {
                keel::String attr = current().value.clone();
                if (attr != "Input" && attr != "Output" && attr != "Repeating") {
                    throw numkit::Error(
                        keel::format("Unknown arguments block attribute '{}' at line {} col {}",
                                     attr, current().line, current().col).c_str());
                }
                block->classAttrs.push_back(keel::move(attr));
                advance();
            } else if (match(TokenType::COMMA)) {
                continue;
            } else {
                throw numkit::Error(
                    keel::format("Invalid token inside arguments attributes at line {} col {}",
                                 current().line, current().col).c_str());
            }
        }
        consume(TokenType::RPAREN, ")");
    }
    skipTerminators();

    while (!isAtEnd() && !check(TokenType::KW_END)) {
        auto [dln, dcl] = loc();
        auto decl = makeNode(NodeType::ARG_DECL, dln, dcl);

        keel::String name = consume(TokenType::IDENTIFIER, "argument name").value;
        while (check(TokenType::DOT)) {
            advance();
            Token fieldTok = consume(TokenType::IDENTIFIER, "field name");
            name.push_back('.');
            name.append(fieldTok.value);
        }
        decl->strValue = keel::move(name);

        // Optional size specification: (d1, d2, ...)
        if (check(TokenType::LPAREN)) {
            advance();
            if (!check(TokenType::RPAREN)) {
                auto parseDimEntry = [&]() {
                    if (check(TokenType::COLON)) {
                        auto [cln, ccl] = loc();
                        advance();
                        decl->lhsTargets.push_back(makeNode(NodeType::COLON_EXPR, cln, ccl));
                    } else {
                        decl->lhsTargets.push_back(parseExpression());
                    }
                };
                parseDimEntry();
                while (match(TokenType::COMMA))
                    parseDimEntry();
            }
            consume(TokenType::RPAREN, ")");
        }

        // Optional class name (e.g. double, int32, logical, pkg.MyClass)
        if (check(TokenType::IDENTIFIER)) {
            keel::String clsName = current().value.clone();
            advance();
            while (check(TokenType::DOT)) {
                advance();
                Token part = consume(TokenType::IDENTIFIER, "class name");
                clsName.push_back('.');
                clsName.append(part.value);
            }
            decl->classAttrs.push_back(keel::move(clsName));
        }

        // Optional validator cell list: {mustBePositive, mustBeNumeric, ...}
        if (check(TokenType::LBRACE)) {
            advance();
            while (!check(TokenType::RBRACE) && !isAtEnd()) {
                if (match(TokenType::COMMA) || match(TokenType::SEMICOLON))
                    continue;
                decl->children.push_back(parseExpression());
            }
            consume(TokenType::RBRACE, "}");
        }

        // Optional default expression: = expr
        if (match(TokenType::ASSIGN)) {
            decl->elseBranch = parseExpression();
        }

        block->children.push_back(keel::move(decl));
        skipTerminators();
    }

    block->endLine = current().line;
    consume(TokenType::KW_END, "end");
    skipTerminators();
    return block;
}

} // namespace numkit
