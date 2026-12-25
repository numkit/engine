#include "nk_parser_internal.hpp"

namespace numkit {

void NkParserState::syncToStmtEnd()
{
    while (!atEnd()) {
        const NkTokenKind k = peekKind();
        if (k == NkTokenKind::Semicolon) { keel::discard(advance()); return; }
        if (k == NkTokenKind::RBrace || isStmtKeywordBoundary(k)) return;
        keel::discard(advance());
    }
}

bool NkParserState::isSyntacticLValue(const NkExpr *e) noexcept
{
    if (!e) return false;
    if (e->kind == NkExprKind::Ident || e->kind == NkExprKind::FieldAccess)
        return e->typeArgs.empty();
    if (e->kind == NkExprKind::Index)
        return true;
    if (e->kind == NkExprKind::Unary && e->unaryOp == NkUnaryOp::Deref)
        return true;
    return false;
}

NkBlock NkParserState::parseBlock(bool allowTrailingExpr)
{
    NkBlock blk;
    const NkToken lb = peek();
    blk.span = spanOf(lb);
    if (!expect(NkTokenKind::LBrace, "nk:parse:expected_lbrace", "Expected '{' to start block"))
        return blk;

    const bool prevInBlock = inBlock;
    inBlock = true;
    while (!atEnd() && peekKind() != NkTokenKind::RBrace) {
        const NkTokenKind k = peekKind();
        if (allowTrailingExpr && (k == NkTokenKind::KwIf || k == NkTokenKind::KwMatch || k == NkTokenKind::KwTry)) {
            const NkToken kw = peek();
            NkExprPtr expr = (k == NkTokenKind::KwIf)    ? parseIfExpr(false)
                           : (k == NkTokenKind::KwMatch) ? parseMatchExpr(false)
                                                         : parseTryExpr();
            const bool isTrailing = (peekKind() == NkTokenKind::RBrace)
                && (k != NkTokenKind::KwIf || expr->hasElse)
                && (k != NkTokenKind::KwMatch || !expr->matchArms.empty());
            if (isTrailing) {
                blk.trailingExpr = keel::move(expr);
                break;
            }
            NkStmtPtr st = make<NkStmt>();
            st->span = spanOf(kw);
            if (k == NkTokenKind::KwIf) {
                st->kind = NkStmtKind::If;
                st->ifBranches = keel::move(expr->ifBranches);
                st->elseBlock = keel::move(expr->elseBody);
            } else if (k == NkTokenKind::KwMatch) {
                st->kind = NkStmtKind::Match;
                st->expr = keel::move(expr->lhs);
                st->matchArms = keel::move(expr->matchArms);
            } else {
                st->kind = NkStmtKind::Try;
                st->block = keel::move(expr->body);
                st->catchVar = keel::move(expr->catchVar);
                st->elseBlock = keel::move(expr->elseBody);
            }
            blk.stmts.push_back(keel::move(st));
            continue;
        }
        if (allowTrailingExpr && !isStmtKeywordBoundary(k)
            && k != NkTokenKind::KwIf && k != NkTokenKind::KwMatch && k != NkTokenKind::KwTry
            && k != NkTokenKind::Semicolon) {
            const Checkpoint cp = save();
            const bool oldSpec = speculative;
            speculative = true;
            NkExprPtr trail = parseExpr();
            const bool atClose = (peekKind() == NkTokenKind::RBrace);
            speculative = oldSpec;
            if (atClose && trail && trail->kind != NkExprKind::ErrorExpr) {
                blk.trailingExpr = keel::move(trail);
                break;
            }
            restore(cp);
        }
        NkStmtPtr st = parseStmt();
        if (st) blk.stmts.push_back(keel::move(st));
    }
    inBlock = prevInBlock;
    keel::discard(expect(NkTokenKind::RBrace, "nk:parse:expected_rbrace", "Expected '}' to close block"));
    return blk;
}

NkStmtPtr NkParserState::parseIfStmt()
{
    const NkToken kw = advance();
    NkStmtPtr st = make<NkStmt>();
    st->kind = NkStmtKind::If;
    st->span = spanOf(kw);
    NkIfBranch b;
    b.span = spanOf(kw);
    b.cond = parseExpr();
    b.body = parseBlock(false);
    st->ifBranches.push_back(keel::move(b));
    while (match(NkTokenKind::KwElse)) {
        if (peekKind() == NkTokenKind::KwIf) {
            const NkToken eikw = advance();
            NkIfBranch eb;
            eb.span = spanOf(eikw);
            eb.cond = parseExpr();
            eb.body = parseBlock(false);
            st->ifBranches.push_back(keel::move(eb));
        } else {
            st->elseBlock = parseBlock(false);
            break;
        }
    }
    return st;
}

NkStmtPtr NkParserState::parseMatchStmt()
{
    const NkToken kw = advance();
    NkStmtPtr st = make<NkStmt>();
    st->kind = NkStmtKind::Match;
    st->span = spanOf(kw);
    st->expr = parseExpr();
    keel::discard(expect(NkTokenKind::LBrace, "nk:parse:expected_lbrace", "Expected '{' after match expression"));
    while (!atEnd() && peekKind() != NkTokenKind::RBrace) {
        NkMatchArm arm;
        if (!parseMatchArm(arm, false)) { syncToStmtEnd(); continue; }
        st->matchArms.push_back(keel::move(arm));
    }
    keel::discard(expect(NkTokenKind::RBrace, "nk:parse:expected_rbrace", "Expected '}' to close match"));
    return st;
}

NkStmtPtr NkParserState::parseForStmt()
{
    const NkToken kw = advance();
    NkStmtPtr st = make<NkStmt>();
    st->kind = NkStmtKind::For;
    st->span = spanOf(kw);
    const NkToken v1 = peek();
    if (v1.kind == NkTokenKind::Ident || v1.kind == NkTokenKind::Underscore) {
        keel::discard(advance());
        st->name = keel::String::from(textOf(v1), alloc);
    } else {
        errorHere("nk:parse:expected_ident", "Expected loop variable or '_' in 'for'");
    }
    if (match(NkTokenKind::Comma)) {
        const NkToken v2 = peek();
        if (v2.kind == NkTokenKind::Ident || v2.kind == NkTokenKind::Underscore) {
            keel::discard(advance());
            st->var2 = keel::String::from(textOf(v2), alloc);
        } else {
            errorHere("nk:parse:expected_ident", "Expected second loop variable or '_' in 'for'");
        }
    }
    keel::discard(expect(NkTokenKind::KwIn, "nk:parse:expected_in", "Expected 'in' in 'for' loop"));
    st->iterExpr = parseExpr();
    st->block = parseBlock(false);
    return st;
}

NkStmtPtr NkParserState::parseWhileStmt()
{
    const NkToken kw = advance();
    NkStmtPtr st = make<NkStmt>();
    st->kind = NkStmtKind::While;
    st->span = spanOf(kw);
    st->expr = parseExpr();
    st->block = parseBlock(false);
    return st;
}

NkStmtPtr NkParserState::parseTryStmt()
{
    const NkToken kw = advance();
    NkStmtPtr st = make<NkStmt>();
    st->kind = NkStmtKind::Try;
    st->span = spanOf(kw);
    st->block = parseBlock(false);
    keel::discard(expect(NkTokenKind::KwCatch, "nk:parse:expected_catch", "Expected 'catch' after 'try' block"));
    const NkToken cv = peek();
    if (cv.kind == NkTokenKind::Ident || cv.kind == NkTokenKind::Underscore) {
        keel::discard(advance());
        st->catchVar = keel::String::from(textOf(cv), alloc);
    } else {
        errorHere("nk:parse:expected_catch_var", "Expected identifier or '_' after 'catch'");
    }
    st->elseBlock = parseBlock(false);
    return st;
}

NkStmtPtr NkParserState::parseDeferStmt()
{
    const NkToken kw = advance();
    NkStmtPtr st = make<NkStmt>();
    st->kind = NkStmtKind::Defer;
    st->span = spanOf(kw);
    if (peekKind() == NkTokenKind::LBrace) {
        st->isBlock = true;
        st->block = parseBlock(false);
    } else {
        st->expr = parsePostfix();
        keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon",
                             "Expected ';' after deferred call"));
    }
    return st;
}

