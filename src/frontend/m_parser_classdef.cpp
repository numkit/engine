// src/frontend/m_parser_classdef.cpp
// Control-flow statements, function definitions, and classdef parsing.
#include <keel/core.h>
#include <keel/format.h>
#include <keel/array.h>
#include "frontend/m_parser_runner.hpp"
#include <numkit/engine/m_parser.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

constexpr TokenType kEndTerms[] = {TokenType::KW_END};

void promoteCondShortCircuitAnd(ASTNode *node)
{
    if (!node || node->type != NodeType::BINARY_OP)
        return;
    if (node->strValue == "&" || node->strValue == "|") {
        node->condShortCircuit = true;
        for (auto &ch : node->children)
            promoteCondShortCircuitAnd(ch.get());
    } else if (node->strValue == "&&" || node->strValue == "||") {
        for (auto &ch : node->children)
            promoteCondShortCircuitAnd(ch.get());
    }
}

} // namespace

// ============================================================
// Control flow
// ============================================================

ASTNodePtr ParserRunner::parseIf()
{
    NestingGuard guard(*this);
    auto [ln, cl] = loc();
    auto node = makeNode(NodeType::IF_STMT, ln, cl);
    consume(TokenType::KW_IF, "if");

    auto cond = parseExpression();
    promoteCondShortCircuitAnd(cond.get());
    skipTerminators();
    static constexpr TokenType kIfTerms[] = {TokenType::KW_ELSEIF, TokenType::KW_ELSE, TokenType::KW_END};
    auto body = parseBlock(keel::ArrayRef<TokenType>(kIfTerms));
    node->branches.push_back(ASTBranch{keel::move(cond), keel::move(body)});

    while (check(TokenType::KW_ELSEIF)) {
        advance();
        auto c = parseExpression();
        promoteCondShortCircuitAnd(c.get());
        skipTerminators();
        auto b = parseBlock(keel::ArrayRef<TokenType>(kIfTerms));
        node->branches.push_back(ASTBranch{keel::move(c), keel::move(b)});
    }

    if (match(TokenType::KW_ELSE)) {
        skipTerminators();
        node->elseBranch = parseBlock(keel::ArrayRef<TokenType>(kEndTerms));
    }

    node->endLine = current().line;
    consume(TokenType::KW_END, "end");
    skipTerminators();
    return node;
}

ASTNodePtr ParserRunner::parseFor()
{
    NestingGuard guard(*this);
    auto [ln, cl] = loc();
    auto node = makeNode(NodeType::FOR_STMT, ln, cl);
    consume(TokenType::KW_FOR, "for");

    const bool paren = check(TokenType::LPAREN);
    if (paren)
        advance();
    node->strValue = consume(TokenType::IDENTIFIER, "loop variable").value;
    consume(TokenType::ASSIGN, "=");
    node->children.push_back(parseExpression());
    if (paren) {
        if (check(TokenType::COMMA)) {
            advance();
            keel::discard(parseExpression());
        }
        consume(TokenType::RPAREN, ")");
    }
    skipTerminators();

    node->children.push_back(parseBlock(keel::ArrayRef<TokenType>(kEndTerms)));
    node->endLine = current().line;
    consume(TokenType::KW_END, "end");
    skipTerminators();
    return node;
}

ASTNodePtr ParserRunner::parseWhile()
{
    NestingGuard guard(*this);
    auto [ln, cl] = loc();
    auto node = makeNode(NodeType::WHILE_STMT, ln, cl);
    consume(TokenType::KW_WHILE, "while");

    auto cond = parseExpression();
    promoteCondShortCircuitAnd(cond.get());
    node->children.push_back(keel::move(cond));
    skipTerminators();

    node->children.push_back(parseBlock(keel::ArrayRef<TokenType>(kEndTerms)));
    node->endLine = current().line;
    consume(TokenType::KW_END, "end");
    skipTerminators();
    return node;
}

ASTNodePtr ParserRunner::parseSwitch()
{
    NestingGuard guard(*this);
    auto [ln, cl] = loc();
    auto node = makeNode(NodeType::SWITCH_STMT, ln, cl);
    consume(TokenType::KW_SWITCH, "switch");

    node->children.push_back(parseExpression());
    skipTerminators();

    static constexpr TokenType kSwitchTerms[] = {TokenType::KW_CASE, TokenType::KW_OTHERWISE, TokenType::KW_END};
    while (check(TokenType::KW_CASE)) {
        advance();
        auto ce = parseExpression();
        skipTerminators();
        auto b = parseBlock(keel::ArrayRef<TokenType>(kSwitchTerms));
        node->branches.push_back(ASTBranch{keel::move(ce), keel::move(b)});
    }

    if (match(TokenType::KW_OTHERWISE)) {
        skipTerminators();
        node->elseBranch = parseBlock(keel::ArrayRef<TokenType>(kEndTerms));
    }

    node->endLine = current().line;
    consume(TokenType::KW_END, "end");
    skipTerminators();
    return node;
}

