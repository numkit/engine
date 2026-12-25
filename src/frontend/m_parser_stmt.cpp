#include <keel/core.h>
#include <keel/format.h>
#include <keel/array.h>
#include "frontend/m_parser_runner.hpp"
#include <numkit/engine/m_parser.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

// ============================================================
// Statements
// ============================================================

ASTNodePtr ParserRunner::parseStatement()
{
    NestingGuard guard(*this);
    const bool firstStatement = (stmtOrdinal_ == 0);
    ++stmtOrdinal_;
    switch (current().type) {
    case TokenType::KW_FUNCTION:
        return parseFunctionDef();
    case TokenType::KW_CLASSDEF: {
        // classdef is only legal as the first construct of a
        // file — a script with statements before it (or any classdef
        // nested in a block) is an "Illegal use of reserved keyword"
        // parse error, not a silently-ignored block
        // (bugs/opened/lang/classdef-mid-script-silent.md).
        if (!firstStatement) {
            auto [ln, cl] = loc();
            keel::String err = keel::format(
                "Illegal use of reserved keyword \"classdef\" at line {} col {}", ln, cl);
            throw numkit::Error(err.c_str());
        }
        return parseClassDef();
    }
    case TokenType::KW_IF:
        return parseIf();
    case TokenType::KW_FOR:
        return parseFor();
    case TokenType::KW_WHILE:
        return parseWhile();
    case TokenType::KW_SWITCH:
        return parseSwitch();
    case TokenType::KW_TRY:
        return parseTryCatch();
    case TokenType::KW_GLOBAL:
    case TokenType::KW_PERSISTENT:
        return parseGlobalPersistent();
    case TokenType::KW_BREAK: {
        auto [ln, cl] = loc();
        auto node = makeNode(NodeType::BREAK_STMT, ln, cl);
        advance();
        consumeStmtTerminator(*node);  // record `;` / `,` pos for graph view
        skipTerminators();
        return node;
    }
    case TokenType::KW_CONTINUE: {
        auto [ln, cl] = loc();
        auto node = makeNode(NodeType::CONTINUE_STMT, ln, cl);
        advance();
        consumeStmtTerminator(*node);
        skipTerminators();
        return node;
    }
    case TokenType::KW_RETURN: {
        // return does not accept an expression — simply returns from the function
        auto [ln, cl] = loc();
        auto node = makeNode(NodeType::RETURN_STMT, ln, cl);
        advance();
        consumeStmtTerminator(*node);
        skipTerminators();
        return node;
    }
    default:
        if (isArgumentsBlockStart()) {
            auto [ln, cl] = loc();
            keel::String err = keel::format(
                "An arguments block must precede all executable statements in a function (at line {} col {})",
                ln, cl);
            throw numkit::Error(err.c_str());
        }
        return parseExpressionStatement();
    }
}

// ============================================================
// Command-style calls
//
// Calls without parentheses:
//   clear all          →  clear('all')
//   grid on            →  grid('on')
//   format long        →  format('long')
//   cd /path/to/dir    →  cd('/path/to/dir')
//   load data.mat x y  →  load('data.mat','x','y')
//   disp hello         →  disp('hello')
//
// Правило: IDENTIFIER на позиции statement, за которым на той же
// строке следует токен-аргумент (IDENTIFIER, STRING, NUMBER, …)
// без оператора/скобки между ними.
//
// Представление в AST: COMMAND_CALL
//   strValue   = имя функции
//   children[] = аргументы (STRING_LITERAL)
// ============================================================

