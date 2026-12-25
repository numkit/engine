#include "nk_parser_internal.hpp"

namespace numkit {

NkStmtPtr NkParserState::parseStructDef(bool isPub, const NkToken &nameTok, keel::Array<NkTypeParam> &&tparams)
{
    keel::discard(advance()); // 'struct'
    NkStmtPtr st = make<NkStmt>();
    st->kind = NkStmtKind::StructDef;
    st->span = spanOf(nameTok);
    st->isPub = isPub;
    st->name = keel::String::from(textOf(nameTok), alloc);
    st->typeParams = keel::move(tparams);

    keel::discard(expect(NkTokenKind::LBrace, "nk:parse:expected_lbrace", "Expected '{' to start struct body"));
    while (!atEnd() && peekKind() != NkTokenKind::RBrace) {
        if (match(NkTokenKind::Semicolon)) continue;
        if (peekKind() == NkTokenKind::KwPub) {
            errorHere("nk:parse:pub_in_struct",
                      "All struct fields and methods are open; remove 'pub' (allowed only at module top level)");
            keel::discard(advance());
            continue;
        }
        if (!isFieldIdent(peekKind())) {
            errorHere("nk:parse:expected_member", "Expected field or method name inside struct");
            syncToStmtEnd();
            continue;
        }
        const NkToken mt = advance();
        if (peekKind() == NkTokenKind::Colon) {
            keel::discard(advance());
            NkStructFieldDecl f;
            f.span = spanOf(mt);
            f.name = keel::String::from(textOf(mt), alloc);
            f.type = parseType(true);
            if (!f.type) errorHere("nk:parse:expected_type", "Expected field type after ':'");
            if (match(NkTokenKind::Assign)) {
                if (peekKind() == NkTokenKind::KwFn) {
                    errorHere("nk:parse:typed_fn_lit_in_struct",
                              "Remove ': fn(...)' to declare a method, or pass a named function as default callback");
                }
                f.defaultExpr = parseExpr();
            }
            keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon",
                                 "Expected ';' after struct field declaration"));
            st->structFields.push_back(keel::move(f));
        } else if (peekKind() == NkTokenKind::Lt || peekKind() == NkTokenKind::Assign) {
            NkStructMethodDecl m;
            m.span = spanOf(mt);
            m.name = keel::String::from(textOf(mt), alloc);
            if (peekKind() == NkTokenKind::Lt)
                keel::discard(parseTypeParams(m.typeParams));
            keel::discard(expect(NkTokenKind::Assign, "nk:parse:expected_assign", "Expected '=' in struct member"));
            if (peekKind() != NkTokenKind::KwFn) {
                errorHere("nk:parse:untyped_struct_field",
                          "Struct data fields require explicit type annotation ': Type'");
                keel::discard(parseExpr());
                keel::discard(match(NkTokenKind::Semicolon));
                continue;
            }
            m.fnLit = parseFnLit();
            keel::discard(match(NkTokenKind::Semicolon));
            st->structMethods.push_back(keel::move(m));
        } else {
            errorHere("nk:parse:expected_colon_or_assign", "Expected ': Type' or '= fn(...) { ... }' in struct");
            syncToStmtEnd();
        }
    }
    keel::discard(expect(NkTokenKind::RBrace, "nk:parse:expected_rbrace", "Expected '}' to close struct body"));
    keel::discard(match(NkTokenKind::Semicolon));
    return st;
}

