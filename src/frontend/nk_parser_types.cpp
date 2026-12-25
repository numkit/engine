#include "nk_parser_internal.hpp"

namespace numkit {

bool NkParserState::isCompoundAssignOp(NkTokenKind k, NkCompoundOp &outOp) const noexcept
{
    switch (k) {
    case NkTokenKind::PlusEq:     outOp = NkCompoundOp::AddEq;     return true;
    case NkTokenKind::MinusEq:    outOp = NkCompoundOp::SubEq;     return true;
    case NkTokenKind::StarEq:     outOp = NkCompoundOp::MulEq;     return true;
    case NkTokenKind::SlashEq:    outOp = NkCompoundOp::DivEq;     return true;
    case NkTokenKind::DotStarEq:  outOp = NkCompoundOp::ElemMulEq; return true;
    case NkTokenKind::DotSlashEq: outOp = NkCompoundOp::ElemDivEq; return true;
    case NkTokenKind::DotCaretEq: outOp = NkCompoundOp::ElemPowEq; return true;
    case NkTokenKind::AmpEq:      outOp = NkCompoundOp::AndEq;     return true;
    case NkTokenKind::PipeEq:     outOp = NkCompoundOp::OrEq;      return true;
    default: return false;
    }
}

bool NkParserState::canContinueAfterTypeArgs(NkTokenKind k) const noexcept
{
    switch (k) {
    case NkTokenKind::Dot:
    case NkTokenKind::LParen:
    case NkTokenKind::DotLParen:
    case NkTokenKind::LBracket:
    case NkTokenKind::Apostrophe:
    case NkTokenKind::DotApostrophe:
    case NkTokenKind::Star:
    case NkTokenKind::Slash:
    case NkTokenKind::Backslash:
    case NkTokenKind::DotStar:
    case NkTokenKind::DotSlash:
    case NkTokenKind::Caret:
    case NkTokenKind::DotCaret:
    case NkTokenKind::Plus:
    case NkTokenKind::Minus:
    case NkTokenKind::Colon:
    case NkTokenKind::Amp:
    case NkTokenKind::Pipe:
    case NkTokenKind::AmpAmp:
    case NkTokenKind::PipePipe:
    case NkTokenKind::EqEq:
    case NkTokenKind::BangEq:
    case NkTokenKind::Comma:
    case NkTokenKind::Semicolon:
    case NkTokenKind::RParen:
    case NkTokenKind::RBracket:
    case NkTokenKind::RBrace:
    case NkTokenKind::EndOfFile:
        return true;
    default:
        return false;
    }
}

NkTypeOrDim NkParserState::parseTypeOrDim(bool allowSplitGe)
{
    NkTypeOrDim td;
    const NkToken t = peek();
    td.span = spanOf(t);
    if (t.kind == NkTokenKind::Underscore) {
        keel::discard(advance());
        td.kind = NkTypeOrDimKind::Wildcard;
        return td;
    }
    if (t.kind == NkTokenKind::IntLit) {
        keel::discard(advance());
        td.kind = NkTypeOrDimKind::IntDim;
        if (!parseNkIntLiteral(t, src, td.intDim))
            errorAt(t, "nk:parse:invalid_dim", "Invalid integer dimension in type argument");
        return td;
    }
    td.kind = NkTypeOrDimKind::Type;
    td.typeArg = parseType(allowSplitGe);
    return td;
}

NkTypePtr NkParserState::parseType(bool allowSplitGe)
{
    const NkToken start = peek();
    if (start.kind == NkTokenKind::KwNone) {
        keel::discard(advance());
        NkTypePtr ty = make<NkType>();
        ty->kind = NkTypeKind::NoneType;
        ty->span = spanOf(start);
        return ty;
    }
    if (start.kind == NkTokenKind::KwRef) {
        keel::discard(advance());
        NkTypePtr ty = make<NkType>();
        ty->kind = NkTypeKind::Ref;
        ty->span = spanOf(start);
        if (match(NkTokenKind::Lt)) {
            ty->innerType = parseType(true);
            if (!ty->innerType)
                errorHere("nk:parse:expected_type", "Expected type inside 'ref<...>'");
            if (!consumeTypeCloseGt(allowSplitGe))
                errorHere("nk:parse:expected_gt", "Expected '>' to close 'ref<...>'");
        }
        return ty;
    }
    if (start.kind == NkTokenKind::KwFn) {
        keel::discard(advance());
        NkTypePtr ty = make<NkType>();
        ty->kind = NkTypeKind::Fn;
        ty->span = spanOf(start);
        if (match(NkTokenKind::LParen)) {
            ty->hasExplicitParams = true;
            if (!match(NkTokenKind::RParen)) {
                for (;;) {
                    NkFnTypeParam p;
                    const NkToken pt = peek();
                    p.span = spanOf(pt);
                    if ((pt.kind == NkTokenKind::Ident || pt.kind == NkTokenKind::Underscore)
                        && peekKind(1u) == NkTokenKind::Colon) {
                        keel::discard(advance());
                        keel::discard(advance());
                        p.name = keel::String::from(textOf(pt), alloc);
                    }
                    p.type = parseType(true);
                    if (!p.type) {
                        errorHere("nk:parse:expected_type", "Expected parameter type in 'fn(...)'");
                        break;
                    }
                    ty->fnParams.push_back(keel::move(p));
                    if (!match(NkTokenKind::Comma))
                        break;
                    if (peekKind() == NkTokenKind::RParen)
                        break;
                }
                keel::discard(expect(NkTokenKind::RParen, "nk:parse:expected_rparen",
                                     "Expected ')' to close 'fn(...)' parameter list"));
            }
            keel::discard(parseReturnTypes(ty->returnTypes));
        }
        return ty;
    }
    if (start.kind == NkTokenKind::Ident) {
        keel::discard(advance());
        NkTypePtr ty = make<NkType>();
        ty->kind = NkTypeKind::Named;
        ty->span = spanOf(start);
        ty->path.push_back(keel::String::from(textOf(start), alloc));
        while (peekKind() == NkTokenKind::Dot && isFieldIdent(peekKind(1u))) {
            keel::discard(advance());
            const NkToken seg = advance();
            ty->path.push_back(keel::String::from(textOf(seg), alloc));
        }
        if (match(NkTokenKind::Lt)) {
            if (consumeTypeCloseGt(allowSplitGe)) {
                errorHere("nk:parse:empty_type_args", "Type argument list '<...>' cannot be empty");
                return ty;
            }
            for (;;) {
                NkTypeOrDim arg = parseTypeOrDim(true);
                if (arg.kind == NkTypeOrDimKind::Type && !arg.typeArg) {
                    errorHere("nk:parse:expected_type_arg", "Expected type, integer dimension, or '_' in '<...>'");
                    break;
                }
                ty->args.push_back(keel::move(arg));
                if (!match(NkTokenKind::Comma))
                    break;
                if (peekKind() == NkTokenKind::Gt || (allowSplitGe && peekKind() == NkTokenKind::Ge))
                    break;
            }
            if (!consumeTypeCloseGt(allowSplitGe))
                errorHere("nk:parse:expected_gt", "Expected '>' to close type arguments");
        }
        return ty;
    }
    return {};
}

bool NkParserState::parseTypeParams(keel::Array<NkTypeParam> &out)
{
    if (!match(NkTokenKind::Lt))
        return true;
    if (consumeTypeCloseGt(true)) {
        errorHere("nk:parse:empty_type_params", "Type parameter list '<...>' cannot be empty");
        return false;
    }
    for (;;) {
        const NkToken nt = peek();
        if (nt.kind != NkTokenKind::Ident) {
            errorHere("nk:parse:expected_type_param", "Expected type parameter name inside '<...>'");
            return false;
        }
        keel::discard(advance());
        NkTypeParam tp;
        tp.span = spanOf(nt);
        tp.name = keel::String::from(textOf(nt), alloc);
        if (match(NkTokenKind::Assign)) {
            tp.hasDefault = true;
            tp.defaultVal = parseTypeOrDim(true);
            if (tp.defaultVal.kind == NkTypeOrDimKind::Type && !tp.defaultVal.typeArg) {
                errorHere("nk:parse:expected_type_arg", "Expected default type or dimension after '='");
                return false;
            }
        }
        out.push_back(keel::move(tp));
        if (!match(NkTokenKind::Comma))
            break;
        if (peekKind() == NkTokenKind::Gt || peekKind() == NkTokenKind::Ge)
            break;
    }
    if (!consumeTypeCloseGt(true)) {
        errorHere("nk:parse:expected_gt", "Expected '>' to close type parameters");
        return false;
    }
    return true;
}

bool NkParserState::tryParseExprTypeArgs(keel::Array<NkTypeOrDim> &out, keel::u32 &outLtTok)
{
    if (peekKind() != NkTokenKind::Lt || curIsSplitAssign)
        return false;
    const keel::u32 ltIdx = cur;
    if (isLtRejected(ltIdx))
        return false;

    const Checkpoint cp = save();
    const bool oldSpec = speculative;
    speculative = true;

    keel::discard(advance()); // '<'
    keel::Array<NkTypeOrDim> parsed(alloc);
    bool ok = true;
    if (peekKind() == NkTokenKind::Gt) {
        ok = false;
    } else {
        for (;;) {
            NkTypeOrDim td = parseTypeOrDim(true);
            if (td.kind == NkTypeOrDimKind::Type && !td.typeArg) {
                ok = false;
                break;
            }
            parsed.push_back(keel::move(td));
            if (!match(NkTokenKind::Comma))
                break;
            if (peekKind() == NkTokenKind::Gt)
                break;
        }
    }
    if (ok) {
        if (peekKind() == NkTokenKind::Gt) {
            keel::discard(advance());
            if (!canContinueAfterTypeArgs(peekKind()))
                ok = false;
        } else {
            ok = false; // Do NOT split outer `>=` in expression context.
        }
    }

    speculative = oldSpec;
    if (!ok || parsed.empty()) {
        restore(cp);
        return false;
    }
    out = keel::move(parsed);
    outLtTok = ltIdx;
    return true;
}

} // namespace numkit
