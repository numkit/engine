// src/compiler/emit.cpp
// Register lookup/allocation, instruction/constant emission, and AST node dispatch.
#include <keel/core.h>
#include <keel/math.h>
#include <keel/format.h>
#include <keel/utf8.h>
#include "compiler/chunk_compiler.hpp"
#include "common/stack_guard.hpp"
#include <numkit/value/error.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/string_ops.hpp>
#include "compiler/internal.hpp"

namespace numkit {

keel::u16 ChunkCompiler::varRegWrite(keel::StringRef name)
{
    markAssigned(name);
    // A write target (param / assignment) gets its value from the call or the
    // assignment — never the reserved-constant pre-load (which would clobber a
    // param named `i`/`j` with the imaginary unit).
    return varRegLookup(name, /*preloadReserved=*/false);
}

keel::u16 ChunkCompiler::varRegLookup(keel::StringRef name, bool preloadReserved)
{
    if (const keel::u16 *found = varRegisters_.get(name))
        return *found;
    keel::i32 allocReg = (nextReg_ > peakReg_) ? nextReg_ : peakReg_;
    if (allocReg >= keel::as<keel::i32>(kInvalidReg))
        throw numkit::Error(
            "Compiler: register limit exceeded (>65534 registers in chunk)");
    keel::u16 r = keel::as<keel::u16>(allocReg);
    peakReg_ = allocReg + 1;
    nextReg_ = allocReg + 1;
    if (nextReg_ > maxVarReg_)
        maxVarReg_ = nextReg_;
    varRegisters_.put(keel::String::from(name), r);

    // Pre-load a value from the engine for any reserved name that happens
    // to be resolvable — this handles both true built-in constants
    // (pi/eps/… from constantsEnv_) and pseudo-vars that higher layers
    // have injected into workspaceEnv (e.g. the debug-console eval
    // injecting `nargin` so the user can inspect it from K>>).
    if (preloadReserved && host_.isReservedName(name)) {
        const Value *existing = isTopLevel_ ? host_.lookupWorkspaceVar(name)
                                            : host_.lookupConstantVar(name);
        if (!existing)
            existing = host_.lookupWorkspaceVar(name);
        if (existing && !existing->isEmpty()) {
            keel::i32 idx = appendConstant(*existing);
            emitAD(OpCode::LOAD_CONST, r, idx);
            if (!mayClear_)
                definedRegs_.set(r);
        }
    }

    return r;
}

keel::u16 ChunkCompiler::allocPinnedReg()
{
    keel::i32 allocReg = (nextReg_ > peakReg_) ? nextReg_ : peakReg_;
    if (allocReg >= keel::as<keel::i32>(kInvalidReg))
        throw numkit::Error(
            "Compiler: register limit exceeded (>65534 registers in chunk)");
    keel::u16 r = keel::as<keel::u16>(allocReg);
    peakReg_ = allocReg + 1;
    nextReg_ = allocReg + 1;
    if (nextReg_ > maxVarReg_)
        maxVarReg_ = nextReg_;
    return r;
}

void ChunkCompiler::emitUpvalLoadRawIfShared(keel::StringRef name, keel::u16 reg)
{
    const keel::u16 *uv = upvalueRegs_.get(name);
    if (!uv)
        return;
    emit(Instruction::make_abcde(OpCode::UPVAL_LOAD, reg, *uv, 1, 0, 0));
}

void ChunkCompiler::emitUpvalStoreIfShared(keel::StringRef name, keel::u16 reg)
{
    const keel::u16 *uv = upvalueRegs_.get(name);
    if (!uv)
        return;
    emitAB(OpCode::UPVAL_STORE, *uv, reg);
}

keel::u16 ChunkCompiler::emitNestedFuncHandle(const NestedFuncInfo &info)
{
    if (info.upvalueNames.empty()) {
        keel::u16 dst = tempReg();
        Value fh = fn_handle::create(info.compiledName, host_.allocator());
        fn_handle::setSource(fh, info.displaySource);
        keel::i32 constIdx = appendConstant(keel::move(fh));
        emitAD(OpCode::LOAD_CONST, dst, constIdx);
        return dst;
    }

    keel::usize totalSlots = 1 + info.upvalueNames.size();
    keel::u16 fhReg = tempReg();
    Value fh = fn_handle::create(info.compiledName, host_.allocator());
    fn_handle::setSource(fh, info.displaySource);
    keel::i32 constIdx = appendConstant(keel::move(fh));
    emitAD(OpCode::LOAD_CONST, fhReg, constIdx);

    keel::u16 base = keel::as<keel::u16>(nextReg_);
    {
        keel::u16 slot0 = tempReg();
        if (fhReg != slot0)
            emitAB(OpCode::MOVE, slot0, fhReg);
    }
    for (const auto &uvName : info.upvalueNames) {
        keel::u16 slot = tempReg();
        const keel::u16 *boxPtr = allScopeUpvalueBoxRegs_.get(uvName);
        if (!boxPtr)
            throw numkit::Error("Compiler: missing upvalue box register");
        keel::u16 boxReg = *boxPtr;
        if (boxReg != slot)
            emitAB(OpCode::MOVE, slot, boxReg);
    }
    keel::u16 dst = tempReg();
    emitABC(OpCode::CLOSURE_MAKE, dst, base, keel::as<keel::u16>(totalSlots));
    return dst;
}

ChunkCompiler::ResolvedSymbol ChunkCompiler::resolveSymbol(keel::StringRef name) const
{
    if (const keel::u16 *uv = upvalueRegs_.get(name))
        return {ResolvedSymbol::Kind::Upvalue, *uv, nullptr, name};
    if (const keel::u16 *vr = varRegisters_.get(name))
        return {ResolvedSymbol::Kind::LocalVar, *vr, nullptr, name};
    if (const NestedFuncInfo *nit = nestedFuncInfo_.get(name))
        return {ResolvedSymbol::Kind::NestedFunc, kInvalidReg, nit, nit->compiledName.as_ref()};
    if (const keel::StringRef sub = resolveFileSubfunc(name); !sub.empty())
        return {ResolvedSymbol::Kind::FileSubfunc, kInvalidReg, nullptr, sub};
    if (isTopLevel_ && !host_.isReservedName(name)) {
        if (const Value *existing = host_.lookupWorkspaceVar(name); existing != nullptr)
            return {ResolvedSymbol::Kind::WorkspaceVar, kInvalidReg, nullptr, name};
    }
    if (host_.isReservedName(name)) {
        const bool topLevelPseudo = isTopLevel_ && (name == "nargin" || name == "nargout");
        if (!topLevelPseudo)
            return {ResolvedSymbol::Kind::Reserved, kInvalidReg, nullptr, name};
    }
    if (host_.hasFunction(name) || host_.isKnownLeafName(name) || host_.hasBuiltinClassCtor(name))
        return {ResolvedSymbol::Kind::KnownFunc, kInvalidReg, nullptr, name};
    return {ResolvedSymbol::Kind::Dynamic, kInvalidReg, nullptr, name};
}

keel::u16 ChunkCompiler::varRegRead(keel::StringRef name)
{
    const ResolvedSymbol sym = resolveSymbol(name);
    switch (sym.kind) {
    case ResolvedSymbol::Kind::Upvalue: {
        keel::u16 reg = varRegLookup(name, /*preloadReserved=*/false);
        keel::i32 nameIdx = addStringConstant(name);
        emit(Instruction::make_abcde(OpCode::UPVAL_LOAD, reg, sym.reg, 0, nameIdx, 0));
        scalarRegs_.reset(reg);
        return reg;
    }
    case ResolvedSymbol::Kind::LocalVar: {
        if (sym.reg < chunk_.numParams || !host_.isReservedName(name)) {
            if (mayClear_ || !definedRegs_.test(sym.reg)) {
                keel::i32 nameIdx = addStringConstant(name);
                emit(Instruction::make_abcde(OpCode::ASSERT_DEF, sym.reg, sym.reg, 0, nameIdx, nargoutContext_));
                if (!mayClear_ && sym.reg < chunk_.numParams)
                    definedRegs_.set(sym.reg);
            }
        }
        return sym.reg;
    }
    case ResolvedSymbol::Kind::NestedFunc: {
        const NestedFuncInfo *nit = sym.nested;
        keel::u16 argBase = keel::as<keel::u16>(nextReg_);
        for (const auto &uvName : nit->upvalueNames) {
            keel::u16 slot = tempReg();
            const keel::u16 *boxPtr = allScopeUpvalueBoxRegs_.get(uvName);
            if (!boxPtr)
                throw numkit::Error("Compiler: missing upvalue box register");
            keel::u16 boxReg = *boxPtr;
            if (boxReg != slot)
                emitAB(OpCode::MOVE, slot, boxReg);
        }
        keel::u16 dst = tempReg();
        keel::i32 funcIdx = addStringConstant(nit->compiledName);
        emit(Instruction::make_abcde(OpCode::CALL, dst, argBase,
                                     keel::as<keel::u16>(nit->upvalueNames.size()),
                                     funcIdx, nargoutContext_));
        return dst;
    }
    case ResolvedSymbol::Kind::FileSubfunc:
    case ResolvedSymbol::Kind::KnownFunc: {
        if (!mayInjectVars_) {
            keel::u16 argBase = nextReg_;
            keel::u16 dst = tempReg();
            keel::i32 funcIdx = addStringConstant(sym.targetName);
            emit(Instruction::make_abcde(OpCode::CALL, dst, argBase, 0, funcIdx, nargoutContext_));
            return dst;
        }
        // Under mayInjectVars_, check dynamic vars before falling back to 0-arg call
        // without registering `name` in varRegisters_ (keeps subsequent `name(arg)` calls intact).
        keel::u16 dst = tempReg();
        keel::i32 nameIdx = addStringConstant(name);
        emit(Instruction::make_abcde(OpCode::ASSERT_DEF, dst, 0, 1, nameIdx, nargoutContext_));
        return dst;
    }
    case ResolvedSymbol::Kind::WorkspaceVar:
    case ResolvedSymbol::Kind::Reserved:
        return varRegLookup(name);
    case ResolvedSymbol::Kind::Dynamic: {
        keel::u16 reg = varRegLookup(name);
        keel::i32 nameIdx = addStringConstant(name);
        emit(Instruction::make_abcde(OpCode::ASSERT_DEF, reg, reg, 0, nameIdx, nargoutContext_));
        return reg;
    }
    }
    return kInvalidReg;
}

keel::u16 ChunkCompiler::tempReg()
{
    // Bytecode reg fields are uint16_t — max 256 distinct slots (0..255).
    // numRegisters is uint16_t, so its count must fit too: cap at 255.
    // Throw early rather than wrap nextReg_ and silently corrupt slot 0+.
    if (nextReg_ >= keel::as<keel::i32>(kInvalidReg))
        throw numkit::Error(
            "Compiler: register limit exceeded (>65534 registers in chunk)");
    keel::u16 r = keel::as<keel::u16>(nextReg_++);
    if (nextReg_ > peakReg_)
        peakReg_ = nextReg_;
    return r;
}

keel::u16 ChunkCompiler::reserveRegs(keel::usize n)
{
    keel::u16 base = nextReg_;
    for (keel::usize i = 0; i < n; ++i)
        tempReg();
    return base;
}

// ============================================================
// Peephole optimization
// ============================================================

void ChunkCompiler::peepholeOptimize()
{
    // No peephole pass runs. A MOVE-elimination + NOP-stripping pass was
    // implemented here but is intentionally disabled: it needs thorough
    // liveness analysis to avoid corrupting register state, and the
    // constant-register cache in compileNumber() already removes most
    // redundant LOAD_CONST instructions. The full (disabled) implementation
    // lives in git history if a future pass wants a starting point; this
    // stub is kept as the pipeline hook (called from compile()).
}

// ============================================================
// Emit helpers
// ============================================================

void ChunkCompiler::emit(Instruction instr)
{
    chunk_.code.push_back(instr);
    chunk_.sourceMap.push_back(currentLoc_);
}

void ChunkCompiler::emitABC(OpCode op, keel::u16 a, keel::u16 b, keel::u16 c)
{
    emit(Instruction::make_abc(op, a, b, c));
}

void ChunkCompiler::emitAB(OpCode op, keel::u16 a, keel::u16 b)
{
    emit(Instruction::make_abc(op, a, b, 0));
}

void ChunkCompiler::emitAD(OpCode op, keel::u16 a, keel::i32 d)
{
    emit(Instruction::make_ad(op, a, d));
}

void ChunkCompiler::emitA(OpCode op, keel::u16 a)
{
    emit(Instruction::make_a(op, a));
}

void ChunkCompiler::emitD(OpCode op, keel::i32 d)
{
    emit(Instruction::make_d(op, d));
}

void ChunkCompiler::emitNone(OpCode op)
{
    emit(Instruction::make_none(op));
}

keel::usize ChunkCompiler::currentPos() const
{
    return chunk_.code.size();
}

void ChunkCompiler::patchJump(keel::usize instrPos, keel::i32 offset)
{
    chunk_.code[instrPos].d = offset;
}

// ============================================================
// Constant pool
// ============================================================

// The single choke point for pool growth: the int32 index space is checked
// here so no caller can wrap it silently (PVS V1029 family).
keel::i32 ChunkCompiler::appendConstant(Value v)
{
    if (chunk_.constants.size() >= keel::as<keel::usize>(keel::Limits<keel::i32>::kMax))
        throw numkit::Error(
            "Compiler: constant pool limit exceeded (>2^31-1 entries in one chunk)");
    keel::i32 idx = keel::as<keel::i32>(chunk_.constants.size());
    chunk_.constants.push_back(keel::move(v));
    return idx;
}

keel::i32 ChunkCompiler::appendString(keel::StringRef s)
{
    if (chunk_.strings.size() >= keel::as<keel::usize>(keel::Limits<keel::i32>::kMax))
        throw numkit::Error(
            "Compiler: string pool limit exceeded (>2^31-1 entries in one chunk)");
    keel::i32 idx = keel::as<keel::i32>(chunk_.strings.size());
    chunk_.strings.push_back(keel::String::from(s));
    return idx;
}

keel::i32 ChunkCompiler::addConstant(keel::f64 value)
{
    // Check if constant already exists (preserve -0.0 vs +0.0 signbit)
    for (keel::usize i = 0; i < chunk_.constants.size(); ++i) {
        if (chunk_.constants[i].isScalar() && chunk_.constants[i].type() == ValueType::DOUBLE) {
            keel::f64 cv = chunk_.constants[i].toScalar();
            if (cv == value && keel::signbit(cv) == keel::signbit(value))
                return keel::as<keel::i32>(i);
        }
    }
    return appendConstant(Value::scalar(value, host_.allocator()));
}

keel::i32 ChunkCompiler::addStringConstant(keel::StringRef s)
{
    for (keel::usize i = 0; i < chunk_.strings.size(); ++i) {
        if (chunk_.strings[i] == s)
            return keel::as<keel::i32>(i);
    }
    return appendString(s);
}

// ============================================================
// AST compilation
// ============================================================

keel::u16 ChunkCompiler::compileNode(const ASTNode *node)
{
    if (node && !fusedOperandRegs_.empty()) {
        if (const keel::u16 *r = fusedOperandRegs_.get(node))
            return *r;
    }
    // Single-value sink: a brace cell-index c{sub} may produce a comma-separated list
    // once the producer emits one; collapse it in place so single-value contexts never
    // see a CSL. COLLAPSE is a runtime no-op on a non-CSL, so this is inert until the
    // CELL_GET producer is flipped (brick 5b). Splice contexts call compileNodeExpand
    // directly and skip this. See dev-docs/memory/csl_first_class.md.
    keel::u16 reg = compileNodeExpand(node);
    if (node && (node->type == NodeType::CELL_INDEX
                 || node->type == NodeType::FIELD_ACCESS
                 || node->type == NodeType::DYNAMIC_FIELD_ACCESS))
        emitAB(OpCode::COLLAPSE, reg, reg);
    return reg;
}

keel::u16 ChunkCompiler::compileNodeExpand(const ASTNode *node)
{
    if (!node)
        return 0;
    if (!fusedOperandRegs_.empty()) {
        if (const keel::u16 *r = fusedOperandRegs_.get(node))
            return *r;
    }

    StackGuard::check("bytecode compilation");

    // Preserve enclosing parent expression's SourceLoc across child sub-expressions so
    // post-order parent instructions (CALL, BINARY_OP, INDEX, ASSIGN) keep their own
    // start (line, col) instead of inheriting a trailing argument's continuation line.
    struct SourceLocGuard {
        SourceLoc &target;
        SourceLoc saved;
        bool restore;
        SourceLocGuard(SourceLoc &loc, bool shouldRestore) noexcept
            : target(loc), saved(loc), restore(shouldRestore) {}
        ~SourceLocGuard() noexcept {
            if (restore) {
                target = saved;
            }
        }
    };
    const bool restoreParentLoc = (currentLoc_.line > 0 && node->type != NodeType::BLOCK);
    SourceLocGuard locGuard(currentLoc_, restoreParentLoc);

    // Update current source location from AST node (if it has valid line info)
    if (node->line > 0) {
        currentLoc_.line = node->line;
        currentLoc_.col = node->col;
    }

    {
        keel::u16 chainReg = 0;
        if (tryCompileChainedSubsref(node, chainReg))
            return chainReg;
    }

    switch (node->type) {
    case NodeType::BLOCK:
        return compileBlock(node);
    case NodeType::NUMBER_LITERAL:
        return compileNumber(node);
    case NodeType::IMAG_LITERAL: {
        // 0i / 0j evaluates to real double 0; non-zero 3i -> complexScalar(0, 3)
        keel::u16 dst = tempReg();
        if (node->numValue == 0.0) {
            keel::i32 idx = addConstant(0.0);
            emitAD(OpCode::LOAD_CONST, dst, idx);
            scalarRegs_.set(dst);
        } else {
            keel::i32 idx = appendConstant(
                Value::complexScalar(0.0, node->numValue, nullptr));
            emitAD(OpCode::LOAD_CONST, dst, idx);
        }
        return dst;
    }
    case NodeType::STRING_LITERAL:
        return compileString(node);
    case NodeType::DQSTRING_LITERAL: {
        keel::u16 dst = tempReg();
        keel::i32 idx = appendConstant(strings::scalar(node->strValue, nullptr));
        emitAD(OpCode::LOAD_CONST, dst, idx);
        return dst;
    }
    case NodeType::BOOL_LITERAL:
        return compileBool(node);
    case NodeType::IDENTIFIER:
        return compileIdentifier(node);
    case NodeType::ASSIGN:
        return compileAssign(node);
    case NodeType::MULTI_ASSIGN:
        return compileMultiAssign(node);
    case NodeType::BINARY_OP:
        return compileBinaryOp(node);
    case NodeType::UNARY_OP:
        return compileUnaryOp(node);
    case NodeType::EXPR_STMT:
        return compileExprStmt(node);
    case NodeType::IF_STMT:
        return compileIf(node);
    case NodeType::SWITCH_STMT:
        return compileSwitch(node);
    case NodeType::TRY_STMT:
        return compileTryCatch(node);
    case NodeType::GLOBAL_STMT:
    case NodeType::PERSISTENT_STMT:
        return compileGlobalPersistent(node);
    case NodeType::FIELD_ACCESS:
        return compileFieldAccess(node);
    case NodeType::DYNAMIC_FIELD_ACCESS: {
        // s.(expr) — child[0]=obj, child[1]=field name expr
        keel::u16 obj = compileNode(node->children[0].get());
        keel::u16 nameReg = compileNode(node->children[1].get());
        keel::u16 dst = tempReg();
        emitABC(OpCode::FIELD_GET_DYN, dst, obj, nameReg);
        return dst;
    }
    case NodeType::CELL_INDEX:
        return compileCellIndex(node);
    case NodeType::CELL_LITERAL:
        return compileCellLiteral(node);
    case NodeType::ANON_FUNC:
        return compileAnonFunc(node);
    case NodeType::WHILE_STMT:
        return compileWhile(node);
    case NodeType::BREAK_STMT:
        return compileBreak(node);
    case NodeType::CONTINUE_STMT:
        return compileContinue(node);
    case NodeType::FOR_STMT:
        return compileFor(node);
    case NodeType::COLON_EXPR:
        return compileColonExpr(node);
    case NodeType::MATRIX_LITERAL:
        return compileMatrixLiteral(node);
    case NodeType::INDEX:
        return compileIndexExpr(node);
    case NodeType::CALL:
        return compileCall(node);
    case NodeType::COMMAND_CALL:
        return compileCommandCall(node);
    case NodeType::FUNCTION_DEF:
        return compileFunctionDef(node);
    case NodeType::ARGUMENTS_BLOCK:
        return 0;
    case NodeType::CLASSDEF_DEF:
        host_.registerClassDef(node); // register the class; emits no code
        return 0;
    case NodeType::RETURN_STMT:
        return compileReturn(node);
    case NodeType::SUPERCLASS_REF: {
        keel::u16 msgReg = tempReg();
        keel::String msg = keel::format(
            "superclass reference '{}' must be called: use lhs@{}(...)",
            node->strValue, node->strValue);
        keel::i32 msgIdx = addStringConstant(msg);
        emitAD(OpCode::LOAD_STRING, msgReg, msgIdx);
        emitA(OpCode::THROW, msgReg);
        return msgReg;
    }
    case NodeType::END_VAL: {
        if (indexContextArr_ == kInvalidReg) {
            keel::u16 msgReg = tempReg();
            keel::i32 msgIdx = addStringConstant("'end' used outside of indexing context");
            emitAD(OpCode::LOAD_STRING, msgReg, msgIdx);
            emitA(OpCode::THROW, msgReg);
            return msgReg;
        }
        keel::u16 dst = tempReg();
        emit(Instruction::make_abcde(OpCode::LOAD_END,
                                     dst,
                                     indexContextArr_,
                                     indexContextDim_,
                                     keel::as<keel::i32>(indexContextNdims_),
                                     0));
        return dst;
    }
    case NodeType::DELETE_ASSIGN:
        return compileDeleteAssign(node);
    default:
        throw numkit::Error(
            keel::format("Compiler: unsupported node type {}",
                         keel::as<keel::i32>(node->type)).c_str());
    }
}

} // namespace numkit