NkStmtPtr NkParserState::parseEnumDef(bool isPub, const NkToken &nameTok)
{
    keel::discard(advance()); // 'enum'
    NkStmtPtr st = make<NkStmt>();
    st->kind = NkStmtKind::EnumDef;
    st->span = spanOf(nameTok);
    st->isPub = isPub;
    st->name = keel::String::from(textOf(nameTok), alloc);
    if (match(NkTokenKind::Lt)) {
        st->enumBaseType = parseType(true);
        if (!st->enumBaseType) errorHere("nk:parse:expected_type", "Expected integer base type in 'enum<IntType>'");
        if (!consumeTypeCloseGt(true)) errorHere("nk:parse:expected_gt", "Expected '>' to close 'enum<...>'");
    }
    keel::discard(expect(NkTokenKind::LBrace, "nk:parse:expected_lbrace", "Expected '{' to start enum body"));
    while (!atEnd() && peekKind() != NkTokenKind::RBrace) {
        if (match(NkTokenKind::Semicolon)) continue;
        if (peekKind() == NkTokenKind::KwPub) {
            errorHere("nk:parse:pub_in_struct", "Remove 'pub' inside 'enum'");
            keel::discard(advance());
            continue;
        }
        if (!isFieldIdent(peekKind())) {
            errorHere("nk:parse:expected_variant", "Expected enum variant name");
            syncToStmtEnd();
            continue;
        }
        const NkToken vt = advance();
        NkEnumVariantDecl v;
        v.span = spanOf(vt);
        v.name = keel::String::from(textOf(vt), alloc);
        if (match(NkTokenKind::Assign)) {
            v.hasExplicitValue = true;
            if (peekKind() == NkTokenKind::Plus || peekKind() == NkTokenKind::Minus) {
                v.isNegative = (advance().kind == NkTokenKind::Minus);
            }
            const NkToken nt = peek();
            if (nt.kind == NkTokenKind::IntLit) {
                keel::discard(advance());
                if (!parseNkIntLiteral(nt, src, v.magnitudeBits))
                    errorAt(nt, "nk:parse:invalid_number", "Invalid enum discriminant integer");
            } else {
                errorHere("nk:parse:expected_int", "Expected integer literal for enum variant value");
            }
        }
        keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon",
                             "Expected ';' after enum variant"));
        st->enumVariants.push_back(keel::move(v));
    }
    keel::discard(expect(NkTokenKind::RBrace, "nk:parse:expected_rbrace", "Expected '}' to close enum body"));
    keel::discard(match(NkTokenKind::Semicolon));
    return st;
}

