#include <keel/core.h>
#include <keel/number.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "frontend/m_parser_runner.hpp"
#include <numkit/engine/m_parser.hpp>
#include "common/stack_guard.hpp"
#include <numkit/value/error.hpp>

namespace numkit {

ParserRunner::NestingGuard::NestingGuard(ParserRunner &parser)
    : p(parser)
{
    // Watermark before the depth limit: on small-stack hosts (WASM
    // workers) the descent can exhaust the stack before the fixed
    // 200-level limit fires — refuse with a diagnostic either way.
    StackGuard::check("parser");
    if (++p.nestingDepth_ > MAX_NESTING_DEPTH) {
        auto msg = keel::format(
            "Parse error at line {} col {}: Expression or block nesting exceeds maximum supported depth ({})",
            p.current().line, p.current().col, MAX_NESTING_DEPTH);
        throw numkit::Error(msg.c_str());
    }
}

// ============================================================
// Конструктор
// ============================================================

Parser::Parser(keel::ArrayRef<Token> tokens)
{
    tokens_.reserve(tokens.size() + 1);
    for (const auto &tok : tokens)
        tokens_.push_back(tok.clone());
    if (tokens_.empty() || tokens_.back().type != TokenType::END_OF_INPUT) {
        Token eof;
        eof.type = TokenType::END_OF_INPUT;
        eof.value.clear();
        eof.line = tokens_.empty() ? 1 : tokens_.back().line;
        eof.col = 0;
        tokens_.push_back(keel::move(eof));
    }
}

Parser::Parser(keel::Array<Token> &&tokens)
    : tokens_(keel::move(tokens))
{
    if (tokens_.empty() || tokens_.back().type != TokenType::END_OF_INPUT) {
        Token eof;
        eof.type = TokenType::END_OF_INPUT;
        eof.value.clear();
        eof.line = tokens_.empty() ? 1 : tokens_.back().line;
        eof.col = 0;
        tokens_.push_back(keel::move(eof));
    }
}

// ============================================================
// Навигация по токенам
// ============================================================

ParserRunner::SourceLoc ParserRunner::loc() const
{
    return {current().line, current().col};
}

// Single chokepoint for forward motion through the token stream.
// After advancing pos_ by one, skip past any COMMENT tokens — they
// are pure lexical metadata for downstream tools (script-graph viewer,
// formatters), not part of script grammar.
void ParserRunner::advance()
{
    if (pos_ < tokens_.size()) ++pos_;
    skipPastComments();
}

void ParserRunner::skipPastComments()
{
    while (pos_ < tokens_.size() && tokens_[pos_].type == TokenType::COMMENT)
        ++pos_;
}

const Token &ParserRunner::current() const
{
    if (pos_ >= tokens_.size())
        return tokens_.back();
    return tokens_[pos_];
}

const Token &ParserRunner::peekToken(keel::i32 off) const
{
    // COMMENT-aware lookahead: COMMENT tokens are transparent at the
    // parser level so peekToken(1) returns the next *real* token,
    // not the comment between current and next. Negative offsets do
    // the mirrored skip-backwards.
    keel::i64 p = keel::as<keel::i64>(pos_);
    if (off == 0) {
        if (p < 0 || p >= keel::as<keel::i64>(tokens_.size())) return tokens_.back();
        return tokens_[keel::as<keel::usize>(p)];
    }
    const keel::i32 dir   = (off > 0) ? 1 : -1;
    const keel::i32 steps = (off > 0) ? off : -off;
    for (keel::i32 s = 0; s < steps; ++s) {
        do {
            p += dir;
            if (p < 0 || p >= keel::as<keel::i64>(tokens_.size()))
                return tokens_.back();
        } while (tokens_[keel::as<keel::usize>(p)].type == TokenType::COMMENT);
    }
    return tokens_[keel::as<keel::usize>(p)];
}

bool ParserRunner::isAtEnd() const
{
    return current().type == TokenType::END_OF_INPUT;
}

bool ParserRunner::check(TokenType t) const
{
    return current().type == t;
}

bool ParserRunner::match(TokenType t)
{
    if (check(t)) {
        advance();
        return true;
    }
    return false;
}

Token ParserRunner::consume(TokenType t, keel::StringRef msg)
{
    if (check(t)) {
        Token result = tokens_[pos_].clone();
        advance();
        return result;
    }
    if (msg.empty()) {
        keel::String err = keel::format(
            "Parse error at line {} col {}: expected token type {}, got '{}'",
            current().line, current().col, keel::as<keel::i32>(t), current().value);
        throw numkit::Error(err.c_str());
    }
    keel::String err = keel::format(
        "Parse error at line {} col {}: expected {}, got '{}'",
        current().line, current().col, msg, current().value);
    throw numkit::Error(err.c_str());
}

void ParserRunner::skipNewlines()
{
    while (!isAtEnd()
           && (check(TokenType::NEWLINE) || check(TokenType::SEMICOLON) || check(TokenType::COMMA)))
        advance();
}

void ParserRunner::skipTerminators()
{
    while (!isAtEnd()
           && (check(TokenType::NEWLINE) || check(TokenType::SEMICOLON) || check(TokenType::COMMA)))
        advance();
}

bool ParserRunner::consumeStmtTerminator(ASTNode &node)
{
    if (check(TokenType::SEMICOLON) || check(TokenType::COMMA)) {
        // Record the terminator's position into the node BEFORE
        // advancing past it. endCol = col + 1 because col is the
        // 1-indexed position OF the terminator char; we want the
        // column one past it (so a slice [startCol, endCol) includes
        // the terminator).
        const Token &tok = current();
        node.endLine = tok.line;
        node.endCol  = tok.col + 1;
        bool isSemi  = tok.type == TokenType::SEMICOLON;
        advance();
        return isSemi;
    }
    return false;
}

bool ParserRunner::isTerminator(keel::ArrayRef<TokenType> terminators) const
{
    auto cur = current().type;
    for (auto t : terminators) {
        if (cur == t)
            return true;
    }
    return false;
}

// ============================================================
// FIX #2: Полноценный парсинг числовых литералов
// Обрабатывает hex (0x), binary (0b), octal (0o), подчёркивания
// ============================================================

keel::f64 ParserRunner::parseDouble(keel::StringRef text, keel::i32 line, keel::i32 col)
{
    // Убираем подчёркивания и суффикс i/j (для мнимых)
    keel::String clean;
    clean.reserve(text.size());
    for (char c : text) {
        if (c != '_')
            clean.push_back(c);
    }

    // Убрать суффикс i/j (IMAG_LITERAL)
    if (!clean.empty() && (clean.back() == 'i' || clean.back() == 'j'))
        clean.pop_back();

    auto throwInvalid = [&]() -> void {
        keel::String err = keel::format(
            "Invalid number literal '{}' at line {} col {}", text, line, col);
        throw numkit::Error(err.c_str());
    };

    if (clean.empty()) {
        throwInvalid();
    }

    // Binary: 0b...
    if (clean.size() > 2 && clean[0] == '0' && (clean[1] == 'b' || clean[1] == 'B')) {
        keel::StringRef digits = clean.substr(2);
        if (digits.empty() || digits[0] == '-' || digits[0] == '+')
            throwInvalid();
        auto res = keel::parse_u64(digits, 2);
        if (!res.is_ok())
            throwInvalid();
        return keel::as<keel::f64>(res.value());
    }

    // Octal: 0o...
    if (clean.size() > 2 && clean[0] == '0' && (clean[1] == 'o' || clean[1] == 'O')) {
        keel::StringRef digits = clean.substr(2);
        if (digits.empty() || digits[0] == '-' || digits[0] == '+')
            throwInvalid();
        auto res = keel::parse_u64(digits, 8);
        if (!res.is_ok())
            throwInvalid();
        return keel::as<keel::f64>(res.value());
    }

    // Hex: 0x...
    if (clean.size() > 2 && clean[0] == '0' && (clean[1] == 'x' || clean[1] == 'X')) {
        keel::StringRef digits = clean.substr(2);
        if (digits.empty() || digits[0] == '-' || digits[0] == '+')
            throwInvalid();
        auto res = keel::parse_u64(digits, 16);
        if (!res.is_ok())
            throwInvalid();
        return keel::as<keel::f64>(res.value());
    }

    // Decimal / scientific floating-point literal
    auto res = keel::parse_f64(clean);
    if (!res.is_ok())
        throwInvalid();
    return res.value();
}

void ParserRunner::parseNumberLiteral(keel::StringRef text, ASTNode &dst, keel::i32 line, keel::i32 col)
{
    keel::String clean;
    clean.reserve(text.size());
    for (char c : text) {
        if (c != '_')
            clean.push_back(c);
    }

    auto throwInvalid = [&](keel::StringRef msg = "Invalid number literal") -> void {
        keel::String err = keel::format("{} '{}' at line {} col {}", msg, text, line, col);
        throw numkit::Error(err.c_str());
    };

    if (clean.empty())
        throwInvalid();

    keel::i32 radix = 0;
    if (clean.size() > 2 && clean[0] == '0') {
        if (clean[1] == 'x' || clean[1] == 'X') radix = 16;
        else if (clean[1] == 'b' || clean[1] == 'B') radix = 2;
        else if (clean[1] == 'o' || clean[1] == 'O') radix = 8;
    }

    if (radix != 0) {
        keel::StringRef body = clean.substr(2);
        keel::StringRef digits = body;
        keel::StringRef suffix;
        for (keel::usize i = 0; i < body.size(); ++i) {
            if (body[i] == 's' || body[i] == 'u') {
                digits = body.substr(0, i);
                suffix = body.substr(i);
                break;
            }
        }
        if (digits.empty() || digits[0] == '-' || digits[0] == '+')
            throwInvalid();
        auto res = keel::parse_u64(digits, radix);
        if (!res.is_ok())
            throwInvalid();
        const keel::u64 val = res.value();

        ValueType vt = ValueType::UINT64;
        if (suffix.empty()) {
            if (val <= 0xFFull)            vt = ValueType::UINT8;
            else if (val <= 0xFFFFull)     vt = ValueType::UINT16;
            else if (val <= 0xFFFFFFFFull) vt = ValueType::UINT32;
            else                           vt = ValueType::UINT64;
            dst.numValue = keel::as<keel::f64>(val);
        } else if (suffix == "u8") {
            if (val > 0xFFull) throwInvalid("Integer literal overflow for uint8");
            vt = ValueType::UINT8;
            dst.numValue = keel::as<keel::f64>(val);
        } else if (suffix == "s8") {
            if (val > 0xFFull) throwInvalid("Integer literal overflow for int8");
            vt = ValueType::INT8;
            dst.numValue = keel::as<keel::f64>(keel::as<keel::i8>(keel::as<keel::u8>(val)));
        } else if (suffix == "u16") {
            if (val > 0xFFFFull) throwInvalid("Integer literal overflow for uint16");
            vt = ValueType::UINT16;
            dst.numValue = keel::as<keel::f64>(val);
        } else if (suffix == "s16") {
            if (val > 0xFFFFull) throwInvalid("Integer literal overflow for int16");
            vt = ValueType::INT16;
            dst.numValue = keel::as<keel::f64>(keel::as<keel::i16>(keel::as<keel::u16>(val)));
        } else if (suffix == "u32") {
            if (val > 0xFFFFFFFFull) throwInvalid("Integer literal overflow for uint32");
            vt = ValueType::UINT32;
            dst.numValue = keel::as<keel::f64>(val);
        } else if (suffix == "s32") {
            if (val > 0xFFFFFFFFull) throwInvalid("Integer literal overflow for int32");
            vt = ValueType::INT32;
            dst.numValue = keel::as<keel::f64>(keel::as<keel::i32>(keel::as<keel::u32>(val)));
        } else if (suffix == "u64") {
            vt = ValueType::UINT64;
            dst.numValue = keel::as<keel::f64>(val);
        } else if (suffix == "s64") {
            vt = ValueType::INT64;
            dst.numValue = keel::as<keel::f64>(keel::as<keel::i64>(val));
        } else {
            throwInvalid("Invalid integer literal suffix");
        }

        dst.isIntLiteral = true;
        dst.intLiteralType = vt;
        dst.intLiteralBits = val;
        return;
    }

    dst.isIntLiteral = false;
    dst.numValue = parseDouble(text, line, col);
}

// ============================================================
// Точка входа
// ============================================================

namespace {

// End-less function files (`function main ... function sub1 ... function sub2 ...`)
// have no `end` keywords separating sibling subfunctions, so parseFunctionDef's
// parseBlock(KW_END) parses subsequent `function` definitions inside the first
// function's body block. Because an end-less function cannot own nested functions,
// hoist any FUNCTION_DEF children out of end-less functions into sibling top-level
// declarations (recursing along end-less chains).
void hoistEndlessSubfunctions(ASTNode *fn, keel::Array<ASTNodePtr> &out)
{
    if (!fn || fn->type != NodeType::FUNCTION_DEF || fn->endLine != 0 || fn->children.empty())
        return;
    ASTNode *body = fn->children[0].get();
    if (!body || body->type != NodeType::BLOCK)
        return;
    keel::Array<ASTNodePtr> kept;
    keel::Array<ASTNodePtr> hoisted;
    kept.reserve(body->children.size());
    for (auto &c : body->children) {
        if (c && c->type == NodeType::FUNCTION_DEF) {
            hoisted.push_back(keel::move(c));
        } else {
            kept.push_back(keel::move(c));
        }
    }
    body->children = keel::move(kept);
    for (auto &sib : hoisted) {
        ASTNode *sibPtr = sib.get();
        out.push_back(keel::move(sib));
        if (sibPtr->endLine == 0)
            hoistEndlessSubfunctions(sibPtr, out);
    }
}

} // namespace

ASTNodePtr ParserRunner::parse()
{
    auto [ln, cl] = loc();
    auto block = makeNode(NodeType::BLOCK, ln, cl);
    skipNewlines();
    while (!isAtEnd()) {
        auto stmt = parseStatement();
        if (stmt) {
            ASTNode *stmtPtr = stmt.get();
            block->children.push_back(keel::move(stmt));
            if (stmtPtr->type == NodeType::FUNCTION_DEF && stmtPtr->endLine == 0)
                hoistEndlessSubfunctions(stmtPtr, block->children);
        }
        skipNewlines();
    }

    // Check for duplicate function definitions
    keel::HashMap<keel::String, keel::i32> funcNames;
    for (auto &child : block->children) {
        if (child && child->type == NodeType::FUNCTION_DEF) {
            if (const keel::i32 *firstLine = funcNames.get(child->strValue)) {
                keel::String err = keel::format(
                    "Duplicate function '{}' (first defined at line {}, redefined at line {})",
                    child->strValue, *firstLine, child->line);
                throw numkit::Error(err.c_str());
            }
            funcNames.put(child->strValue.clone(), child->line);
        }
    }

    return block;
}

// ============================================================
// Block
// ============================================================

ASTNodePtr ParserRunner::parseBlock(keel::ArrayRef<TokenType> terminators)
{
    NestingGuard guard(*this);
    auto [ln, cl] = loc();
    auto block = makeNode(NodeType::BLOCK, ln, cl);
    while (!isAtEnd()) {
        if (isTerminator(terminators))
            return block;
        keel::usize before = pos_;
        auto stmt = parseStatement();
        if (stmt)
            block->children.push_back(keel::move(stmt));
        skipNewlines();
        if (pos_ == before) {
            keel::String err = keel::format("Parse error: stuck in block at line {} col {}",
                                            current().line, current().col);
            throw numkit::Error(err.c_str());
        }
    }
    return block;
}

ASTNodePtr Parser::parse()
{
    ParserRunner runner(tokens_.as_ref());
    return runner.parse();
}

bool primaryFunctionOfFile(keel::StringRef src, keel::String &name)
{
    keel::usize i = 0;
    const keel::usize n = src.size();
    if (src.starts_with("\xEF\xBB\xBF"))
        i = 3;

    auto readLine = [&]() -> keel::String {
        keel::String s;
        while (i < n && src[i] != '\n') s.push_back(src[i++]);
        if (i < n) ++i;
        if (!s.empty() && s.back() == '\r') s.pop_back();
        return s;
    };
    auto stripLineComment = [](keel::StringRef line, bool &hasCont) -> keel::StringRef {
        hasCont = false;
        const keel::usize pct = line.find('%');
        const keel::usize ell = line.find("...");
        if (ell != keel::kInvalidIndex && (pct == keel::kInvalidIndex || ell < pct)) {
            hasCont = true;
            return line.substr(0, ell).trim();
        }
        if (pct != keel::kInvalidIndex)
            return line.substr(0, pct).trim();
        return line.trim();
    };

    keel::String header;
    bool found = false;
    keel::i32 blockCommentDepth = 0;

    while (i < n) {
        const keel::String raw = readLine();
        const keel::StringRef trimmed = raw.as_ref().trim();
        if (trimmed == "%{") {
            ++blockCommentDepth;
            continue;
        }
        if (trimmed == "%}") {
            if (blockCommentDepth > 0) --blockCommentDepth;
            continue;
        }
        if (blockCommentDepth > 0)
            continue;

        bool hasCont = false;
        const keel::StringRef code = stripLineComment(trimmed, hasCont);
        if (code.empty())
            continue;

        if (!(code.starts_with("function")
              && (code.size() == 8 || keel::is_ascii_space(code[8])))) {
            return false;
        }
        found = true;
        header.assign(code);
        while (hasCont && i < n) {
            const keel::String more = readLine();
            const keel::StringRef part = stripLineComment(more.as_ref(), hasCont);
            if (!part.empty()) {
                header.push_back(' ');
                header.append(part);
            }
        }
        break;
    }

    if (!found)
        return false;

    keel::usize namePos = 8u;
    keel::usize eq = header.find('=');
    if (eq != keel::kInvalidIndex) {
        const keel::usize lp = header.find('(');
        if (lp != keel::kInvalidIndex && lp < eq) eq = keel::kInvalidIndex;
    }
    if (eq != keel::kInvalidIndex)
        namePos = eq + 1;

    while (namePos < header.size() && keel::is_ascii_space(header[namePos]))
        ++namePos;
    if (namePos >= header.size())
        return false;
    if (!keel::is_ascii_alpha(header[namePos]) && header[namePos] != '_')
        return false;
    keel::usize end = namePos;
    while (end < header.size()
           && (keel::is_ascii_alnum(header[end]) || header[end] == '_'))
        ++end;
    name.assign(header.substr(namePos, end - namePos));
    return !name.empty();
}

} // namespace numkit
