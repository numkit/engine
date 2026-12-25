#pragma once

#include <keel/memory.h>
#include <numkit/engine/nk_parser.hpp>

namespace numkit {

struct NkParserState
{
    struct Checkpoint
    {
        keel::u32 cur = 0u;
        bool curIsSplitAssign = false;
        keel::usize diagCount = 0u;
    };

    keel::StringRef src;
    keel::ArrayRef<NkToken> toks;
    keel::Allocator *alloc = nullptr;
    keel::u32 cur = 0u;
    keel::u32 endTok = 0u;
    bool curIsSplitAssign = false;
    keel::u32 indexBracketDepth = 0u;
    bool speculative = false;
    bool inBlock = false;
    bool activeAmbiguousGeneric = false;
    keel::ArrayRef<keel::u32> rejectedLtTokens;
    keel::Array<NkDiagnostic> diags;
    NkToken eofTok{};

    NkParserState(keel::StringRef s, keel::ArrayRef<NkToken> t, keel::u32 stopIdx,
                  keel::ArrayRef<keel::u32> rejected, keel::Allocator *a)
        : src(s)
        , toks(t)
        , alloc(a ? a : keel::default_allocator())
        , endTok(stopIdx)
        , rejectedLtTokens(rejected)
        , diags(alloc)
    {
        if (!toks.empty())
            eofTok = toks[toks.size() - 1u];
        eofTok.kind = NkTokenKind::EndOfFile;
        eofTok.length = 0u;
    }

    [[nodiscard]] Checkpoint save() const noexcept { return {cur, curIsSplitAssign, diags.size()}; }
    void restore(Checkpoint cp) noexcept
    {
        cur = cp.cur;
        curIsSplitAssign = cp.curIsSplitAssign;
        while (diags.size() > cp.diagCount)
            diags.pop_back();
    }

    [[nodiscard]] NkToken tokenAt(keel::u32 idx) const noexcept
    {
        return (idx < endTok && idx < toks.size()) ? toks[idx] : eofTok;
    }

    [[nodiscard]] NkToken peek(keel::u32 off = 0u) const noexcept
    {
        if (curIsSplitAssign) {
            if (off == 0u) {
                NkToken t = tokenAt(cur);
                t.kind = NkTokenKind::Assign;
                t.col += 1u;
                t.offset += 1u;
                t.length = 1u;
                return t;
            }
            return tokenAt(cur + off);
        }
        return tokenAt(cur + off);
    }

    [[nodiscard]] NkTokenKind peekKind(keel::u32 off = 0u) const noexcept { return peek(off).kind; }
    [[nodiscard]] bool atEnd() const noexcept { return !curIsSplitAssign && (cur >= endTok || tokenAt(cur).kind == NkTokenKind::EndOfFile); }
    [[nodiscard]] keel::StringRef textOf(const NkToken &t) const noexcept { return t.lexeme(src); }
    [[nodiscard]] NkSpan spanOf(const NkToken &t) const noexcept { return {t.line, t.col, t.offset, t.length}; }

    NkToken advance() noexcept
    {
        if (curIsSplitAssign) {
            NkToken t = peek(0u);
            curIsSplitAssign = false;
            ++cur;
            return t;
        }
        if (cur >= endTok || cur >= toks.size())
            return eofTok;
        return toks[cur++];
    }

    bool match(NkTokenKind k) noexcept
    {
        if (peekKind() == k) {
            keel::discard(advance());
            return true;
        }
        return false;
    }

    bool isLtRejected(keel::u32 idx) const noexcept
    {
        for (keel::u32 r : rejectedLtTokens) {
            if (r == idx)
                return true;
        }
        return false;
    }

    bool consumeTypeCloseGt(bool allowSplitGe) noexcept
    {
        const NkToken t = peek();
        if (t.kind == NkTokenKind::Gt) {
            keel::discard(advance());
            return true;
        }
        if (allowSplitGe && t.kind == NkTokenKind::Ge && !curIsSplitAssign) {
            curIsSplitAssign = true;
            return true;
        }
        return false;
    }

    void errorAt(const NkToken &t, keel::StringRef code, keel::StringRef msg)
    {
        if (speculative)
            return;
        NkDiagnostic d;
        d.severity = NkDiagSeverity::Error;
        d.code = keel::String::from(code, alloc);
        d.message = keel::String::from(msg, alloc);
        d.line = t.line;
        d.col = t.col;
        d.offset = t.offset;
        d.length = t.length;
        diags.push_back(keel::move(d));
    }

    void errorHere(keel::StringRef code, keel::StringRef msg) { errorAt(peek(), code, msg); }

    bool expect(NkTokenKind k, keel::StringRef code, keel::StringRef msg)
    {
        if (peekKind() == k) {
            keel::discard(advance());
            return true;
        }
        errorHere(code, msg);
        return false;
    }

    [[nodiscard]] bool isFieldIdent(NkTokenKind k) const noexcept
    {
        return k == NkTokenKind::Ident || k == NkTokenKind::KwEnd;
    }

    [[nodiscard]] bool isStmtKeywordBoundary(NkTokenKind k) const noexcept
    {
        switch (k) {
        case NkTokenKind::KwPub:
        case NkTokenKind::KwReturn:
        case NkTokenKind::KwFor:
        case NkTokenKind::KwWhile:
        case NkTokenKind::KwDefer:
        case NkTokenKind::KwBreak:
        case NkTokenKind::KwContinue:
        case NkTokenKind::KwStruct:
        case NkTokenKind::KwEnum:
        case NkTokenKind::RBrace:
            return true;
        default:
            return false;
        }
    }