NkStmtPtr NkParserState::parseTopDefOrUse(bool isPub)
{
    const NkToken nm = peek();
    if (nm.kind == NkTokenKind::KwFn || nm.kind == NkTokenKind::KwStruct || nm.kind == NkTokenKind::KwEnum) {
        errorAt(nm, "nk:parse:pub_keyword_order",
                "Put the name left of '=': write 'pub f = fn() { ... }', 'pub S = struct { ... }', 'pub E = enum { ... }'");
        keel::discard(advance());
        if (peekKind() == NkTokenKind::Ident) {
            const NkToken id = advance();
            if (nm.kind == NkTokenKind::KwStruct) return parseStructDef(isPub, id, keel::Array<NkTypeParam>(alloc));
            if (nm.kind == NkTokenKind::KwEnum) return parseEnumDef(isPub, id);
            NkStmtPtr st = make<NkStmt>();
            st->kind = NkStmtKind::FnDef; st->isPub = isPub; st->span = spanOf(id);
            st->name = keel::String::from(textOf(id), alloc);
            keel::Array<NkParam> params(alloc);
            keel::discard(parseParamList(params));
            keel::Array<NkTypePtr> rts(alloc);
            keel::discard(parseReturnTypes(rts));
            keel::discard(parseBlock(false));
            return st;
        }
        syncToStmtEnd();
        return make<NkStmt>();
    }
    if (nm.kind != NkTokenKind::Ident) {
        errorHere("nk:parse:expected_ident", "Expected symbol name after 'pub'");
        syncToStmtEnd();
        return make<NkStmt>();
    }

    const Checkpoint cp = save();
    keel::discard(advance());
    keel::Array<NkTypeParam> tparams(alloc);
    const bool hasTp = (peekKind() == NkTokenKind::Lt);
    if (hasTp) {
        const bool oldSpec = speculative;
        speculative = true;
        const bool okTp = parseTypeParams(tparams) && peekKind() == NkTokenKind::Assign;
        speculative = oldSpec;
        if (!okTp) {
            restore(cp);
            return parseStmt();
        }
    }
    NkTypePtr typeAnn;
    if (!hasTp && peekKind() == NkTokenKind::Colon) {
        const bool oldSpec = speculative;
        speculative = true;
        keel::discard(advance());
        typeAnn = parseType(true);
        const bool okAnn = typeAnn && peekKind() == NkTokenKind::Assign;
        speculative = oldSpec;
        if (!okAnn) {
            restore(cp);
            return parseStmt();
        }
    }
    if (!match(NkTokenKind::Assign)) {
        restore(cp);
        return parseStmt();
    }

    if (peekKind() == NkTokenKind::KwStruct) return parseStructDef(isPub, nm, keel::move(tparams));
    if (peekKind() == NkTokenKind::KwEnum && !hasTp && !typeAnn) return parseEnumDef(isPub, nm);
    if (peekKind() == NkTokenKind::Ident && textOf(peek()) == "use"
        && peekKind(1u) == NkTokenKind::LParen && !hasTp && !typeAnn) {
        keel::discard(advance());
        keel::discard(advance());
        NkStmtPtr st = make<NkStmt>();
        st->kind = NkStmtKind::Use;
        st->isPub = isPub;
        st->span = spanOf(nm);
        st->name = keel::String::from(textOf(nm), alloc);
        const NkToken pt = peek();
        if (pt.kind == NkTokenKind::StringLit || pt.kind == NkTokenKind::RawStringLit) {
            keel::discard(advance());
            keel::String err(alloc);
            if (!decodeNkStringLiteral(pt, src, st->usePath, err, alloc))
                errorAt(pt, "nk:lex:invalid_escape", err.as_ref());
        } else {
            errorHere("nk:parse:expected_string", "Expected string literal path in use(\"...\")");
        }
        keel::discard(expect(NkTokenKind::RParen, "nk:parse:expected_rparen", "Expected ')' to close use(...)"));
        while (peekKind() == NkTokenKind::Dot && isFieldIdent(peekKind(1u))) {
            keel::discard(advance());
            const NkToken seg = advance();
            st->useMemberPath.push_back(keel::String::from(textOf(seg), alloc));
        }
        keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon", "Expected ';' after use(...)"));
        return st;
    }
    if (peekKind() == NkTokenKind::KwFn && (hasTp || typeAnn || peekKind(1u) == NkTokenKind::LParen)) {
        const Checkpoint fnCp = save();
        const bool oldSpec = speculative;
        speculative = true;
        keel::discard(advance()); // 'fn'
        bool isLit = false;
        if (match(NkTokenKind::LParen)) {
            keel::i32 depth = 1;
            while (!atEnd() && depth > 0) {
                const NkTokenKind k = advance().kind;
                if (k == NkTokenKind::LParen) ++depth;
                else if (k == NkTokenKind::RParen) --depth;
            }
            keel::Array<NkTypePtr> dummyRt(alloc);
            keel::discard(parseReturnTypes(dummyRt));
            isLit = (peekKind() == NkTokenKind::LBrace);
        }
        restore(fnCp);
        speculative = oldSpec;
        if (isLit) {
            NkStmtPtr st = make<NkStmt>();
            st->kind = NkStmtKind::FnDef;
            st->isPub = isPub;
            st->isLocal = false;
            st->span = spanOf(nm);
            st->name = keel::String::from(textOf(nm), alloc);
            st->typeParams = keel::move(tparams);
            st->typeAnn = keel::move(typeAnn);
            st->expr = parseFnLit();
            keel::discard(match(NkTokenKind::Semicolon));
            return st;
        }
    }

    if (!typeAnn) {
        const Checkpoint rhsCp = save();
        const bool oldSpec = speculative;
        speculative = true;
        NkTypePtr rhsTy = parseType(true);
        const bool isTypeEnd = rhsTy && peekKind() == NkTokenKind::Semicolon
            && (hasTp || rhsTy->kind != NkTypeKind::NoneType);
        speculative = oldSpec;
        if (isTypeEnd) {
            keel::discard(advance());
            const bool isPlainPath = (rhsTy->kind == NkTypeKind::Named && !hasTp);
            NkStmtPtr st = make<NkStmt>();
            st->span = spanOf(nm);
            st->isPub = isPub;
            st->name = keel::String::from(textOf(nm), alloc);
            st->typeParams = keel::move(tparams);
            if (isPlainPath) {
                st->kind = NkStmtKind::AssignOrAlias;
                st->typeAnn = keel::move(rhsTy);
                restore(rhsCp);
                speculative = true;
                st->expr = parseExpr();
                speculative = oldSpec;
                keel::discard(match(NkTokenKind::Semicolon));
            } else {
                st->kind = NkStmtKind::TypeAlias;
                st->typeAnn = keel::move(rhsTy);
            }
            return st;
        }
        restore(rhsCp);
    }

    if (isPub) {
        NkStmtPtr st = make<NkStmt>();
        st->kind = NkStmtKind::PubConst;
        st->isPub = true;
        st->span = spanOf(nm);
        st->name = keel::String::from(textOf(nm), alloc);
        st->typeAnn = keel::move(typeAnn);
        st->expr = parseExpr();
        keel::discard(expect(NkTokenKind::Semicolon, "nk:parse:expected_semicolon",
                             "Expected ';' after pub constant declaration"));
        return st;
    }

    restore(cp);
    return parseStmt();
}