ASTNodePtr ParserRunner::parseTryCatch()
{
    NestingGuard guard(*this);
    auto [ln, cl] = loc();
    auto node = makeNode(NodeType::TRY_STMT, ln, cl);
    consume(TokenType::KW_TRY, "try");
    skipTerminators();

    static constexpr TokenType kTryTerms[] = {TokenType::KW_CATCH, TokenType::KW_END};
    node->children.push_back(parseBlock(keel::ArrayRef<TokenType>(kTryTerms)));

    if (match(TokenType::KW_CATCH)) {
        if (check(TokenType::IDENTIFIER)) {
            const TokenType next = peekToken(1).type;
            if (next == TokenType::NEWLINE || next == TokenType::SEMICOLON ||
                next == TokenType::COMMA || next == TokenType::KW_END ||
                next == TokenType::END_OF_INPUT) {
                node->strValue = current().value.clone();
                advance();
            }
        }
        skipTerminators();
        node->children.push_back(parseBlock(keel::ArrayRef<TokenType>(kEndTerms)));
    }

    node->endLine = current().line;
    consume(TokenType::KW_END, "end");
    skipTerminators();
    return node;
}

ASTNodePtr ParserRunner::parseGlobalPersistent()
{
    bool isGlobal = check(TokenType::KW_GLOBAL);
    auto [ln, cl] = loc();
    auto node = makeNode(isGlobal ? NodeType::GLOBAL_STMT : NodeType::PERSISTENT_STMT, ln, cl);
    advance();

    while (check(TokenType::IDENTIFIER)) {
        node->paramNames.push_back(current().value.clone());
        advance();
    }

    consumeStmtTerminator(*node);  // record `;` / `,` pos for graph view
    skipTerminators();
    return node;
}

// ============================================================
// Function definition
// ============================================================

bool ParserRunner::probeHasOutputSignature() const
{
    if (current().type == TokenType::LBRACKET) {
        keel::usize probe = pos_ + 1;
        keel::i32 depth = 1;
        while (probe < tokens_.size() && depth > 0) {
            if (tokens_[probe].type == TokenType::END_OF_INPUT)
                break;
            if (tokens_[probe].type == TokenType::LBRACKET)
                depth++;
            else if (tokens_[probe].type == TokenType::RBRACKET)
                depth--;
            probe++;
        }
        return (probe < tokens_.size() && tokens_[probe].type == TokenType::ASSIGN);
    }

    if (current().type == TokenType::IDENTIFIER && peekToken(1).type == TokenType::ASSIGN)
        return true;

    return false;
}

ASTNodePtr ParserRunner::parseFunctionDef()
{
    auto [ln, cl] = loc();
    auto node = makeNode(NodeType::FUNCTION_DEF, ln, cl);
    consume(TokenType::KW_FUNCTION, "function");

    bool hasOutput = probeHasOutputSignature();

    if (hasOutput) {
        if (check(TokenType::LBRACKET)) {
            advance();
            while (!check(TokenType::RBRACKET) && !isAtEnd()) {
                match(TokenType::COMMA);
                if (check(TokenType::RBRACKET))
                    break;
                node->returnNames.push_back(consume(TokenType::IDENTIFIER, "return var").value);
            }
            consume(TokenType::RBRACKET, "]");
        } else {
            node->returnNames.push_back(consume(TokenType::IDENTIFIER, "return var").value);
        }
        consume(TokenType::ASSIGN, "=");
    }

    if (inMethodsBlock_ && check(TokenType::KW_END)) {
        node->strValue = keel::String::from("end");
        advance();
    } else {
        node->strValue = consume(TokenType::IDENTIFIER, "function name").value;
    }
    // classdef property accessors carry a dotted name: `get.Prop` / `set.Prop`.
    if (check(TokenType::DOT)) {
        advance();
        Token propTok = consume(TokenType::IDENTIFIER, "accessor property");
        node->strValue.push_back('.');
        node->strValue.append(propTok.value);
    }

    if (match(TokenType::LPAREN)) {
        auto consumeParam = [&]() -> keel::String {
            if (match(TokenType::TILDE))
                return keel::format("__unused_{}", node->paramNames.size());
            return consume(TokenType::IDENTIFIER, "param").value;
        };
        if (!check(TokenType::RPAREN)) {
            node->paramNames.push_back(consumeParam());
            while (match(TokenType::COMMA))
                node->paramNames.push_back(consumeParam());
        }
        consume(TokenType::RPAREN, ")");
    }

    skipTerminators();
    keel::Array<ASTNodePtr> argBlocks;
    while (isArgumentsBlockStart()) {
        argBlocks.push_back(parseArgumentsBlock());
    }
    auto bodyBlock = parseBlock(keel::ArrayRef<TokenType>(kEndTerms));
    if (!argBlocks.empty() && bodyBlock) {
        keel::Array<ASTNodePtr> merged;
        merged.reserve(argBlocks.size() + bodyBlock->children.size());
        for (auto &ab : argBlocks)
            merged.push_back(keel::move(ab));
        for (auto &st : bodyBlock->children)
            merged.push_back(keel::move(st));
        bodyBlock->children = keel::move(merged);
    }
    node->children.push_back(keel::move(bodyBlock));

    if (check(TokenType::KW_END)) {
        node->endLine = current().line;
        advance();
    } else if (!isAtEnd()) {
        keel::String err = keel::format("Expected 'end' for function '{}' defined at line {}",
                                        node->strValue, node->line);
        throw numkit::Error(err.c_str());
    }

    skipTerminators();
    return node;
}

