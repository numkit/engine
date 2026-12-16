// modules/numkit/src/compiler/compiler_subsref.cpp
// Compilation of chained object subsref/subsasgn postfix/lvalue expressions.
#include <keel/array.h>
#include <keel/core.h>
#include "compiler/compiler.hpp"
#include "compiler/compiler_internal.hpp"
#include "engine/environment.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

bool isPostfixChainNode(const ASTNode *n) noexcept
{
    if (!n)
        return false;
    return n->type == NodeType::FIELD_ACCESS
        || n->type == NodeType::DYNAMIC_FIELD_ACCESS
        || n->type == NodeType::CELL_INDEX
        || n->type == NodeType::CALL;
}

keel::i32 patchJumpAt(BytecodeChunk &chunk, keel::usize jmpIdx)
{
    chunk.code[jmpIdx].d = keel::as<keel::i32>(chunk.code.size())
                           - keel::as<keel::i32>(jmpIdx);
    return chunk.code[jmpIdx].d;
}

bool astHasEndExpr(const ASTNode *n) noexcept
{
    if (!n) return false;
    if (n->type == NodeType::END_VAL) return true;
    if (n->type == NodeType::ANON_FUNC || n->type == NodeType::FUNCTION_DEF)
        return false;
    for (const auto &ch : n->children) {
        if (astHasEndExpr(ch.get())) return true;
    }
    return false;
}

} // namespace