NkStmtPtr NkParserState::parseReturnStmt()
{
    const NkToken kw = advance();
    NkStmtPtr st = make<NkStmt>();
    st->kind = NkStmtKind::Return;
    st->span = spanOf(kw);
    if (!match(NkTokenKind::Semicolon)) {
        const bool oldAmbig = activeAmbiguousGeneric;
        activeAmbiguousGeneric = false;
        st->listMeta.listStartToken = cur;
        for (;;) {
            st->exprs.push_back(parseExpr());
            if (!match(NkTokenKind::Comma))
                break;
        }
        st->listMeta.listEndToken = cur;
        st->listMeta.hasAmbiguousGeneric = activeAmbiguousGeneric;
        activeAmbiguousGeneric = oldAmbig;
        keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon",
                             "Expected ';' after return statement"));
    }
    return st;
}

NkStmtPtr NkParserState::parseExprOrAssignStmt()
{
    const NkToken start = peek();
    const NkTokenKind k1 = peekKind(1u);
    const NkTokenKind k2 = peekKind(2u);
    if ((start.kind == NkTokenKind::Ident)
        && ((k1 == NkTokenKind::Ident && textOf(start) != "return")
            || k1 == NkTokenKind::StringLit || k1 == NkTokenKind::RawStringLit
            || k1 == NkTokenKind::IntLit || k1 == NkTokenKind::FloatLit || k1 == NkTokenKind::ImagLit
            || (k1 == NkTokenKind::Apostrophe
                && (k2 == NkTokenKind::Ident || k2 == NkTokenKind::IntLit || k2 == NkTokenKind::FloatLit
                    || k2 == NkTokenKind::ImagLit || k2 == NkTokenKind::Apostrophe || k2 == NkTokenKind::Error))
            || (k1 == NkTokenKind::Error && textOf(peek(1u)).size() > 0u
                && textOf(peek(1u))[0] == '\''))) {
        const keel::StringRef s0 = textOf(start);
        if (s0 == "let" || s0 == "var") {
            errorAt(start, "nk:parse:let_var",
                    "In .nk there is no 'let'/'var'; use 'x = 1;' or 'x: f64 = 1;'");
            keel::discard(advance());
            return parseStmt();
        }
        if (s0 == "type" || s0 == "typedef") {
            errorAt(start, "nk:parse:type_keyword",
                    "No 'type'/'typedef' keyword in .nk; write 'Vec3 = mat<f64, 3, 1>;'");
            keel::discard(advance());
            return parseTopDefOrUse(false);
        }
        if (s0 == "switch") {
            errorAt(start, "nk:parse:switch_case",
                    "Use 'match x { .A { expr } _ { fallback } }' instead of 'switch'");
            keel::discard(advance());
            keel::discard(parseExpr());
            keel::discard(parseBlock(false));
            return make<NkStmt>();
        }
        if (s0 == "private") {
            errorAt(start, "nk:parse:access_modifier",
                    "Module symbols are private by default; remove 'private'");
            keel::discard(advance());
            return parseTopDefOrUse(false);
        }
        errorAt(start, "nk:parse:command_syntax",
                "Command-syntax calls without parentheses are forbidden; write 'fn(\"arg\")'");
        syncToStmtEnd();
        return make<NkStmt>();
    }

    // Diagnose misplaced top-level definitions inside `{ ... }` blocks.
    if (inBlock && start.kind == NkTokenKind::Ident) {
        if (k1 == NkTokenKind::Assign && k2 == NkTokenKind::Ident && textOf(peek(2u)) == "use"
            && peekKind(3u) == NkTokenKind::LParen) {
            errorAt(start, "nk:parse:top_level_only",
                    "'use(\"...\")' imports are only allowed at module top level");
            syncToStmtEnd();
            return make<NkStmt>();
        }
        if (k1 == NkTokenKind::Assign && k2 == NkTokenKind::KwStruct) {
            errorAt(start, "nk:parse:top_level_only",
                    "Type aliases, structs, enums, and generic definitions are only allowed at module top level");
            const NkToken nm = advance();
            keel::discard(advance());
            keel::discard(parseStructDef(false, nm, keel::Array<NkTypeParam>(alloc)));
            return make<NkStmt>();
        }
        if (k1 == NkTokenKind::Assign && k2 == NkTokenKind::KwEnum) {
            errorAt(start, "nk:parse:top_level_only",
                    "Type aliases, structs, enums, and generic definitions are only allowed at module top level");
            const NkToken nm = advance();
            keel::discard(advance());
            keel::discard(parseEnumDef(false, nm));
            return make<NkStmt>();
        }
        if (k1 == NkTokenKind::Lt) {
            const Checkpoint cpTop = save();
            const bool oldSpec = speculative;
            speculative = true;
            keel::discard(advance());
            keel::Array<NkTypeParam> dummyTp(alloc);
            const bool isTopGen = parseTypeParams(dummyTp) && peekKind() == NkTokenKind::Assign;
            restore(cpTop);
            speculative = oldSpec;
            if (isTopGen) {
                errorAt(start, "nk:parse:top_level_only",
                        "Type aliases, structs, enums, and generic definitions are only allowed at module top level");
                keel::discard(parseTopDefOrUse(false));
                return make<NkStmt>();
            }
        }
        if (k1 == NkTokenKind::Assign && (k2 == NkTokenKind::KwFn || k2 == NkTokenKind::KwRef)) {
            const Checkpoint cpTop = save();
            const bool oldSpec = speculative;
            speculative = true;
            keel::discard(advance());
            keel::discard(advance());
            NkTypePtr rhsTy = parseType(true);
            const bool isAlias = rhsTy && peekKind() == NkTokenKind::Semicolon
                && ((rhsTy->kind == NkTypeKind::Fn && rhsTy->hasExplicitParams)
                    || rhsTy->kind == NkTypeKind::Ref);
            restore(cpTop);
            speculative = oldSpec;
            if (isAlias) {
                errorAt(start, "nk:parse:top_level_only",
                        "Type aliases, structs, enums, and generic definitions are only allowed at module top level");
                keel::discard(parseTopDefOrUse(false));
                return make<NkStmt>();
            }
        }
    }

    // Fast path for LocalFnStmt: `IDENT (":" Type)? "=" FnLit ";"?`
    if (start.kind == NkTokenKind::Ident && peekKind(1u) == NkTokenKind::Assign
        && peekKind(2u) == NkTokenKind::KwFn) {
        const NkToken nm = advance();
        keel::discard(advance());
        NkStmtPtr st = make<NkStmt>();
        st->kind = NkStmtKind::FnDef;
        st->isLocal = true;
        st->span = spanOf(nm);
        st->name = keel::String::from(textOf(nm), alloc);
        st->expr = parseFnLit();
        keel::discard(match(NkTokenKind::Semicolon));
        return st;
    }

    // Check DeclOrRange / VarDecl / Typed Assign / Multi-Assign.
    if (start.kind == NkTokenKind::Ident && peekKind(1u) == NkTokenKind::Colon) {
        const Checkpoint cp = save();
        const bool oldSpec = speculative;
        speculative = true;
        keel::discard(advance()); // name
        keel::discard(advance()); // ':'
        NkTypePtr probeTy = parseType(true);
        const NkTokenKind after = peekKind();
        speculative = oldSpec;
        restore(cp);

        if (probeTy && (after == NkTokenKind::Semicolon
                        || (after == NkTokenKind::Assign && probeTy->kind == NkTypeKind::Fn))) {
            const NkToken nm = advance();
            keel::discard(advance()); // ':'
            NkTypePtr ty = parseType(true);
            if (after == NkTokenKind::Assign && peekKind(1u) == NkTokenKind::KwFn) {
                keel::discard(advance());
                NkStmtPtr st = make<NkStmt>();
                st->kind = NkStmtKind::FnDef;
                st->isLocal = true;
                st->span = spanOf(nm);
                st->name = keel::String::from(textOf(nm), alloc);
                st->typeAnn = keel::move(ty);
                st->expr = parseFnLit();
                keel::discard(match(NkTokenKind::Semicolon));
                return st;
            }
            if (match(NkTokenKind::Semicolon)) {
                NkStmtPtr st = make<NkStmt>();
                st->span = spanOf(nm);
                st->name = keel::String::from(textOf(nm), alloc);
                if (ty && ty->kind == NkTypeKind::Named && ty->args.empty()) {
                    st->kind = NkStmtKind::DeclOrRange;
                    st->typeAnn = keel::move(ty);
                    restore(cp);
                    speculative = true;
                    st->expr = parseRange();
                    speculative = oldSpec;
                    keel::discard(match(NkTokenKind::Semicolon));
                } else {
                    st->kind = NkStmtKind::VarDecl;
                    st->typeAnn = keel::move(ty);
                }
                return st;
            }
        }
    }

    // Try target list followed by '=' (multi-assign or single assign).
    auto validateTargets = [&](const keel::Array<NkAssignTarget> &tgts) {
        for (const auto &t : tgts) {
            if (t.kind != NkAssignTargetKind::LValue)
                continue;
            if (isSyntacticLValue(t.lvalue.get()))
                continue;
            NkToken tok{NkTokenKind::Error, t.span.line, t.span.col, t.span.offset, t.span.length};
            if (t.lvalue && t.lvalue->kind == NkExprKind::MatLit) {
                errorAt(tok, "nk:parse:bracket_multi_assign",
                        "Multi-return assignment in .nk does not use '[...]'; write 'a, b = f(...);'");
            } else {
                errorAt(tok, "nk:parse:invalid_lvalue",
                        "Invalid assignment target; expected variable, field, index, or '*ptr'");
            }
        }
    };

    auto tryParseTarget = [&](NkAssignTarget &tgt) -> bool {
        const NkToken t0 = peek();
        tgt.span = spanOf(t0);
        if (t0.kind == NkTokenKind::Underscore
            && (peekKind(1u) == NkTokenKind::Assign || peekKind(1u) == NkTokenKind::Comma)) {
            keel::discard(advance());
            tgt.kind = NkAssignTargetKind::Discard;
            return true;
        }
        if (t0.kind == NkTokenKind::Ident && peekKind(1u) == NkTokenKind::Colon) {
            const Checkpoint tcp = save();
            const bool oldSpec = speculative;
            speculative = true;
            keel::discard(advance());
            keel::discard(advance());
            NkTypePtr probeTy = parseType(true);
            const NkTokenKind after = peekKind();
            speculative = oldSpec;
            restore(tcp);
            if (probeTy && (after == NkTokenKind::Assign || after == NkTokenKind::Comma)) {
                const NkToken nm = advance();
                keel::discard(advance());
                NkTypePtr ty = parseType(true);
                if (!ty) return false;
                tgt.kind = NkAssignTargetKind::TypedVar;
                tgt.varName = keel::String::from(textOf(nm), alloc);
                tgt.varType = keel::move(ty);
                return true;
            }
        }
        NkExprPtr lv = parseExpr();
        if (!lv) return false;
        tgt.kind = NkAssignTargetKind::LValue;
        tgt.lvalue = keel::move(lv);
        return true;
    };

    const Checkpoint cp = save();
    keel::Array<NkAssignTarget> targets(alloc);
    NkAssignTarget first;
    const bool firstOk = tryParseTarget(first);
    if (firstOk && peekKind() == NkTokenKind::Comma) {
        targets.push_back(keel::move(first));
        while (match(NkTokenKind::Comma)) {
            NkAssignTarget next;
            if (!tryParseTarget(next)) break;
            targets.push_back(keel::move(next));
        }
        if (match(NkTokenKind::Assign)) {
            validateTargets(targets);
            NkStmtPtr st = make<NkStmt>();
            st->kind = NkStmtKind::Assign;
            st->span = spanOf(start);
            st->targets = keel::move(targets);
            const bool oldAmbig = activeAmbiguousGeneric;
            activeAmbiguousGeneric = false;
            st->listMeta.listStartToken = cur;
            for (;;) {
                st->exprs.push_back(parseExpr());
                if (!match(NkTokenKind::Comma)) break;
            }
            st->listMeta.listEndToken = cur;
            st->listMeta.hasAmbiguousGeneric = activeAmbiguousGeneric;
            activeAmbiguousGeneric = oldAmbig;
            keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon",
                                 "Expected ';' after assignment"));
            return st;
        }
        restore(cp);
    } else if (firstOk && match(NkTokenKind::Assign)) {
        targets.push_back(keel::move(first));
        validateTargets(targets);
        NkStmtPtr st = make<NkStmt>();
        st->kind = NkStmtKind::Assign;
        st->span = spanOf(start);
        st->targets = keel::move(targets);
        const bool oldAmbig = activeAmbiguousGeneric;
        activeAmbiguousGeneric = false;
        st->listMeta.listStartToken = cur;
        for (;;) {
            st->exprs.push_back(parseExpr());
            if (!match(NkTokenKind::Comma)) break;
        }
        st->listMeta.listEndToken = cur;
        st->listMeta.hasAmbiguousGeneric = activeAmbiguousGeneric;
        activeAmbiguousGeneric = oldAmbig;
        keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon",
                             "Expected ';' after assignment"));
        return st;
    } else {
        NkCompoundOp cop = NkCompoundOp::AddEq;
        if (firstOk && first.kind == NkAssignTargetKind::LValue && isCompoundAssignOp(peekKind(), cop)) {
            keel::discard(advance());
            if (!isSyntacticLValue(first.lvalue.get())) {
                NkToken tok{NkTokenKind::Error, first.span.line, first.span.col, first.span.offset, first.span.length};
                errorAt(tok, "nk:parse:invalid_lvalue",
                        "Invalid assignment target; expected variable, field, index, or '*ptr'");
            }
            NkStmtPtr st = make<NkStmt>();
            st->kind = NkStmtKind::CompoundAssign;
            st->span = spanOf(start);
            st->compoundOp = cop;
            st->expr = keel::move(first.lvalue);
            st->iterExpr = parseExpr();
            keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon",
                                 "Expected ';' after compound assignment"));
            return st;
        }
        if (firstOk && first.kind == NkAssignTargetKind::LValue) {
            NkExprPtr expr = keel::move(first.lvalue);
            if (expr && expr->kind == NkExprKind::Call && peekKind() == NkTokenKind::LBrace) {
                NkStmtPtr st = make<NkStmt>();
                st->kind = NkStmtKind::CallWithBlock;
                st->span = spanOf(start);
                st->expr = keel::move(expr);
                st->block = parseBlock(false);
                return st;
            }
            NkStmtPtr st = make<NkStmt>();
            st->kind = NkStmtKind::Expr;
            st->span = spanOf(start);
            st->expr = keel::move(expr);
            if (!match(NkTokenKind::Semicolon)) {
                errorHere("nk:parse:expected_semicolon", "Expected ';' after expression statement");
                syncToStmtEnd();
            }
            return st;
        }
        restore(cp);
    }
    const NkToken bad = advance();
    if (bad.kind != NkTokenKind::Error)
        errorAt(bad, "nk:parse:expected_stmt", "Expected statement");
    syncToStmtEnd();
    return make<NkStmt>();
}