namespace {

[[nodiscard]] bool isCommandTerminator(TokenType t) noexcept
{
    return t == TokenType::NEWLINE
        || t == TokenType::SEMICOLON
        || t == TokenType::COMMA
        || t == TokenType::END_OF_INPUT;
}

[[nodiscard]] bool isClosingDelimiter(TokenType t) noexcept
{
    return t == TokenType::RPAREN
        || t == TokenType::RBRACKET
        || t == TokenType::RBRACE;
}

[[nodiscard]] bool isGluedWordOrKeyword(TokenType t) noexcept
{
    switch (t) {
    case TokenType::IDENTIFIER:
    case TokenType::KW_END:
    case TokenType::KW_FOR:
    case TokenType::KW_IF:
    case TokenType::KW_ELSE:
    case TokenType::KW_ELSEIF:
    case TokenType::KW_WHILE:
    case TokenType::KW_SWITCH:
    case TokenType::KW_CASE:
    case TokenType::KW_OTHERWISE:
    case TokenType::KW_TRY:
    case TokenType::KW_CATCH:
    case TokenType::KW_BREAK:
    case TokenType::KW_CONTINUE:
    case TokenType::KW_RETURN:
    case TokenType::KW_FUNCTION:
    case TokenType::KW_CLASSDEF:
    case TokenType::KW_GLOBAL:
    case TokenType::KW_PERSISTENT:
    case TokenType::KW_TRUE:
    case TokenType::KW_FALSE:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] keel::i32 tokenEndColExclusive(const Token &t) noexcept
{
    return t.endCol > 0
        ? t.endCol
        : t.col + keel::as<keel::i32>(t.value.size());
}

} // namespace

bool ParserRunner::isCommandStyleCall() const
{
    if (current().type != TokenType::IDENTIFIER)
        return false;

    const Token &next = peekToken(1);
    if (next.line != current().line)
        return false;

    // Require whitespace between the command head and its first argument token
    // (immediately excludes `a*b`, `a.*b`, `a./b`, `s.a`, `x'`, `f(x)`, `c{1}`).
    const keel::i32 headEnd = tokenEndColExclusive(current());
    if (next.col <= headEnd)
        return false;

    const Token &operand = peekToken(2);
    const keel::i32 nextEnd = tokenEndColExclusive(next);
    const bool nextAtArgEnd = isCommandTerminator(operand.type);
    const bool operandGlued =
        !nextAtArgEnd
        && !isClosingDelimiter(operand.type)
        && operand.line == next.line
        && operand.col == nextEnd;

    switch (next.type) {
    // Wildcard tokens (`*`, `.*`): command-style when terminating the command
    // (`addpath *`, `dir *`, `dir .*`) or glued to the following segment
    // (`dir *.m`, `delete *.tmp`, `addpath */sub`, `dir .*.bak`).
    // Spaced infix (`pi * 2`, `A * B`, `A .* B`, `x * -y`) remains multiplication.
    case TokenType::STAR:
    case TokenType::DOT_STAR:
        return nextAtArgEnd || operandGlued;

    // Dot token (`.`): `s .a` and `s .(dyn)` with glued ident/lparen are struct
    // field access (matching the reference engine); standalone `.` (`cd .`, `dir .`,
    // `addpath .`) or path/wildcard continuations (`..`, `../data`, `../*.m`)
    // are command arguments.
    case TokenType::DOT:
        if (operandGlued && (operand.type == TokenType::IDENTIFIER || operand.type == TokenType::LPAREN))
            return false;
        return nextAtArgEnd
            || !operandGlued
            || operand.type == TokenType::DOT
            || operand.type == TokenType::DOT_STAR
            || operand.type == TokenType::DOT_SLASH
            || operand.type == TokenType::DOT_BACKSLASH
            || operand.type == TokenType::SLASH
            || operand.type == TokenType::BACKSLASH
            || operand.type == TokenType::STAR
            || operand.type == TokenType::QUESTION;

    // Relative path prefixes (`./`, `.\`): command-style when terminating
    // (`cd ./`) or glued to a path/wildcard segment (`dir ./*`, `addpath .\*`,
    // `cd ./1`, `load ./foo`), while spaced `A ./ B` stays element-wise division.
    case TokenType::DOT_SLASH:
    case TokenType::DOT_BACKSLASH:
        if (nextAtArgEnd)
            return true;
        return operandGlued && (
            isGluedWordOrKeyword(operand.type)
            || operand.type == TokenType::NUMBER
            || operand.type == TokenType::STAR
            || operand.type == TokenType::QUESTION
            || operand.type == TokenType::DOT
            || operand.type == TokenType::DOT_STAR
            || operand.type == TokenType::DOT_SLASH
            || operand.type == TokenType::DOT_BACKSLASH
            || operand.type == TokenType::SLASH
            || operand.type == TokenType::BACKSLASH
            || operand.type == TokenType::MINUS
            || operand.type == TokenType::RAW_CHAR
            || operand.type == TokenType::TILDE
        );

    // Flag/root prefixes (`-`, `/`, `\`): `addpath -end dir`, `which -all sin`,
    // `cd /`, `cd /path`, `cd \path`, `dir /*.m`. Spaced `x - 1`, `a / b`, `A \ b`
    // remain binary operators; variable-headed `x -1` / `N /2` are rewritten
    // in `rewriteVarHeadedCommands` / `compileCommandCall`.
    case TokenType::MINUS:
    case TokenType::SLASH:
    case TokenType::BACKSLASH:
        if ((next.type == TokenType::SLASH || next.type == TokenType::BACKSLASH) && nextAtArgEnd)
            return true;
        return operandGlued && (
            isGluedWordOrKeyword(operand.type)
            || operand.type == TokenType::NUMBER
            || operand.type == TokenType::STRING
            || operand.type == TokenType::DQSTRING
            || operand.type == TokenType::RAW_CHAR
            || operand.type == TokenType::STAR
            || operand.type == TokenType::QUESTION
            || operand.type == TokenType::DOT
            || operand.type == TokenType::DOT_STAR
            || operand.type == TokenType::TILDE
        );

    // Direct command argument tokens
    case TokenType::IDENTIFIER:
    case TokenType::STRING:
    case TokenType::DQSTRING:
    case TokenType::NUMBER:
    case TokenType::KW_TRUE:
    case TokenType::KW_FALSE:
    case TokenType::KW_GLOBAL:
    case TokenType::RAW_CHAR:
    case TokenType::QUESTION:
    case TokenType::TILDE:
        return true;

    case TokenType::KW_IF:
        return current().value == "dbstop" || current().value == "dbclear";

    default:
        return false;
    }
}

ASTNodePtr ParserRunner::parseCommandStyleCall()
{
    auto [ln, cl] = loc();

    // Имя функции
    keel::String funcName = current().value.clone();
    advance();

    auto node = makeNode(NodeType::COMMAND_CALL, ln, cl);
    node->strValue = keel::move(funcName);

    // Собираем аргументы до конца statement (NEWLINE, SEMICOLON, EOF).
    // Reference semantics: everything after the command head up to the
    // statement terminator is split on WHITESPACE into char-literal
    // arguments — no operator interpretation of ':' '/' '.' '-' inside.
    // Tokens don't carry whitespace, but they carry (line, col, value),
    // so a gap between the previous token's end column and the next
    // token's start column reconstructs the space that splits arguments.
    bool haveArg = false;
    keel::String argStr;
    keel::i32 argLine = 0, argCol = 0;
    keel::i32 prevLine = ln;
    keel::i32 prevEnd = -1; // col just past the source text of the previous token

    auto tokenEndCol = [](const Token &t) {
        if (t.endCol > 0)
            return t.endCol - 1;
        // Quoted strings store the UNQUOTED value but span the quotes in
        // the source (opening quote at t.col, closing after the value).
        if (t.type == TokenType::STRING || t.type == TokenType::DQSTRING)
            return t.col + keel::as<keel::i32>(t.value.size()) + 1;
        return t.col + keel::as<keel::i32>(t.value.size()) - 1;
    };
    auto flushArg = [&]() {
        if (!haveArg)
            return;
        auto arg = makeNode(NodeType::STRING_LITERAL, argLine, argCol);
        arg->strValue = keel::move(argStr);
        node->children.push_back(keel::move(arg));
        haveArg = false;
        argStr.clear();
    };

    while (!isAtEnd() && !check(TokenType::NEWLINE) && !check(TokenType::SEMICOLON)
           && !check(TokenType::COMMA)) {
        const Token &tok = current();
        // A whitespace gap or line continuation (`...`) before this token starts a new argument.
        if (haveArg && (tok.line != prevLine || tok.col > prevEnd))
            flushArg();
        if (!haveArg) {
            argLine = tok.line;
            argCol = tok.col;
            haveArg = true;
        }
        argStr.append(tok.value);
        prevLine = tok.line;
        prevEnd = tokenEndCol(tok) + 1;
        advance();
    }
    flushArg();

    node->suppressOutput = consumeStmtTerminator(*node);
    skipNewlines();
    return node;
}

ASTNodePtr ParserRunner::parseExpressionStatement()
{
    // Command-style вызов: clear all, grid on, cd dir, и т.д.
    // Проверяем ДО multi-assign и expression parsing.
    if (isCommandStyleCall())
        return parseCommandStyleCall();

    // Попытка multi-assign: [a, b] = expr  или  [~, b] = expr
    if (check(TokenType::LBRACKET)) {
        keel::usize save = pos_;
        auto ma = tryMultiAssign();
        if (ma)
            return ma;
        pos_ = save;
    }

    auto [startLine, startCol] = loc();
    auto expr = parseExpression();

    if (check(TokenType::ASSIGN)) {
        advance();

        // `[lvalue] = rhs` — a single-element bracketed target is just a
        // plain assignment to that one lvalue. tryMultiAssign() above only
        // accepts bare identifiers, so a non-identifier target like
        // `[r.B] = r.b`, `[a(1)] = x` or `[c{1}] = x` falls through here as
        // an ASSIGN whose LHS is a 1x1 MATRIX_LITERAL — which the VM
        // compiler cannot assign to. Unwrap it to the inner lvalue so the
        // backend sees `lvalue = rhs`. A single-target `[X] = Y` is treated
        // identically to `X = Y`.
        if (expr && expr->type == NodeType::MATRIX_LITERAL
            && expr->children.size() == 1
            && expr->children[0]
            && expr->children[0]->children.size() == 1
            && expr->children[0]->children[0]) {
            NodeType it = expr->children[0]->children[0]->type;
            if (it == NodeType::IDENTIFIER || it == NodeType::FIELD_ACCESS
                || it == NodeType::CALL || it == NodeType::CELL_INDEX
                || it == NodeType::DYNAMIC_FIELD_ACCESS) {
                expr = keel::move(expr->children[0]->children[0]);
            }
        }

        // FIX #12: Distinguish `A(idx) = []` (delete elements, only when `[]`
        // is the entire RHS expression) from `x = []`, `x = []'`, or `C{k} = []`
        // (normal expression / cell-content assignment handled by parseExpression()).
        bool isIndexedLhs = (expr->type == NodeType::CALL);
        if (isIndexedLhs && check(TokenType::LBRACKET) && peekToken(1).type == TokenType::RBRACKET) {
            TokenType afterEmpty = peekToken(2).type;
            if (afterEmpty == TokenType::SEMICOLON || afterEmpty == TokenType::COMMA
                || afterEmpty == TokenType::NEWLINE || afterEmpty == TokenType::END_OF_INPUT
                || afterEmpty == TokenType::KW_END || afterEmpty == TokenType::KW_ELSE
                || afterEmpty == TokenType::KW_ELSEIF || afterEmpty == TokenType::KW_CATCH
                || afterEmpty == TokenType::KW_CASE || afterEmpty == TokenType::KW_OTHERWISE) {
                advance();  // [
                advance();  // ]
                auto node = makeNode(NodeType::DELETE_ASSIGN, startLine, startCol);
                node->children.push_back(keel::move(expr));
                node->suppressOutput = consumeStmtTerminator(*node);
                skipNewlines();
                return node;
            }
        }
        auto rhs = parseExpression();
        auto node = makeNode(NodeType::ASSIGN, startLine, startCol);
        node->children.push_back(keel::move(expr));
        node->children.push_back(keel::move(rhs));
        node->suppressOutput = consumeStmtTerminator(*node);
        skipNewlines();
        return node;
    }

    auto stmt = makeNode(NodeType::EXPR_STMT, startLine, startCol);
    stmt->children.push_back(keel::move(expr));
    stmt->suppressOutput = consumeStmtTerminator(*stmt);
    skipNewlines();
    return stmt;
}

ASTNodePtr ParserRunner::tryMultiAssign()
{
    // Мягкий разбор — возвращает nullptr без исключений при неудаче.
    // Поддерживает ~ (tilde) для игнорируемых выходов: [~, b] = func()
    if (!check(TokenType::LBRACKET))
        return nullptr;

    auto [startLine, startCol] = loc();
    advance();

    keel::Array<keel::String> names;
    keel::Array<ASTNodePtr> targets;
    bool anyComplex = false;

    // Разбор одного выходного элемента: ~ , bare identifier, или
    // сложный lvalue (s.f / a(i) / c{i} / s.(e) / s.a.b ...).
    // Возвращает false при не-lvalue — caller откатывает pos_ и
    // трактует `[...]` как обычный matrix literal.
    auto parseElem = [&]() -> bool {
        if (check(TokenType::TILDE)) {
            advance();
            names.push_back(keel::String::from("~"));
            targets.push_back(nullptr);
            return true;
        }
        if (!check(TokenType::IDENTIFIER))
            return false;
        auto expr = parsePostfix();
        if (!expr)
            return false;
        switch (expr->type) {
        case NodeType::IDENTIFIER:
            names.push_back(expr->strValue.clone());
            break;
        case NodeType::FIELD_ACCESS:
        case NodeType::DYNAMIC_FIELD_ACCESS:
        case NodeType::CALL:
        case NodeType::INDEX:
        case NodeType::CELL_INDEX:
            anyComplex = true;
            names.emplace_back(); // empty — authoritative target is in lhsTargets
            break;
        default:
            return false; // not an assignable lvalue (e.g. a transpose / binop)
        }
        targets.push_back(keel::move(expr));
        return true;
    };

    // Первый элемент
    if (!parseElem())
        return nullptr;

    // Остальные элементы через запятую или пробел ([a, b] = ... и [a b] = ...)
    while (!check(TokenType::RBRACKET) && !isAtEnd()) {
        match(TokenType::COMMA);
        if (check(TokenType::RBRACKET))
            break;
        if (!parseElem())
            return nullptr;
    }

    if (!check(TokenType::RBRACKET))
        return nullptr;
    advance();

    if (!check(TokenType::ASSIGN))
        return nullptr;

    // Точка невозврата: после '=' это точно multi-assign.
    // Ошибка в RHS — реальная синтаксическая ошибка.
    advance();

    auto rhs = parseExpression();
    if (names.size() > 1 && rhs && rhs->type == NodeType::IDENTIFIER) {
        auto callNode = makeNode(NodeType::CALL, rhs->line, rhs->col);
        callNode->children.push_back(keel::move(rhs));
        rhs = keel::move(callNode);
    }
    auto node = makeNode(NodeType::MULTI_ASSIGN, startLine, startCol);
    node->returnNames = keel::move(names);
    // Прикрепляем полноценные lvalue-цели только когда есть хотя бы одна
    // сложная — простой путь (все идентификаторы / ~) остаётся на
    // returnNames без изменений (нулевой риск регрессии).
    if (anyComplex)
        node->lhsTargets = keel::move(targets);
    node->children.push_back(keel::move(rhs));
    node->suppressOutput = consumeStmtTerminator(*node);
    skipNewlines();
    return node;
}

} // namespace numkit