bool Compiler::tryCompileChainedSubsref(const ASTNode *node, keel::u16 &outReg)
{
    if (!node || inSubsrefNormalFallback_ || !isPostfixChainNode(node))
        return false;

    // Collect links outermost -> root, only engaging when depth >= 2.
    keel::Array<const ASTNode *> links;
    const ASTNode *cur = node;
    while (isPostfixChainNode(cur)) {
        if (cur->children.empty() || !cur->children[0])
            return false;
        if (cur->children[0]->type == NodeType::SUPERCLASS_REF)
            return false;
        links.push_back(cur);
        cur = cur->children[0].get();
    }
    if (links.size() < 2u || !cur)
        return false;

    // Only intercept identifier roots that actually refer to a variable (so
    // qualified namespace/static calls like `geom.planar.rot2d(x)` never try
    // to load `geom` as a variable, and call roots `f().m()` aren't evaluated twice).
    if (cur->type != NodeType::IDENTIFIER)
        return false;
    {
        const keel::String &rname = cur->strValue;
        const bool isVar = varRegisters_.contains(rname)
                           || upvalueRegs_.contains(rname)
                           || (isTopLevel_ && engine_.workspaceEnv().getLocal(rname) != nullptr);
        if (!isVar)
            return false;
    }

    keel::reverse(links.begin(), links.end());

    keel::u16 rootReg = compileNode(cur);

    // Jump to the standard path whenever R[rootReg] is not a custom-subsref
    // object (or is currently executing inside its own class / builtin()).
    keel::usize jmpNotSubsIdx = chunk_.code.size();
    emit(Instruction::make_abcde(OpCode::JMP_IF_NOT_CUSTOM_SUBS, rootReg, 0, 0, 0, 0));

    // Isolate constant/scalar caches across mutually exclusive runtime branches.
    constRegCache_.clear();
    scalarRegs_.reset();

    // Custom-subsref path: compile each link's (type, subs) into consecutive slots.
    keel::Array<keel::u16> linkPairs;
    linkPairs.reserve(links.size() * 2u);
    for (keel::usize li = 0; li < links.size(); ++li) {
        const ASTNode *lk = links[li];
        keel::u16 typeReg = tempReg();
        keel::u16 subsReg = kInvalidReg;
        if (lk->type == NodeType::FIELD_ACCESS) {
            emitAD(OpCode::LOAD_STRING, typeReg, addStringConstant("."));
            subsReg = tempReg();
            emitAD(OpCode::LOAD_STRING, subsReg, addStringConstant(lk->strValue));
        } else if (lk->type == NodeType::DYNAMIC_FIELD_ACCESS) {
            emitAD(OpCode::LOAD_STRING, typeReg, addStringConstant("."));
            subsReg = compileNode(lk->children[1].get());
        } else {
            const char *tstr = (lk->type == NodeType::CELL_INDEX) ? "{}" : "()";
            emitAD(OpCode::LOAD_STRING, typeReg, addStringConstant(tstr));
            const keel::usize nsub = lk->children.size() - 1u;
            keel::Array<keel::u16> sregs;
            sregs.reserve(nsub);
            if (li == 0u) {
                IndexContextGuard guard(*this, rootReg, keel::as<keel::u16>(nsub));
                for (keel::usize a = 0; a < nsub; ++a) {
                    if (a > 0u)
                        guard.setDim(keel::as<keel::u16>(a));
                    sregs.push_back(compileNode(lk->children[1u + a].get()));
                }
            } else {
                bool anyEnd = false;
                for (keel::usize a = 0; a < nsub; ++a) {
                    if (astHasEndExpr(lk->children[1u + a].get())) {
                        anyEnd = true;
                        break;
                    }
                }
                if (anyEnd) {
                    const keel::u16 pfxArgBase = nextReg_;
                    for (keel::usize p = 0u; p < 2u * li; ++p) {
                        keel::u16 slot = tempReg();
                        if (linkPairs[p] != slot)
                            emitAB(OpCode::MOVE, slot, linkPairs[p]);
                    }
                    keel::u16 prefixReg = tempReg();
                    emit(Instruction::make_abcdef(OpCode::OBJ_CHAIN_SUBS, prefixReg, rootReg,
                                                  pfxArgBase, keel::as<keel::i32>(li), 0, 1));
                    IndexContextGuard guard(*this, prefixReg, keel::as<keel::u16>(nsub));
                    for (keel::usize a = 0; a < nsub; ++a) {
                        if (a > 0u)
                            guard.setDim(keel::as<keel::u16>(a));
                        sregs.push_back(compileNode(lk->children[1u + a].get()));
                    }
                } else {
                    for (keel::usize a = 0; a < nsub; ++a)
                        sregs.push_back(compileNode(lk->children[1u + a].get()));
                }
            }
            keel::u16 sbase = nextReg_;
            for (keel::u16 r : sregs) {
                keel::u16 slot = tempReg();
                if (r != slot)
                    emitAB(OpCode::MOVE, slot, r);
            }
            subsReg = tempReg();
            emitABC(OpCode::CELL_LITERAL, subsReg, sbase, keel::as<keel::u16>(nsub));
        }
        linkPairs.push_back(typeReg);
        linkPairs.push_back(subsReg);
    }

    const keel::u16 argBase = nextReg_;
    for (keel::u16 r : linkPairs) {
        keel::u16 slot = tempReg();
        if (r != slot)
            emitAB(OpCode::MOVE, slot, r);
    }
    keel::u16 dst = tempReg();
    const keel::u16 wantNout = keel::as<keel::u16>(keel::max<keel::usize>(nargoutContext_, 1u));
    emit(Instruction::make_abcdef(OpCode::OBJ_CHAIN_SUBS, dst, rootReg, argBase,
                                  keel::as<keel::i32>(links.size()), 0, wantNout));
    keel::usize jmpDoneIdx = chunk_.code.size();
    emitD(OpCode::JMP, 0);

    // Normal fallback path (without re-triggering the chain guard anywhere below).
    patchJumpAt(chunk_, jmpNotSubsIdx);
    constRegCache_.clear();
    scalarRegs_.reset();
    const bool prevFallback = inSubsrefNormalFallback_;
    inSubsrefNormalFallback_ = true;
    keel::u16 normalReg = compileNodeExpand(node);
    inSubsrefNormalFallback_ = prevFallback;
    if (normalReg != dst)
        emitAB(OpCode::MOVE, dst, normalReg);
    patchJumpAt(chunk_, jmpDoneIdx);
    constRegCache_.clear();
    scalarRegs_.reset();

    outReg = dst;
    return true;
}