// ============================================================
// classdef
// ============================================================

ASTNodePtr ParserRunner::parseClassDef()
{
    auto [ln, cl] = loc();
    auto node = makeNode(NodeType::CLASSDEF_DEF, ln, cl);
    consume(TokenType::KW_CLASSDEF, "classdef");

    // Parse an optional attribute block `(Attr, Attr=val, ...)`, returning
    // the identifier tokens flattened (e.g. (Access=private) -> {"Access",
    // "private"}; (Static) -> {"Static"}). Non-identifier values are skipped.
    auto parseAttrBlock = [&]() -> keel::Array<keel::String> {
        keel::Array<keel::String> attrs;
        if (!check(TokenType::LPAREN))
            return attrs;
        advance(); // (
        keel::i32 depth = 1;
        while (depth > 0 && !isAtEnd()) {
            if (check(TokenType::LPAREN))
                ++depth;
            else if (check(TokenType::RPAREN))
                --depth;
            else if (check(TokenType::IDENTIFIER))
                attrs.push_back(current().value.clone());
            advance();
        }
        return attrs;
    };
    node->classAttrs = parseAttrBlock(); // class-level attributes (e.g. Sealed)

    node->strValue = consume(TokenType::IDENTIFIER, "class name").value;

    // Superclasses: `< Base1 & Base2 & ...` -> paramNames. A superclass may be
    // a package-qualified name (`< pkg.sub.Base`), so read a dotted run, not a
    // single identifier — otherwise the trailing `.Base` falls through to the
    // body parser and errors as a missing block.
    auto parseSuperclassName = [&]() -> keel::String {
        keel::String name = consume(TokenType::IDENTIFIER, "superclass").value;
        while (check(TokenType::DOT)) {
            advance();
            Token part = consume(TokenType::IDENTIFIER, "superclass");
            name.push_back('.');
            name.append(part.value);
        }
        return name;
    };
    if (check(TokenType::LT)) {
        advance();
        node->paramNames.push_back(parseSuperclassName());
        while (check(TokenType::AND)) {
            advance();
            node->paramNames.push_back(parseSuperclassName());
        }
    }
    skipTerminators();

    // Body: a sequence of `properties ... end` / `methods ... end` blocks.
    // `properties` / `methods` are contextual identifiers, not keywords.
    while (!isAtEnd() && !check(TokenType::KW_END)) {
        const bool isProps = check(TokenType::IDENTIFIER) && current().value == "properties";
        const bool isMethods = check(TokenType::IDENTIFIER) && current().value == "methods";
        const bool isEnum = check(TokenType::IDENTIFIER) && current().value == "enumeration";
        const bool isEvents = check(TokenType::IDENTIFIER) && current().value == "events";
        if (!isProps && !isMethods && !isEnum && !isEvents) {
            keel::String err = keel::format(
                "classdef '{}': expected 'properties', 'methods', 'events' or 'enumeration' block at line {}",
                node->strValue, current().line);
            throw numkit::Error(err.c_str());
        }
        advance();                              // consume the block keyword
        keel::Array<keel::String> blockAttrs = parseAttrBlock();
        skipTerminators();
        const bool savedInMethods = inMethodsBlock_;
        inMethodsBlock_ = isMethods;

        while (!isAtEnd() && !check(TokenType::KW_END)) {
            if (isProps) {
                auto [pln, pcl] = loc();
                auto prop = makeNode(NodeType::CLASSDEF_PROPERTY, pln, pcl);
                prop->strValue = consume(TokenType::IDENTIFIER, "property name").value;
                if (current().line == pln && match(TokenType::LPAREN)) {
                    keel::i32 depth = 1;
                    while (!isAtEnd() && depth > 0) {
                        if (check(TokenType::LPAREN)) ++depth;
                        else if (check(TokenType::RPAREN)) --depth;
                        advance();
                    }
                }
                if (current().line == pln && check(TokenType::IDENTIFIER)) {
                    advance();
                    while (current().line == pln && match(TokenType::DOT) && check(TokenType::IDENTIFIER))
                        advance();
                }
                if (current().line == pln && match(TokenType::LBRACE)) {
                    keel::i32 depth = 1;
                    while (!isAtEnd() && depth > 0) {
                        if (check(TokenType::LBRACE)) ++depth;
                        else if (check(TokenType::RBRACE)) --depth;
                        advance();
                    }
                }
                if (match(TokenType::ASSIGN))
                    prop->children.push_back(parseExpression());
                prop->classAttrs = blockAttrs.clone();
                node->children.push_back(keel::move(prop));
            } else if (isEnum) {
                // `Name` or `Name(arg, ...)` — a member, optionally with the
                // constructor arguments that define its underlying value.
                auto [eln, ecl] = loc();
                auto em = makeNode(NodeType::CLASSDEF_ENUM_MEMBER, eln, ecl);
                em->strValue = consume(TokenType::IDENTIFIER, "enumeration member").value;
                if (match(TokenType::LPAREN)) {
                    if (!check(TokenType::RPAREN)) {
                        em->children.push_back(parseExpression());
                        while (match(TokenType::COMMA))
                            em->children.push_back(parseExpression());
                    }
                    consume(TokenType::RPAREN, ")");
                }
                node->children.push_back(keel::move(em));
                match(TokenType::COMMA); // members may be comma-separated on a line
            } else if (isEvents) {
                auto [evln, evcl] = loc();
                auto ev = makeNode(NodeType::CLASSDEF_EVENT, evln, evcl);
                ev->strValue = consume(TokenType::IDENTIFIER, "event name").value;
                ev->classAttrs = blockAttrs.clone();
                node->children.push_back(keel::move(ev));
                match(TokenType::COMMA);
            } else if (!check(TokenType::KW_FUNCTION)) {
                auto consumeMethodName = [&]() -> keel::String {
                    if (check(TokenType::KW_END)) {
                        advance();
                        return keel::String::from("end");
                    }
                    return consume(TokenType::IDENTIFIER, "method name").value;
                };
                // Abstract method: a signature with no `function`/body —
                // `[o1,o2] = name(p...)`, `o = name(p...)`, `name(p...)`, or `name`.
                auto [fln, fcl] = loc();
                auto fn = makeNode(NodeType::FUNCTION_DEF, fln, fcl);
                fn->classAttrs = blockAttrs.clone(); // carries the `Abstract` attribute
                if (check(TokenType::LBRACKET)) {
                    advance();
                    while (!check(TokenType::RBRACKET)) {
                        fn->returnNames.push_back(
                            consume(TokenType::IDENTIFIER, "output name").value);
                        if (!match(TokenType::COMMA))
                            break;
                    }
                    consume(TokenType::RBRACKET, "]");
                    consume(TokenType::ASSIGN, "=");
                    fn->strValue = consumeMethodName();
                } else {
                    keel::String first = consumeMethodName();
                    if (match(TokenType::ASSIGN)) {
                        fn->returnNames.push_back(keel::move(first));
                        fn->strValue = consumeMethodName();
                    } else {
                        fn->strValue = keel::move(first);
                    }
                }
                if (match(TokenType::LPAREN)) {
                    while (!check(TokenType::RPAREN)) {
                        fn->paramNames.push_back(
                            consume(TokenType::IDENTIFIER, "parameter").value);
                        if (!match(TokenType::COMMA))
                            break;
                    }
                    consume(TokenType::RPAREN, ")");
                }
                node->children.push_back(keel::move(fn)); // empty body -> abstract
            } else {
                auto fn = parseFunctionDef();
                fn->classAttrs = blockAttrs.clone();
                node->children.push_back(keel::move(fn));
            }
            skipTerminators();
        }
        inMethodsBlock_ = savedInMethods;
        consume(TokenType::KW_END, isProps      ? "end (properties)"
                                   : isEnum     ? "end (enumeration)"
                                   : isEvents   ? "end (events)"
                                                : "end (methods)");
        skipTerminators();
    }

    if (check(TokenType::KW_END)) {
        node->endLine = current().line;
        advance();
    } else if (!isAtEnd()) {
        keel::String err = keel::format("Expected 'end' for classdef '{}'", node->strValue);
        throw numkit::Error(err.c_str());
    }
    skipTerminators();
    return node;
}

} // namespace numkit