    [[nodiscard]] bool isCallArgsStmtBoundary() const noexcept
    {
        const NkTokenKind k0 = peekKind(0u);
        if (isStmtKeywordBoundary(k0))
            return true;
        if (k0 == NkTokenKind::Ident && peekKind(1u) == NkTokenKind::Assign)
            return true;
        if (k0 == NkTokenKind::Ident && peekKind(1u) == NkTokenKind::Colon) {
            if (speculative)
                return false;
            Checkpoint cp = save();
            const_cast<NkParserState *>(this)->speculative = true;
            const_cast<NkParserState *>(this)->advance();
            const_cast<NkParserState *>(this)->advance();
            NkTypePtr dummy = const_cast<NkParserState *>(this)->parseType(false);
            const bool isDeclAssign = dummy && peekKind() == NkTokenKind::Assign;
            const_cast<NkParserState *>(this)->restore(cp);
            const_cast<NkParserState *>(this)->speculative = false;
            return isDeclAssign;
        }
        return false;
    }

    template <typename T>
    [[nodiscard]] keel::UniquePtr<T> make()
    {
        return keel::make_unique_in<T>(alloc);
    }

    [[nodiscard]] NkExprPtr makeErrExpr(const NkToken &t)
    {
        NkExprPtr e = make<NkExpr>();
        e->kind = NkExprKind::ErrorExpr;
        e->span = spanOf(t);
        return e;
    }

    // nk_parser_types.cpp
    [[nodiscard]] NkTypePtr parseType(bool allowSplitGe = true);
    [[nodiscard]] NkTypeOrDim parseTypeOrDim(bool allowSplitGe = true);
    [[nodiscard]] bool parseTypeParams(keel::Array<NkTypeParam> &out);
    [[nodiscard]] bool tryParseExprTypeArgs(keel::Array<NkTypeOrDim> &out, keel::u32 &outLtTok);
    [[nodiscard]] bool canContinueAfterTypeArgs(NkTokenKind k) const noexcept;
    [[nodiscard]] bool isCompoundAssignOp(NkTokenKind k, NkCompoundOp &outOp) const noexcept;

    // nk_parser_expr.cpp
    [[nodiscard]] NkExprPtr parseExpr();
    [[nodiscard]] NkExprPtr parseLogicOr();
    [[nodiscard]] NkExprPtr parseLogicAnd();
    [[nodiscard]] NkExprPtr parseElemOr();
    [[nodiscard]] NkExprPtr parseElemAnd();
    [[nodiscard]] NkExprPtr parseCompare();
    [[nodiscard]] NkExprPtr parseRange();
    [[nodiscard]] NkExprPtr parseAdd();
    [[nodiscard]] NkExprPtr parseMul();
    [[nodiscard]] NkExprPtr parseUnary();
    [[nodiscard]] NkExprPtr parsePower();
    [[nodiscard]] NkExprPtr parseDeref();
    [[nodiscard]] NkExprPtr parsePostfix();
    [[nodiscard]] NkExprPtr parsePrimary();
    [[nodiscard]] NkExprPtr parseFnLit();
    [[nodiscard]] NkExprPtr parseIfExpr(bool requireElse = true);
    [[nodiscard]] NkExprPtr parseMatchExpr(bool requireArms = true);
    [[nodiscard]] NkExprPtr parseTryExpr();
    [[nodiscard]] static bool isSyntacticLValue(const NkExpr *e) noexcept;
    [[nodiscard]] NkExprPtr parseMatLit();
    [[nodiscard]] NkExprPtr parseCallPostfix(NkExprPtr callee, bool isBroadcast);
    [[nodiscard]] NkExprPtr parseIndexPostfix(NkExprPtr base);
    [[nodiscard]] bool parseCallArgRow(NkCallArgRow &outRow, bool &hitBoundary);
    [[nodiscard]] bool parseParamList(keel::Array<NkParam> &outParams);
    [[nodiscard]] bool parseReturnTypes(keel::Array<NkTypePtr> &outTypes);
    [[nodiscard]] bool parseMatchArm(NkMatchArm &outArm, bool isExpr);

    // nk_parser_stmt.cpp
    [[nodiscard]] NkModule parseModule();
    [[nodiscard]] NkStmtPtr parseModuleItem();
    [[nodiscard]] NkStmtPtr parseTopDefOrUse(bool isPub);
    [[nodiscard]] NkStmtPtr parseStructDef(bool isPub, const NkToken &nameTok, keel::Array<NkTypeParam> &&tparams);
    [[nodiscard]] NkStmtPtr parseEnumDef(bool isPub, const NkToken &nameTok);
    [[nodiscard]] NkStmtPtr parseStmt();
    [[nodiscard]] NkStmtPtr parseIfStmt();
    [[nodiscard]] NkStmtPtr parseMatchStmt();
    [[nodiscard]] NkStmtPtr parseForStmt();
    [[nodiscard]] NkStmtPtr parseWhileStmt();
    [[nodiscard]] NkStmtPtr parseTryStmt();
    [[nodiscard]] NkStmtPtr parseDeferStmt();
    [[nodiscard]] NkStmtPtr parseReturnStmt();
    [[nodiscard]] NkStmtPtr parseIdentLedStmt();
    [[nodiscard]] NkStmtPtr parseExprOrAssignStmt();
    [[nodiscard]] NkBlock parseBlock(bool allowTrailingExpr);
    void syncToStmtEnd();
};

} // namespace numkit