NkStmtPtr NkParserState::parseStmt()
{
    switch (peekKind()) {
    case NkTokenKind::Semicolon:  keel::discard(advance()); return make<NkStmt>();
    case NkTokenKind::KwIf:       return parseIfStmt();
    case NkTokenKind::KwMatch:    return parseMatchStmt();
    case NkTokenKind::KwFor:      return parseForStmt();
    case NkTokenKind::KwWhile:    return parseWhileStmt();
    case NkTokenKind::KwTry:      return parseTryStmt();
    case NkTokenKind::KwDefer:    return parseDeferStmt();
    case NkTokenKind::KwReturn:   return parseReturnStmt();
    case NkTokenKind::KwBreak: {
        const NkToken t = advance();
        keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon", "Expected ';' after 'break'"));
        NkStmtPtr st = make<NkStmt>(); st->kind = NkStmtKind::Break; st->span = spanOf(t); return st;
    }
    case NkTokenKind::KwContinue: {
        const NkToken t = advance();
        keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon", "Expected ';' after 'continue'"));
        NkStmtPtr st = make<NkStmt>(); st->kind = NkStmtKind::Continue; st->span = spanOf(t); return st;
    }
    case NkTokenKind::KwPub: {
        errorHere("nk:parse:top_level_only",
                  "'pub' is only allowed at module top level");
        keel::discard(advance());
        return parseStmt();
    }
    case NkTokenKind::KwStruct:
    case NkTokenKind::KwEnum: {
        errorHere("nk:parse:top_level_only",
                  "'pub', 'struct', 'enum', and 'use(...)' are only allowed at module top level");
        keel::discard(advance());
        syncToStmtEnd();
        return make<NkStmt>();
    }
    default:
        return parseExprOrAssignStmt();
    }
}

} // namespace numkit
