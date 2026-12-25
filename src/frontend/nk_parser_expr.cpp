#include "nk_parser_internal.hpp"

namespace numkit {

bool NkParserState::parseCallArgRow(NkCallArgRow &outRow, bool &hitBoundary)
{
    hitBoundary = false;
    const bool oldAmbig = activeAmbiguousGeneric;
    activeAmbiguousGeneric = false;
    outRow.meta.listStartToken = cur;

    while (!atEnd() && peekKind() != NkTokenKind::RParen && peekKind() != NkTokenKind::Semicolon) {
        if (isCallArgsStmtBoundary()) {
            errorHere("nk:parse:unclosed_call_paren",
                      "Unclosed '(' in call arguments before start of next statement");
            hitBoundary = true;
            break;
        }
        NkCallArg arg;
        const NkToken t0 = peek();
        arg.span = spanOf(t0);
        if (t0.kind == NkTokenKind::Dot && isFieldIdent(peekKind(1u)) && peekKind(2u) == NkTokenKind::Assign) {
            keel::discard(advance());
            const NkToken nm = advance();
            keel::discard(advance()); // '='
            arg.name = keel::String::from(textOf(nm), alloc);
            arg.value = parseExpr();
        } else {
            arg.value = parseExpr();
        }
        outRow.args.push_back(keel::move(arg));
        if (!match(NkTokenKind::Comma))
            break;
        if (peekKind() == NkTokenKind::RParen || peekKind() == NkTokenKind::Semicolon)
            break;
    }

    outRow.meta.listEndToken = cur;
    outRow.meta.hasAmbiguousGeneric = activeAmbiguousGeneric;
    activeAmbiguousGeneric = oldAmbig;
    return !hitBoundary;
}

NkExprPtr NkParserState::parseCallPostfix(NkExprPtr callee, bool isBroadcast)
{
    const NkToken lp = advance(); // '(' or '.('
    NkExprPtr e = make<NkExpr>();
    e->kind = NkExprKind::Call;
    e->span = spanOf(lp);
    e->lhs = keel::move(callee);
    e->isBroadcast = isBroadcast;

    if (!match(NkTokenKind::RParen)) {
        bool hitBoundary = false;
        for (;;) {
            if (peekKind() == NkTokenKind::RParen)
                break;
            NkCallArgRow row;
            keel::discard(parseCallArgRow(row, hitBoundary));
            if (!row.args.empty())
                e->argRows.push_back(keel::move(row));
            if (hitBoundary)
                break;
            if (!match(NkTokenKind::Semicolon)) {
                if (isCallArgsStmtBoundary()) {
                    errorHere("nk:parse:unclosed_call_paren",
                              "Unclosed '(' in call arguments before start of next statement");
                    hitBoundary = true;
                }
                break;
            }
            if (peekKind() == NkTokenKind::RParen)
                break;
            e->hasTableSemicolon = true;
        }
        if (!hitBoundary) {
            keel::discard(expect(NkTokenKind::RParen, "nk:parse:expected_rparen",
                                 "Expected ')' to close call arguments"));
        }
    }
    return e;
}

NkExprPtr NkParserState::parseIndexPostfix(NkExprPtr base)
{
    const NkToken lb = advance(); // '['
    NkExprPtr e = make<NkExpr>();
    e->kind = NkExprKind::Index;
    e->span = spanOf(lb);
    e->lhs = keel::move(base);
    ++indexBracketDepth;

    const bool oldAmbig = activeAmbiguousGeneric;
    activeAmbiguousGeneric = false;
    e->listMeta.listStartToken = cur;

    if (peekKind() != NkTokenKind::RBracket) {
        for (;;) {
            if (peekKind() == NkTokenKind::Colon) {
                const NkToken ct = advance();
                NkExprPtr c = make<NkExpr>();
                c->kind = NkExprKind::ColonAll;
                c->span = spanOf(ct);
                e->indices.push_back(keel::move(c));
            } else {
                e->indices.push_back(parseExpr());
            }
            if (!match(NkTokenKind::Comma))
                break;
            if (peekKind() == NkTokenKind::RBracket)
                break;
        }
    }
    e->listMeta.listEndToken = cur;
    e->listMeta.hasAmbiguousGeneric = activeAmbiguousGeneric;
    activeAmbiguousGeneric = oldAmbig;
    --indexBracketDepth;
    keel::discard(expect(NkTokenKind::RBracket, "nk:parse:expected_rbracket", "Expected ']' to close index"));
    return e;
}

NkExprPtr NkParserState::parsePrimary()
{
    const NkToken t = peek();
    switch (t.kind) {
    case NkTokenKind::IntLit: {
        keel::discard(advance());
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::IntLit;
        e->span = spanOf(t);
        keel::discard(parseNkIntLiteral(t, src, e->intBits));
        return e;
    }
    case NkTokenKind::FloatLit: {
        keel::discard(advance());
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::FloatLit;
        e->span = spanOf(t);
        keel::discard(parseNkFloatLiteral(t, src, e->floatVal));
        return e;
    }
    case NkTokenKind::ImagLit: {
        keel::discard(advance());
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::ImagLit;
        e->span = spanOf(t);
        keel::discard(parseNkFloatLiteral(t, src, e->floatVal));
        return e;
    }
    case NkTokenKind::StringLit:
    case NkTokenKind::RawStringLit: {
        keel::discard(advance());
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::StringLit;
        e->span = spanOf(t);
        keel::String err(alloc);
        if (!decodeNkStringLiteral(t, src, e->strVal, err, alloc))
            errorAt(t, "nk:lex:invalid_escape", err.as_ref());
        return e;
    }
    case NkTokenKind::KwTrue:
    case NkTokenKind::KwFalse: {
        keel::discard(advance());
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::BoolLit;
        e->span = spanOf(t);
        e->boolVal = (t.kind == NkTokenKind::KwTrue);
        return e;
    }
    case NkTokenKind::KwNone: {
        keel::discard(advance());
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::NoneLit;
        e->span = spanOf(t);
        return e;
    }
    case NkTokenKind::KwEnd: {
        keel::discard(advance());
        if (indexBracketDepth == 0u)
            errorAt(t, "nk:parse:end_outside_index",
                    "Blocks in .nk close with '}'; 'end' is only allowed inside '[...]'");
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::EndSentinel;
        e->span = spanOf(t);
        return e;
    }
    case NkTokenKind::KwFn:    return parseFnLit();
    case NkTokenKind::KwIf:    return parseIfExpr();
    case NkTokenKind::KwMatch: return parseMatchExpr();
    case NkTokenKind::KwTry:   return parseTryExpr();
    case NkTokenKind::LBracket:return parseMatLit();
    case NkTokenKind::Dot:
        if (isFieldIdent(peekKind(1u))) {
            keel::discard(advance());
            const NkToken vn = advance();
            NkExprPtr e = make<NkExpr>();
            e->kind = NkExprKind::ShortEnumLit;
            e->span = spanOf(t);
            e->strVal = keel::String::from(textOf(vn), alloc);
            return e;
        }
        break;
    case NkTokenKind::LParen: {
        keel::discard(advance());
        if (peekKind() == NkTokenKind::Dot && isFieldIdent(peekKind(1u))
            && peekKind(2u) == NkTokenKind::Assign) {
            NkExprPtr e = make<NkExpr>();
            e->kind = NkExprKind::StructLit;
            e->span = spanOf(t);
            while (!atEnd() && peekKind() != NkTokenKind::RParen) {
                if (peekKind() != NkTokenKind::Dot || !isFieldIdent(peekKind(1u))
                    || peekKind(2u) != NkTokenKind::Assign) {
                    errorHere("nk:parse:expected_named_field", "Expected '.field = expr' in struct literal");
                    break;
                }
                const NkToken dt = advance();
                const NkToken nm = advance();
                keel::discard(advance());
                NkCallArg f;
                f.span = spanOf(dt);
                f.name = keel::String::from(textOf(nm), alloc);
                f.value = parseExpr();
                e->structFields.push_back(keel::move(f));
                if (!match(NkTokenKind::Comma))
                    break;
                if (peekKind() == NkTokenKind::RParen)
                    break;
            }
            keel::discard(expect(NkTokenKind::RParen, "nk:parse:expected_rparen", "Expected ')' to close struct literal"));
            return e;
        }
        NkExprPtr inner = parseExpr();
        keel::discard(expect(NkTokenKind::RParen, "nk:parse:expected_rparen", "Expected ')' to close expression"));
        return inner;
    }
    case NkTokenKind::Ident: {
        keel::discard(advance());
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::Ident;
        e->span = spanOf(t);
        e->strVal = keel::String::from(textOf(t), alloc);
        keel::u32 ltTok = 0u;
        if (tryParseExprTypeArgs(e->typeArgs, ltTok)) {
            e->genericLtToken = ltTok;
            if (e->typeArgs.size() >= 2u) {
                e->hasAmbiguousGeneric = true;
                activeAmbiguousGeneric = true;
            }
        }
        return e;
    }
    default:
        break;
    }
    const NkToken bad = advance();
    if (bad.kind != NkTokenKind::Error)
        errorAt(bad, "nk:parse:expected_expr", "Expected expression");
    return makeErrExpr(bad);
}

NkExprPtr NkParserState::parsePostfix()
{
    NkExprPtr expr = parsePrimary();
    for (;;) {
        const NkToken t = peek();
        if (t.kind == NkTokenKind::Dot && isFieldIdent(peekKind(1u))) {
            keel::discard(advance());
            const NkToken nm = advance();
            NkExprPtr fa = make<NkExpr>();
            fa->kind = NkExprKind::FieldAccess;
            fa->span = spanOf(nm);
            fa->lhs = keel::move(expr);
            fa->strVal = keel::String::from(textOf(nm), alloc);
            keel::u32 ltTok = 0u;
            if (tryParseExprTypeArgs(fa->typeArgs, ltTok)) {
                fa->genericLtToken = ltTok;
                if (fa->typeArgs.size() >= 2u) {
                    fa->hasAmbiguousGeneric = true;
                    activeAmbiguousGeneric = true;
                }
            }
            expr = keel::move(fa);
            continue;
        }
        if (t.kind == NkTokenKind::LParen) {
            expr = parseCallPostfix(keel::move(expr), false);
            continue;
        }
        if (t.kind == NkTokenKind::DotLParen) {
            expr = parseCallPostfix(keel::move(expr), true);
            continue;
        }
        if (t.kind == NkTokenKind::LBracket) {
            if (expr && ((expr->kind == NkExprKind::Ident || expr->kind == NkExprKind::FieldAccess)
                         && !expr->typeArgs.empty())) {
                errorAt(t, "nk:parse:constructor_parens",
                        "Constructors always use parentheses: write 'mat<f64>(1, 2)' or 'list(1, 2)'");
            } else if (expr && expr->kind == NkExprKind::Ident && expr->strVal.as_ref() == "list") {
                errorAt(t, "nk:parse:constructor_parens",
                        "Constructors always use parentheses: write 'list(1, 2)' instead of 'list[1, 2]'");
            }
            expr = parseIndexPostfix(keel::move(expr));
            continue;
        }
        if (t.kind == NkTokenKind::LBrace && expr && expr->kind == NkExprKind::Ident
            && expr->strVal.as_ref() == "dict") {
            errorAt(t, "nk:parse:constructor_parens",
                    "Constructors always use parentheses: write 'dict(\"k\", 1)' instead of 'dict{\"k\": 1}'");
            break;
        }
        if (t.kind == NkTokenKind::Apostrophe || t.kind == NkTokenKind::DotApostrophe) {
            keel::discard(advance());
            NkExprPtr u = make<NkExpr>();
            u->kind = NkExprKind::Unary;
            u->span = spanOf(t);
            u->unaryOp = (t.kind == NkTokenKind::Apostrophe) ? NkUnaryOp::TransposeConj : NkUnaryOp::TransposeNonConj;
            u->lhs = keel::move(expr);
            expr = keel::move(u);
            continue;
        }
        break;
    }
    return expr;
}

NkExprPtr NkParserState::parseDeref()
{
    if (peekKind() == NkTokenKind::Star) {
        const NkToken op = advance();
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::Unary;
        e->span = spanOf(op);
        e->unaryOp = NkUnaryOp::Deref;
        e->lhs = parseDeref();
        return e;
    }
    return parsePostfix();
}

NkExprPtr NkParserState::parsePower()
{
    NkExprPtr base = parseDeref();
    const NkTokenKind k = peekKind();
    if (k == NkTokenKind::Caret || k == NkTokenKind::DotCaret) {
        const NkToken op = advance();
        auto parseSignedDeref = [&](auto &self) -> NkExprPtr {
            if (peekKind() == NkTokenKind::Minus || peekKind() == NkTokenKind::Plus) {
                const NkToken sg = advance();
                NkExprPtr u = make<NkExpr>();
                u->kind = NkExprKind::Unary;
                u->span = spanOf(sg);
                u->unaryOp = (sg.kind == NkTokenKind::Minus) ? NkUnaryOp::Neg : NkUnaryOp::Pos;
                u->lhs = self(self);
                return u;
            }
            return parseDeref();
        };
        NkExprPtr rhs = parseSignedDeref(parseSignedDeref);
        NkExprPtr b = make<NkExpr>();
        b->kind = NkExprKind::Binary;
        b->span = spanOf(op);
        b->binaryOp = (k == NkTokenKind::Caret) ? NkBinaryOp::Pow : NkBinaryOp::ElemPow;
        b->lhs = keel::move(base);
        b->rhs = keel::move(rhs);
        if (peekKind() == NkTokenKind::Caret || peekKind() == NkTokenKind::DotCaret) {
            errorHere("nk:parse:nonassoc_power",
                      "Power operator is non-associative; add parentheses '(a ^ b) ^ c' or 'a ^ (b ^ c)'");
        }
        return b;
    }
    return base;
}

NkExprPtr NkParserState::parseUnary()
{
    const NkTokenKind k = peekKind();
    if (k == NkTokenKind::Minus || k == NkTokenKind::Plus
        || k == NkTokenKind::Bang || k == NkTokenKind::Amp) {
        const NkToken op = advance();
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::Unary;
        e->span = spanOf(op);
        e->unaryOp = (k == NkTokenKind::Minus) ? NkUnaryOp::Neg
                   : (k == NkTokenKind::Plus)  ? NkUnaryOp::Pos
                   : (k == NkTokenKind::Bang)  ? NkUnaryOp::Not
                                               : NkUnaryOp::Borrow;
        e->lhs = parseUnary();
        return e;
    }
    return parsePower();
}

NkExprPtr NkParserState::parseMul()
{
    NkExprPtr lhs = parseUnary();
    for (;;) {
        const NkTokenKind k = peekKind();
        NkBinaryOp op = NkBinaryOp::Mul;
        if (k == NkTokenKind::Star) op = NkBinaryOp::Mul;
        else if (k == NkTokenKind::Slash) op = NkBinaryOp::Div;
        else if (k == NkTokenKind::Backslash) op = NkBinaryOp::LeftDiv;
        else if (k == NkTokenKind::DotStar) op = NkBinaryOp::ElemMul;
        else if (k == NkTokenKind::DotSlash) op = NkBinaryOp::ElemDiv;
        else break;
        const NkToken ot = advance();
        NkExprPtr b = make<NkExpr>();
        b->kind = NkExprKind::Binary;
        b->span = spanOf(ot);
        b->binaryOp = op;
        b->lhs = keel::move(lhs);
        b->rhs = parseUnary();
        lhs = keel::move(b);
    }
    return lhs;
}

NkExprPtr NkParserState::parseAdd()
{
    NkExprPtr lhs = parseMul();
    for (;;) {
        const NkTokenKind k = peekKind();
        if (k != NkTokenKind::Plus && k != NkTokenKind::Minus)
            break;
        const NkToken ot = advance();
        NkExprPtr b = make<NkExpr>();
        b->kind = NkExprKind::Binary;
        b->span = spanOf(ot);
        b->binaryOp = (k == NkTokenKind::Plus) ? NkBinaryOp::Add : NkBinaryOp::Sub;
        b->lhs = keel::move(lhs);
        b->rhs = parseMul();
        lhs = keel::move(b);
    }
    return lhs;
}

NkExprPtr NkParserState::parseRange()
{
    NkExprPtr start = parseAdd();
    if (peekKind() != NkTokenKind::Colon)
        return start;
    const NkToken c1 = advance();
    NkExprPtr second = parseAdd();
    NkExprPtr r = make<NkExpr>();
    r->kind = NkExprKind::Range;
    r->span = spanOf(c1);
    r->lhs = keel::move(start);
    if (peekKind() == NkTokenKind::Colon) {
        keel::discard(advance());
        r->mid = keel::move(second);
        r->rhs = parseAdd();
    } else {
        r->rhs = keel::move(second);
    }
    if (peekKind() == NkTokenKind::Colon) {
        errorHere("nk:parse:invalid_range",
                  "Range expression allows at most two ':' separators ('start:stop' or 'start:step:stop')");
        while (match(NkTokenKind::Colon))
            keel::discard(parseAdd());
    }
    return r;
}

NkExprPtr NkParserState::parseCompare()
{
    NkExprPtr lhs = parseRange();
    const NkTokenKind k = peekKind();
    if ((k == NkTokenKind::Lt && peekKind(1u) == NkTokenKind::Lt)
        || (k == NkTokenKind::Gt && peekKind(1u) == NkTokenKind::Gt)) {
        const NkToken op = advance();
        const bool isLeft = (k == NkTokenKind::Lt);
        keel::discard(advance());
        errorAt(op, "nk:parse:bitshift_operator",
                isLeft ? "Bitshift '<<' does not exist in .nk; use 'bitshl(x, k)'"
                       : "Bitshift '>>' does not exist in .nk; use 'bitshr(x, k)'");
        NkExprPtr rhs = parseRange();
        NkExprPtr b = make<NkExpr>();
        b->kind = NkExprKind::ErrorExpr;
        b->span = spanOf(op);
        b->lhs = keel::move(lhs);
        b->rhs = keel::move(rhs);
        return b;
    }
    if (k == NkTokenKind::Ident && textOf(peek()) == "is") {
        const NkToken op = advance();
        errorAt(op, "nk:parse:is_operator", "Use 'isa<T>(x)' instead of 'x is T'");
        keel::discard(parseRange());
        return makeErrExpr(op);
    }
    NkBinaryOp op = NkBinaryOp::Eq;
    if (k == NkTokenKind::Lt) op = NkBinaryOp::Lt;
    else if (k == NkTokenKind::Le) op = NkBinaryOp::Le;
    else if (k == NkTokenKind::Gt) op = NkBinaryOp::Gt;
    else if (k == NkTokenKind::Ge) op = NkBinaryOp::Ge;
    else if (k == NkTokenKind::EqEq) op = NkBinaryOp::Eq;
    else if (k == NkTokenKind::BangEq) op = NkBinaryOp::Ne;
    else return lhs;
    const NkToken ot = advance();
    NkExprPtr b = make<NkExpr>();
    b->kind = NkExprKind::Binary;
    b->span = spanOf(ot);
    b->binaryOp = op;
    b->lhs = keel::move(lhs);
    b->rhs = parseRange();
    const NkTokenKind k2 = peekKind();
    if (k2 == NkTokenKind::Lt || k2 == NkTokenKind::Le || k2 == NkTokenKind::Gt
        || k2 == NkTokenKind::Ge || k2 == NkTokenKind::EqEq || k2 == NkTokenKind::BangEq) {
        errorHere("nk:parse:chained_comparison",
                  "Comparison operators are non-associative; write '0 < x & x < 1' or '0 < x && x < 1'");
    }
    return b;
}

NkExprPtr NkParserState::parseElemAnd()
{
    NkExprPtr lhs = parseCompare();
    while (peekKind() == NkTokenKind::Amp) {
        const NkToken ot = advance();
        NkExprPtr b = make<NkExpr>();
        b->kind = NkExprKind::Binary;
        b->span = spanOf(ot);
        b->binaryOp = NkBinaryOp::ElemAnd;
        b->lhs = keel::move(lhs);
        b->rhs = parseCompare();
        lhs = keel::move(b);
    }
    return lhs;
}

NkExprPtr NkParserState::parseElemOr()
{
    NkExprPtr lhs = parseElemAnd();
    while (peekKind() == NkTokenKind::Pipe) {
        const NkToken ot = advance();
        NkExprPtr b = make<NkExpr>();
        b->kind = NkExprKind::Binary;
        b->span = spanOf(ot);
        b->binaryOp = NkBinaryOp::ElemOr;
        b->lhs = keel::move(lhs);
        b->rhs = parseElemAnd();
        lhs = keel::move(b);
    }
    return lhs;
}

NkExprPtr NkParserState::parseLogicAnd()
{
    NkExprPtr lhs = parseElemOr();
    while (peekKind() == NkTokenKind::AmpAmp) {
        const NkToken ot = advance();
        NkExprPtr b = make<NkExpr>();
        b->kind = NkExprKind::Binary;
        b->span = spanOf(ot);
        b->binaryOp = NkBinaryOp::ShortAnd;
        b->lhs = keel::move(lhs);
        b->rhs = parseElemOr();
        lhs = keel::move(b);
    }
    return lhs;
}

NkExprPtr NkParserState::parseLogicOr()
{
    NkExprPtr lhs = parseLogicAnd();
    while (peekKind() == NkTokenKind::PipePipe) {
        const NkToken ot = advance();
        NkExprPtr b = make<NkExpr>();
        b->kind = NkExprKind::Binary;
        b->span = spanOf(ot);
        b->binaryOp = NkBinaryOp::ShortOr;
        b->lhs = keel::move(lhs);
        b->rhs = parseLogicAnd();
        lhs = keel::move(b);
    }
    return lhs;
}

NkExprPtr NkParserState::parseExpr()
{
    return parseLogicOr();
}

} // namespace numkit
