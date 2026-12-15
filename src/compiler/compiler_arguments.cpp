// src/compiler/compiler_arguments.cpp
// Compiler support for function `arguments ... end` validation blocks.
#include <keel/core.h>
#include <keel/format.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include "compiler/compiler_internal.hpp"
#include "vm/vm.hpp"
#include <numkit/core/engine.hpp>
#include <numkit/value/fn_handle.hpp>

namespace numkit {

namespace {

bool blockHasAttr(const ASTNode *block, keel::StringRef attr)
{
    for (const auto &a : block->classAttrs)
        if (a == attr)
            return true;
    return false;
}

bool isDottedName(keel::StringRef name)
{
    return name.find('.') != keel::kInvalidIndex;
}

} // namespace

void Compiler::setupFunctionArguments(const ASTNode *bodyRoot)
{
    if (!bodyRoot || bodyRoot->type != NodeType::BLOCK)
        return;

    keel::usize fixedPositional = 0;
    bool hasAnyArgBlock = false;
    bool seenExtraBlock = false;

    for (const auto &st : bodyRoot->children) {
        if (!st || st->type != NodeType::ARGUMENTS_BLOCK)
            break;
        hasAnyArgBlock = true;
        if (blockHasAttr(st.get(), "Output"))
            continue;
        if (blockHasAttr(st.get(), "Repeating")) {
            seenExtraBlock = true;
            continue;
        }
        for (const auto &ch : st->children) {
            if (!ch || ch->type != NodeType::ARG_DECL)
                continue;
            if (isDottedName(ch->strValue)) {
                seenExtraBlock = true;
            } else if (!seenExtraBlock) {
                ++fixedPositional;
            }
        }
    }

    if (!hasAnyArgBlock)
        return;

    chunk_.hasArgumentsBlock = true;
    if (seenExtraBlock) {
        chunk_.hasArgumentsExtra = true;
        chunk_.argumentsFixedParams = keel::as<keel::u16>(fixedPositional);
        chunk_.argumentsExtraReg = varRegLookup("__nk_args_extra", /*preloadReserved=*/false);
        definedRegs_.set(chunk_.argumentsExtraReg);
    }
}

void Compiler::compileArgumentsPrologue(const ASTNode *bodyRoot)
{
    if (!bodyRoot || bodyRoot->type != NodeType::BLOCK)
        return;

    auto emitCallBuiltinHelper = [&](keel::StringRef fnName, keel::ArrayRef<keel::u16> argRegs) -> keel::u16 {
        keel::u16 base = keel::as<keel::u16>(nextReg_);
        for (keel::usize i = 0; i < argRegs.size(); ++i) {
            keel::u16 slot = tempReg();
            if (argRegs[i] != slot)
                emitAB(OpCode::MOVE, slot, argRegs[i]);
        }
        keel::u16 dst = tempReg();
        keel::i32 funcIdx = addStringConstant(fnName);
        emit(Instruction::make_abcde(OpCode::CALL, dst, base,
                                     keel::as<keel::u16>(argRegs.size()), funcIdx, 1));
        return dst;
    };

    auto compileStringReg = [&](keel::StringRef s) -> keel::u16 {
        keel::u16 r = tempReg();
        keel::i32 idx = addStringConstant(s);
        emitAD(OpCode::LOAD_STRING, r, idx);
        return r;
    };

    auto compileDimsCell = [&](const ASTNode *decl) -> keel::u16 {
        if (decl->lhsTargets.empty())
            return emitCallBuiltinHelper("__nk_cell_pack", keel::ArrayRef<keel::u16>{});
        keel::Array<keel::u16> elems;
        elems.reserve(decl->lhsTargets.size());
        for (const auto &d : decl->lhsTargets) {
            if (!d || d->type == NodeType::COLON_EXPR) {
                elems.push_back(compileStringReg(":"));
            } else {
                elems.push_back(compileNode(d.get()));
            }
        }
        return emitCallBuiltinHelper("__nk_cell_pack", elems.as_ref());
    };

    auto compileValidatorsCell = [&](const ASTNode *decl) -> keel::u16 {
        keel::Array<keel::u16> fnHandles;
        for (const auto &v : decl->children) {
            if (!v)
                continue;
            if (v->type == NodeType::IDENTIFIER) {
                if (const NestedFuncInfo *ninfo = nestedFuncInfo_.get(v->strValue)) {
                    fnHandles.push_back(emitNestedFuncHandle(*ninfo));
                } else {
                    keel::StringRef sub = resolveFileSubfunc(v->strValue);
                    Value fh = fn_handle::create(
                        sub.empty() ? v->strValue.as_ref() : sub,
                        engine_.allocator());
                    keel::i32 constIdx = appendConstant(keel::move(fh));
                    keel::u16 dst = tempReg();
                    emitAD(OpCode::LOAD_CONST, dst, constIdx);
                    fnHandles.push_back(dst);
                }
            } else if (v->type == NodeType::ANON_FUNC) {
                fnHandles.push_back(compileAnonFunc(v.get()));
            }
        }
        return emitCallBuiltinHelper("__nk_cell_pack", fnHandles.as_ref());
    };

    auto compileDirectValidatorCalls = [&](const ASTNode *decl) {
        for (const auto &v : decl->children) {
            if (v && v->type != NodeType::IDENTIFIER && v->type != NodeType::ANON_FUNC)
                compileNode(v.get());
        }
    };

    keel::usize posCursor = 0;

    for (const auto &st : bodyRoot->children) {
        if (!st || st->type != NodeType::ARGUMENTS_BLOCK)
            break;
        const ASTNode *block = st.get();
        if (blockHasAttr(block, "Output"))
            continue;

        if (blockHasAttr(block, "Repeating")) {
            keel::Array<const ASTNode *> repDecls;
            keel::Array<keel::u16> schemaEntries;
            for (const auto &ch : block->children) {
                if (!ch || ch->type != NodeType::ARG_DECL)
                    continue;
                const ASTNode *decl = ch.get();
                repDecls.push_back(decl);
                keel::u16 nameR = compileStringReg(decl->strValue);
                keel::StringRef clsName = decl->classAttrs.empty()
                                              ? keel::StringRef{}
                                              : decl->classAttrs[0].as_ref();
                keel::u16 clsR = compileStringReg(clsName);
                keel::u16 dimsR = compileDimsCell(decl);
                keel::u16 valsR = compileValidatorsCell(decl);
                keel::u16 packArgs[4] = {nameR, clsR, dimsR, valsR};
                schemaEntries.push_back(
                    emitCallBuiltinHelper("__nk_cell_pack", keel::ArrayRef<keel::u16>(packArgs, 4)));
            }
            keel::u16 schemaCell = emitCallBuiltinHelper("__nk_cell_pack", schemaEntries.as_ref());
            keel::u16 extraReg = chunk_.argumentsExtraReg;
            keel::u16 applyArgs[2] = {extraReg, schemaCell};
            keel::u16 packedResults = emitCallBuiltinHelper(
                "__nk_apply_repeating_args", keel::ArrayRef<keel::u16>(applyArgs, 2));
            for (keel::usize i = 0; i < repDecls.size(); ++i) {
                const ASTNode *decl = repDecls[i];
                keel::u16 idxR = tempReg();
                emitAD(OpCode::LOAD_CONST, idxR, addConstant(keel::as<keel::f64>(i + 1)));
                keel::u16 cellAtArgs[2] = {packedResults, idxR};
                keel::u16 cellValR = emitCallBuiltinHelper(
                    "__nk_cell_at", keel::ArrayRef<keel::u16>(cellAtArgs, 2));
                keel::u16 varReg = varRegWrite(decl->strValue);
                emitAB(OpCode::MOVE, varReg, cellValR);
                definedRegs_.set(varReg);
                emitUpvalStoreIfShared(decl->strValue, varReg);
            }
            continue;
        }

        // Input block: sequential positional parameters and optional trailing Name-Value struct
        keel::String nvRootName;
        keel::Array<keel::u16> nvSchemas;

        for (const auto &ch : block->children) {
            if (!ch || ch->type != NodeType::ARG_DECL)
                continue;
            const ASTNode *decl = ch.get();
            const keel::usize dot = decl->strValue.find('.');
            if (dot == keel::kInvalidIndex) {
                ++posCursor;
                keel::u16 paramReg = varRegWrite(decl->strValue);
                keel::u16 narginReg = varRegLookup("nargin");
                keel::u16 posConst = tempReg();
                emitAD(OpCode::LOAD_CONST, posConst, addConstant(keel::as<keel::f64>(posCursor)));
                keel::u16 condReg = tempReg();
                emitABC(OpCode::LT, condReg, narginReg, posConst);
                keel::usize skipDefaultPos = currentPos();
                emitAD(OpCode::JMP_FALSE, condReg, 0);

                if (decl->elseBranch) {
                    keel::u16 defReg = compileNode(decl->elseBranch.get());
                    if (defReg != paramReg)
                        emitAB(OpCode::MOVE, paramReg, defReg);
                } else {
                    keel::u16 nameR = compileStringReg(decl->strValue);
                    keel::u16 posR = tempReg();
                    emitAD(OpCode::LOAD_CONST, posR, addConstant(keel::as<keel::f64>(posCursor)));
                    keel::u16 reqArgs[2] = {nameR, posR};
                    keel::discard(emitCallBuiltinHelper("__nk_arg_required",
                                                keel::ArrayRef<keel::u16>(reqArgs, 2)));
                }
                patchJump(skipDefaultPos, keel::as<keel::i32>(currentPos()) - keel::as<keel::i32>(skipDefaultPos));
                definedRegs_.set(paramReg);

                keel::u16 labelR = compileStringReg(decl->strValue);
                keel::StringRef clsName = decl->classAttrs.empty()
                                              ? keel::StringRef{}
                                              : decl->classAttrs[0].as_ref();
                keel::u16 clsR = compileStringReg(clsName);
                keel::u16 dimsR = compileDimsCell(decl);
                keel::u16 valsR = compileValidatorsCell(decl);
                keel::u16 valArgs[5] = {paramReg, clsR, dimsR, valsR, labelR};
                keel::u16 validatedR = emitCallBuiltinHelper(
                    "__nk_validate_arg", keel::ArrayRef<keel::u16>(valArgs, 5));
                if (validatedR != paramReg)
                    emitAB(OpCode::MOVE, paramReg, validatedR);
                compileDirectValidatorCalls(decl);
                emitUpvalStoreIfShared(decl->strValue, paramReg);
            } else {
                keel::StringRef root = decl->strValue.substr(0, dot);
                keel::StringRef field = decl->strValue.substr(dot + 1);
                if (nvRootName.empty())
                    nvRootName.assign(root);

                keel::u16 fNameR = compileStringReg(field);
                keel::StringRef clsName = decl->classAttrs.empty()
                                              ? keel::StringRef{}
                                              : decl->classAttrs[0].as_ref();
                keel::u16 clsR = compileStringReg(clsName);
                keel::u16 dimsR = compileDimsCell(decl);
                keel::u16 valsR = compileValidatorsCell(decl);
                keel::u16 defR = 0;
                keel::u16 hasDefR = tempReg();
                if (decl->elseBranch) {
                    defR = compileNode(decl->elseBranch.get());
                    emitAD(OpCode::LOAD_CONST, hasDefR, appendConstant(Value::logicalScalar(true, engine_.allocator())));
                } else {
                    defR = tempReg();
                    emitA(OpCode::LOAD_EMPTY, defR);
                    emitAD(OpCode::LOAD_CONST, hasDefR, appendConstant(Value::logicalScalar(false, engine_.allocator())));
                }
                keel::u16 fieldArgs[6] = {fNameR, clsR, dimsR, valsR, defR, hasDefR};
                nvSchemas.push_back(
                    emitCallBuiltinHelper("__nk_cell_pack", keel::ArrayRef<keel::u16>(fieldArgs, 6)));
            }
        }

        if (!nvRootName.empty()) {
            keel::u16 schemasCell = emitCallBuiltinHelper("__nk_cell_pack", nvSchemas.as_ref());
            keel::u16 applyArgs[2] = {chunk_.argumentsExtraReg, schemasCell};
            keel::u16 structR = emitCallBuiltinHelper(
                "__nk_apply_nv_args", keel::ArrayRef<keel::u16>(applyArgs, 2));
            keel::u16 rootReg = varRegWrite(nvRootName);
            emitAB(OpCode::MOVE, rootReg, structR);
            definedRegs_.set(rootReg);
            emitUpvalStoreIfShared(nvRootName, rootReg);
        }
    }
}

} // namespace numkit
