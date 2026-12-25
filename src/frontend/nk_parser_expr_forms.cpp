#include "nk_parser_internal.hpp"

namespace numkit {

bool NkParserState::parseReturnTypes(keel::Array<NkTypePtr> &outTypes)
{
    const NkToken k0 = peek();
    if (k0.kind == NkTokenKind::Error && textOf(k0) == "->") {
        errorAt(k0, "nk:lex:arrow", "Arrow '->' does not exist in .nk; write return type directly after ')'");
        keel::discard(advance());
    } else if (k0.kind == NkTokenKind::Colon) {
        errorAt(k0, "nk:parse:colon_return_type",
                "Single return type is written directly after ')' without ':': 'fn(x) f64'");
        keel::discard(advance());
    }

    const NkToken t = peek();
    if (t.kind == NkTokenKind::LParen) {
        keel::discard(advance());
        for (;;) {
            NkTypePtr rt = parseType(true);
            if (!rt) {
                errorHere("nk:parse:expected_type", "Expected return type inside '(...)'");
                return false;
            }
            outTypes.push_back(keel::move(rt));
            if (!match(NkTokenKind::Comma))
                break;
            if (peekKind() == NkTokenKind::RParen)
                break;
        }
        keel::discard(expect(NkTokenKind::RParen, "nk:parse:expected_rparen", "Expected ')' to close return types"));
        if (outTypes.size() == 1u) {
            errorAt(t, "nk:parse:single_paren_return_type",
                    "Parentheses around return type are only for multi-return '(T1, T2)'; write 'fn(x) T'");
        }
        return true;
    }
    if (t.kind == NkTokenKind::Ident || t.kind == NkTokenKind::KwFn
        || t.kind == NkTokenKind::KwRef || t.kind == NkTokenKind::KwNone) {
        NkTypePtr rt = parseType(true);
        if (rt) outTypes.push_back(keel::move(rt));
        return true;
    }
    return true;
}

bool NkParserState::parseParamList(keel::Array<NkParam> &outParams)
{
    if (!expect(NkTokenKind::LParen, "nk:parse:expected_lparen", "Expected '(' to start parameter list"))
        return false;
    if (match(NkTokenKind::RParen))
        return true;
    for (;;) {
        const NkToken nt = peek();
        if (nt.kind != NkTokenKind::Ident && nt.kind != NkTokenKind::Underscore) {
            errorHere("nk:parse:expected_param", "Expected parameter name or '_'");
            break;
        }
        keel::discard(advance());
        NkParam p;
        p.span = spanOf(nt);
        p.name = keel::String::from(textOf(nt), alloc);
        if (match(NkTokenKind::Colon)) {
            p.type = parseType(true);
            if (!p.type)
                errorHere("nk:parse:expected_type", "Expected parameter type after ':'");
        }
        if (match(NkTokenKind::Assign)) {
            p.defaultExpr = parseExpr();
        }
        outParams.push_back(keel::move(p));
        if (!match(NkTokenKind::Comma))
            break;
        if (peekKind() == NkTokenKind::RParen)
            break;
    }
    return expect(NkTokenKind::RParen, "nk:parse:expected_rparen", "Expected ')' to close parameter list");
}

NkExprPtr NkParserState::parseFnLit()
{
    const NkToken kw = advance(); // 'fn'
    NkExprPtr e = make<NkExpr>();
    e->kind = NkExprKind::FnLit;
    e->span = spanOf(kw);
    if (peekKind() == NkTokenKind::Ident) {
        errorHere("nk:parse:fn_named_decl",
                  "Named functions are declared as 'name = fn(...) { ... }', not 'fn name(...) { ... }'");
        keel::discard(advance());
    }
    keel::discard(parseParamList(e->params));
    keel::discard(parseReturnTypes(e->returnTypes));
    const keel::u32 savedIdxDepth = indexBracketDepth;
    indexBracketDepth = 0u; // `end` does not cross fn boundary.
    e->body = parseBlock(false);
    indexBracketDepth = savedIdxDepth;
    return e;
}

NkExprPtr NkParserState::parseIfExpr(bool requireElse)
{
    const NkToken kw = advance(); // 'if'
    NkExprPtr e = make<NkExpr>();
    e->kind = NkExprKind::IfExpr;
    e->span = spanOf(kw);
    NkIfBranch b;
    b.span = spanOf(kw);
    b.cond = parseExpr();
    b.body = parseBlock(true);
    e->ifBranches.push_back(keel::move(b));
    while (match(NkTokenKind::KwElse)) {
        if (peekKind() == NkTokenKind::KwIf) {
            const NkToken eikw = advance();
            NkIfBranch eb;
            eb.span = spanOf(eikw);
            eb.cond = parseExpr();
            eb.body = parseBlock(true);
            e->ifBranches.push_back(keel::move(eb));
        } else {
            e->hasElse = true;
            e->elseBody = parseBlock(true);
            return e;
        }
    }
    if (requireElse && !e->hasElse) {
        errorAt(kw, "nk:parse:if_expr_missing_else",
                "Expression 'if' requires an 'else' branch: 'if cond { a } else { b }'");
    }
    return e;
}

bool NkParserState::parseMatchArm(NkMatchArm &outArm, bool isExpr)
{
    const NkToken start = peek();
    outArm.span = spanOf(start);
    if (peekKind() == NkTokenKind::Underscore) {
        keel::discard(advance());
        outArm.isWildcard = true;
        outArm.body = parseBlock(isExpr);
        return true;
    }
    for (;;) {
        const NkToken pt = peek();
        NkMatchPatItem item;
        item.span = spanOf(pt);
        if (pt.kind == NkTokenKind::KwNone) {
            keel::discard(advance());
            item.kind = NkMatchPatKind::NoneLit;
        } else if (pt.kind == NkTokenKind::KwTrue || pt.kind == NkTokenKind::KwFalse) {
            keel::discard(advance());
            item.kind = NkMatchPatKind::BoolLit;
            item.boolVal = (pt.kind == NkTokenKind::KwTrue);
        } else if (pt.kind == NkTokenKind::StringLit || pt.kind == NkTokenKind::RawStringLit) {
            keel::discard(advance());
            item.kind = NkMatchPatKind::StringLit;
            keel::String err(alloc);
            if (!decodeNkStringLiteral(pt, src, item.strVal, err, alloc))
                errorAt(pt, "nk:lex:invalid_escape", err.as_ref());
        } else if (pt.kind == NkTokenKind::IntLit
                   || ((pt.kind == NkTokenKind::Plus || pt.kind == NkTokenKind::Minus)
                       && peekKind(1u) == NkTokenKind::IntLit)) {
            if (pt.kind == NkTokenKind::Plus || pt.kind == NkTokenKind::Minus) {
                item.isNegative = (pt.kind == NkTokenKind::Minus);
                keel::discard(advance());
            }
            const NkToken num = advance();
            item.kind = NkMatchPatKind::IntLit;
            if (!parseNkIntLiteral(num, src, item.intBits))
                errorAt(num, "nk:parse:invalid_number", "Invalid integer literal in match pattern");
        } else if (pt.kind == NkTokenKind::Dot && isFieldIdent(peekKind(1u))) {
            keel::discard(advance());
            const NkToken vn = advance();
            item.kind = NkMatchPatKind::ShortVariant;
            item.path.push_back(keel::String::from(textOf(vn), alloc));
        } else if (pt.kind == NkTokenKind::Ident) {
            keel::discard(advance());
            item.kind = NkMatchPatKind::Path;
            item.path.push_back(keel::String::from(textOf(pt), alloc));
            while (peekKind() == NkTokenKind::Dot && isFieldIdent(peekKind(1u))) {
                keel::discard(advance());
                const NkToken seg = advance();
                item.path.push_back(keel::String::from(textOf(seg), alloc));
            }
        } else {
            if (pt.kind == NkTokenKind::Ident || textOf(pt) == "case")
                errorAt(pt, "nk:parse:switch_case", "Use 'match x { .A { expr } _ { fallback } }' without 'case' or '=>'");
            else
                errorAt(pt, "nk:parse:expected_pattern", "Expected match pattern item");
            return false;
        }
        outArm.items.push_back(keel::move(item));
        if (!match(NkTokenKind::Comma))
            break;
        if (peekKind() == NkTokenKind::LBrace)
            break;
    }
    if (peekKind() == NkTokenKind::Error && textOf(peek()) == "=>") {
        errorHere("nk:lex:fat_arrow", "Operator '=>' does not exist in .nk; write 'match x { .A { expr } }'");
        keel::discard(advance());
    }
    outArm.body = parseBlock(isExpr);
    return true;
}

NkExprPtr NkParserState::parseMatchExpr(bool requireArms)
{
    const NkToken kw = advance(); // 'match'
    NkExprPtr e = make<NkExpr>();
    e->kind = NkExprKind::MatchExpr;
    e->span = spanOf(kw);
    e->lhs = parseExpr();
    keel::discard(expect(NkTokenKind::LBrace, "nk:parse:expected_lbrace", "Expected '{' after match expression"));
    while (!atEnd() && peekKind() != NkTokenKind::RBrace) {
        NkMatchArm arm;
        if (!parseMatchArm(arm, true)) {
            syncToStmtEnd();
            continue;
        }
        e->matchArms.push_back(keel::move(arm));
    }
    keel::discard(expect(NkTokenKind::RBrace, "nk:parse:expected_rbrace", "Expected '}' to close match expression"));
    if (requireArms && e->matchArms.empty()) {
        errorAt(kw, "nk:parse:empty_match_expr",
                "Expression 'match' requires at least one pattern arm");
    }
    return e;
}

NkExprPtr NkParserState::parseTryExpr()
{
    const NkToken kw = advance(); // 'try'
    NkExprPtr e = make<NkExpr>();
    e->kind = NkExprKind::TryExpr;
    e->span = spanOf(kw);
    e->body = parseBlock(true);
    keel::discard(expect(NkTokenKind::KwCatch, "nk:parse:expected_catch", "Expected 'catch' after 'try' block"));
    const NkToken cv = peek();
    if (cv.kind == NkTokenKind::Ident || cv.kind == NkTokenKind::Underscore) {
        keel::discard(advance());
        e->catchVar = keel::String::from(textOf(cv), alloc);
    } else {
        errorHere("nk:parse:expected_catch_var", "Expected identifier or '_' after 'catch'");
    }
    e->elseBody = parseBlock(true);
    return e;
}

NkExprPtr NkParserState::parseMatLit()
{
    const NkToken lb = advance(); // '['
    NkExprPtr e = make<NkExpr>();
    e->kind = NkExprKind::MatLit;
    e->span = spanOf(lb);
    if (match(NkTokenKind::RBracket))
        return e;

    while (!atEnd() && peekKind() != NkTokenKind::RBracket) {
        NkMatRow row;
        const bool oldAmbig = activeAmbiguousGeneric;
        activeAmbiguousGeneric = false;
        row.meta.listStartToken = cur;
        for (;;) {
            if (peekKind() == NkTokenKind::RBracket || peekKind() == NkTokenKind::Semicolon)
                break;
            row.elems.push_back(parseExpr());
            if (match(NkTokenKind::Comma)) {
                if (peekKind() == NkTokenKind::RBracket || peekKind() == NkTokenKind::Semicolon)
                    break;
                continue;
            }
            if (peekKind() == NkTokenKind::RBracket || peekKind() == NkTokenKind::Semicolon || atEnd())
                break;
            errorHere("nk:parse:matrix_space_sep",
                      "Matrix row elements must be separated by ','; write '[1, 2, 3]'");
            if (peekKind() == NkTokenKind::RBracket) break;
        }
        row.meta.listEndToken = cur;
        row.meta.hasAmbiguousGeneric = activeAmbiguousGeneric;
        activeAmbiguousGeneric = oldAmbig;
        if (!row.elems.empty())
            e->matRows.push_back(keel::move(row));
        if (!match(NkTokenKind::Semicolon))
            break;
    }
    keel::discard(expect(NkTokenKind::RBracket, "nk:parse:expected_rbracket", "Expected ']' to close matrix literal"));
    return e;
}

} // namespace numkit