bool Compiler::tryCompileChainedSubsasgn(const ASTNode *lhs, const ASTNode *rhsNode,
                                        keel::i32 inValReg, bool suppress,
                                        keel::u16 &outRootReg)
{
    if (!lhs)
        return false;
    keel::Array<const ASTNode *> links;
    const ASTNode *cur = lhs;
    while (isPostfixChainNode(cur)) {
        if (cur->children.empty() || !cur->children[0])
            return false;
        links.push_back(cur);
        cur = cur->children[0].get();
    }
    if (links.size() < 2u || !cur || cur->type != NodeType::IDENTIFIER)
        return false;
    keel::reverse(links.begin(), links.end());

    const keel::u16 valReg = (inValReg >= 0) ? keel::as<keel::u16>(inValReg) : compileNode(rhsNode);
    const keel::u16 rootReg = varRegWrite(cur->strValue);
    emitUpvalLoadRawIfShared(cur->strValue, rootReg);

    keel::usize jmpNotSubsIdx = chunk_.code.size();
    emit(Instruction::make_abcde(OpCode::JMP_IF_NOT_CUSTOM_SUBS, rootReg, 1, 0, 0, 0));

    constRegCache_.clear();
    scalarRegs_.reset();

    keel::Array<keel::u16> linkPairs;
    linkPairs.reserve(links.size() * 2u + 1u);
    for (keel::usize li = 0; li < links.size(); ++li) {
        const ASTNode *lk = links[li];
        keel::u16 typeReg = tempReg();
        keel::u16 subsReg = kInvalidReg;
        if (lk->type == NodeType::FIELD_ACCESS) {
            emitAD(OpCode::LOAD_STRING, typeReg, addStringConstant("."));
            subsReg = tempReg();
            emitAD(OpCode::LOAD_STRING, subsReg, addStringConstant(lk->strValue));
        } else if (lk->type == NodeType::DYNAMIC_FIELD_ACCESS) {
            emitAD(OpCode::LOAD_STRING, typeReg, addStringConstant("."));
            subsReg = compileNode(lk->children[1].get());
        } else {
            const char *tstr = (lk->type == NodeType::CELL_INDEX) ? "{}" : "()";
            emitAD(OpCode::LOAD_STRING, typeReg, addStringConstant(tstr));
            const keel::usize nsub = lk->children.size() - 1u;
            keel::Array<keel::u16> sregs;
            sregs.reserve(nsub);
            if (li == 0u) {
                IndexContextGuard guard(*this, rootReg, keel::as<keel::u16>(nsub));
                for (keel::usize a = 0; a < nsub; ++a) {
                    if (a > 0u)
                        guard.setDim(keel::as<keel::u16>(a));
                    sregs.push_back(compileNode(lk->children[1u + a].get()));
                }
            } else {
                bool anyEnd = false;
                for (keel::usize a = 0; a < nsub; ++a) {
                    if (astHasEndExpr(lk->children[1u + a].get())) {
                        anyEnd = true;
                        break;
                    }
                }
                if (anyEnd) {
                    const keel::u16 pfxArgBase = nextReg_;
                    for (keel::usize p = 0u; p < 2u * li; ++p) {
                        keel::u16 slot = tempReg();
                        if (linkPairs[p] != slot)
                            emitAB(OpCode::MOVE, slot, linkPairs[p]);
                    }
                    keel::u16 prefixReg = tempReg();
                    emit(Instruction::make_abcdef(OpCode::OBJ_CHAIN_SUBS, prefixReg, rootReg,
                                                  pfxArgBase, keel::as<keel::i32>(li), 0, 1));
                    IndexContextGuard guard(*this, prefixReg, keel::as<keel::u16>(nsub));
                    for (keel::usize a = 0; a < nsub; ++a) {
                        if (a > 0u)
                            guard.setDim(keel::as<keel::u16>(a));
                        sregs.push_back(compileNode(lk->children[1u + a].get()));
                    }
                } else {
                    for (keel::usize a = 0; a < nsub; ++a)
                        sregs.push_back(compileNode(lk->children[1u + a].get()));
                }
            }
            keel::u16 sbase = nextReg_;
            for (keel::u16 r : sregs) {
                keel::u16 slot = tempReg();
                if (r != slot)
                    emitAB(OpCode::MOVE, slot, r);
            }
            subsReg = tempReg();
            emitABC(OpCode::CELL_LITERAL, subsReg, sbase, keel::as<keel::u16>(nsub));
        }
        linkPairs.push_back(typeReg);
        linkPairs.push_back(subsReg);
    }
    linkPairs.push_back(valReg);

    const keel::u16 argBase = nextReg_;
    for (keel::u16 r : linkPairs) {
        keel::u16 slot = tempReg();
        if (r != slot)
            emitAB(OpCode::MOVE, slot, r);
    }
    emit(Instruction::make_abcdef(OpCode::OBJ_CHAIN_SUBS, rootReg, rootReg, argBase,
                                  keel::as<keel::i32>(links.size()), 1, 1));
    emitUpvalStoreIfShared(cur->strValue, rootReg);
    if (!mayClear_)
        definedRegs_.set(rootReg);
    if (!suppress) {
        keel::i32 nameIdx = addStringConstant(cur->strValue);
        emitAD(OpCode::DISPLAY, rootReg, nameIdx);
    }
    keel::usize jmpDoneIdx = chunk_.code.size();
    emitD(OpCode::JMP, 0);

    patchJumpAt(chunk_, jmpNotSubsIdx);
    constRegCache_.clear();
    scalarRegs_.reset();
    const ASTNode *prevLhs = skipSubsasgnChainLhs_;
    skipSubsasgnChainLhs_ = lhs;
    outRootReg = compileLValueStore(lhs, nullptr, keel::as<keel::i32>(valReg), suppress);
    skipSubsasgnChainLhs_ = prevLhs;
    patchJumpAt(chunk_, jmpDoneIdx);
    constRegCache_.clear();
    scalarRegs_.reset();
    return true;
}

} // namespace numkit