NkStmtPtr NkParserState::parseModuleItem()
{
    if (match(NkTokenKind::Semicolon)) return make<NkStmt>();
    if (match(NkTokenKind::KwPub)) return parseTopDefOrUse(true);
    if (peekKind() == NkTokenKind::Ident) return parseTopDefOrUse(false);
    return parseStmt();
}

NkModule NkParserState::parseModule()
{
    NkModule m;
    while (!atEnd()) {
        NkStmtPtr it = parseModuleItem();
        if (it && it->kind != NkStmtKind::Empty)
            m.items.push_back(keel::move(it));
    }
    return m;
}

NkParseResult parseNkTokens(keel::StringRef source, keel::Array<NkToken> &&tokens,
                            keel::Array<NkDiagnostic> &&lexDiags, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    NkParseResult res;
    res.tokens = keel::move(tokens);
    const keel::u32 stop = res.tokens.empty() ? 0u : keel::as<keel::u32>(res.tokens.size() - 1u);
    NkParserState st(source, res.tokens.as_ref(), stop, keel::ArrayRef<keel::u32>{}, a);
    res.module = st.parseModule();
    res.diagnostics = keel::move(lexDiags);
    for (auto &d : st.diags)
        res.diagnostics.push_back(keel::move(d));
    return res;
}

NkParseResult parseNkModule(keel::StringRef source, keel::Allocator *alloc)
{
    NkLexResult lr = lexNkSource(source, alloc);
    return parseNkTokens(source, keel::move(lr.tokens), keel::move(lr.diagnostics), alloc);
}

bool reparseNkExprList(keel::StringRef source, keel::ArrayRef<NkToken> tokens,
                       keel::u32 listStartToken, keel::u32 listEndToken,
                       keel::ArrayRef<keel::u32> rejectedLtTokens,
                       keel::Array<NkExprPtr> &outExprs,
                       keel::Array<NkDiagnostic> &outDiags,
                       keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    outExprs = keel::Array<NkExprPtr>(a);
    outDiags = keel::Array<NkDiagnostic>(a);
    const keel::u32 stop = keel::min<keel::u32>(listEndToken, keel::as<keel::u32>(tokens.size()));
    NkParserState st(source, tokens, stop, rejectedLtTokens, a);
    st.cur = keel::min<keel::u32>(listStartToken, stop);
    while (!st.atEnd()) {
        if (st.peekKind() == NkTokenKind::Colon) {
            const NkToken ct = st.advance();
            NkExprPtr c = st.make<NkExpr>();
            c->kind = NkExprKind::ColonAll;
            c->span = st.spanOf(ct);
            outExprs.push_back(keel::move(c));
        } else {
            outExprs.push_back(st.parseExpr());
        }
        if (!st.match(NkTokenKind::Comma))
            break;
    }
    outDiags = keel::move(st.diags);
    return outDiags.empty();
}

bool reparseNkCallArgRow(keel::StringRef source, keel::ArrayRef<NkToken> tokens,
                         keel::u32 listStartToken, keel::u32 listEndToken,
                         keel::ArrayRef<keel::u32> rejectedLtTokens,
                         keel::Array<NkCallArg> &outArgs,
                         keel::Array<NkDiagnostic> &outDiags,
                         keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    outArgs = keel::Array<NkCallArg>(a);
    outDiags = keel::Array<NkDiagnostic>(a);
    const keel::u32 stop = keel::min<keel::u32>(listEndToken, keel::as<keel::u32>(tokens.size()));
    NkParserState st(source, tokens, stop, rejectedLtTokens, a);
    st.cur = keel::min<keel::u32>(listStartToken, stop);
    NkCallArgRow row;
    bool hitBoundary = false;
    keel::discard(st.parseCallArgRow(row, hitBoundary));
    outArgs = keel::move(row.args);
    outDiags = keel::move(st.diags);
    return outDiags.empty() && !hitBoundary;
}

} // namespace numkit
