// src/compiler/chunk_compiler.hpp
//
// Stack-allocated single-chunk bytecode compiler. One fresh instance compiles a
// script, function, nested function, or anonymous closure with zero mutable
// state carried between compilations.
#pragma once

#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "compiler/compiler.hpp"

namespace numkit {

class ChunkCompiler
{
    friend class IndexContextGuard;

public:
    struct NestedFuncInfo
    {
        keel::String compiledName;
        keel::String displaySource;
        keel::Array<keel::String> upvalueNames;

        NestedFuncInfo clone(keel::Allocator *alloc = nullptr) const
        {
            return NestedFuncInfo{
                compiledName.clone(alloc),
                displaySource.clone(alloc),
                upvalueNames.clone(alloc),
            };
        }
    };

    struct EnclosingLexicalContext
    {
        keel::Array<keel::String> inheritedUpvalueNames;
        keel::HashMap<keel::String, NestedFuncInfo> siblingNestedFuncs;
    };

    ChunkCompiler(CompileHost &host,
                  const CompileOrigin &origin,
                  const CompileContext *ctx = nullptr,
                  const EnclosingLexicalContext *lexicalCtx = nullptr) noexcept
        : host_(host)
        , origin_(origin)
        , activeCtx_(ctx)
        , lexicalCtx_(lexicalCtx)
    {}

    BytecodeChunk compileScript(const ASTNode *ast,
                                keel::Arc<const keel::String> sourceCode = nullptr);
    BytecodeChunk compileFunction(const ASTNode *funcDef,
                                  keel::Arc<const keel::String> sourceCode = nullptr);

private:
    struct RegBitset
    {
        keel::Array<keel::u64> words;

        bool test(keel::usize pos) const
        {
            keel::usize w = pos >> 6;
            return w < words.size() && ((words[w] >> (pos & 63)) & 1ULL) != 0;
        }
        void set(keel::usize pos)
        {
            keel::usize w = pos >> 6;
            if (w >= words.size())
                words.resize(w + 1, 0ULL);
            words[w] |= (1ULL << (pos & 63));
        }
        void reset() { keel::fill(words.begin(), words.end(), 0ULL); }
        void reset(keel::usize pos)
        {
            keel::usize w = pos >> 6;
            if (w < words.size())
                words[w] &= ~(1ULL << (pos & 63));
        }
    };

    struct ResolvedSymbol
    {
        enum class Kind : keel::u8
        {
            Upvalue,
            LocalVar,
            NestedFunc,
            FileSubfunc,
            WorkspaceVar,
            Reserved,
            KnownFunc,
            Dynamic,
        };
        Kind kind = Kind::Dynamic;
        keel::u16 reg = kInvalidReg;
        const NestedFuncInfo *nested = nullptr;
        keel::StringRef targetName;
    };

    struct LoopContext
    {
        keel::Array<keel::usize> breakPatches;
        keel::Array<keel::usize> continuePatches;
        bool isForLoop = false;
        keel::i32 tryDepthAtEntry = 0;
    };

    keel::StringRef resolveFileSubfunc(keel::StringRef name) const
    {
        if (origin_.fileSubfuncs) {
            if (const keel::String *q = origin_.fileSubfuncs->get(name))
                return q->as_ref();
        }
        return {};
    }

    ResolvedSymbol resolveSymbol(keel::StringRef name) const;
    keel::u16 varRegWrite(keel::StringRef name);
    keel::u16 varRegRead(keel::StringRef name);
    keel::u16 varRegLookup(keel::StringRef name, bool preloadReserved = true);
    keel::u16 allocPinnedReg();
    void markAssigned(keel::StringRef name)
    {
        if (!chunk_.assignedVars.contains(name))
            chunk_.assignedVars.insert(keel::String::from(name));
    }

    void preImportGlobals(const ASTNode *ast);
    void collectAllIdentifiers(const ASTNode *node, keel::HashSet<keel::String> &out);
    void collectAssignedNames(const ASTNode *node, keel::Array<keel::String> &out);
    void preallocateAssignedVars(const ASTNode *body);
    void preallocatePinnedConstants(const ASTNode *body);
    keel::u16 tempReg();

    void emit(Instruction instr);
    void emitABC(OpCode op, keel::u16 a, keel::u16 b, keel::u16 c);
    void emitAB(OpCode op, keel::u16 a, keel::u16 b);
    void emitAD(OpCode op, keel::u16 a, keel::i32 d);
    void emitA(OpCode op, keel::u16 a);
    void emitD(OpCode op, keel::i32 d);
    void emitNone(OpCode op);

    keel::usize currentPos() const;
    void patchJump(keel::usize instrPos, keel::i32 offset);
    keel::i32 addConstant(keel::f64 value);
    keel::i32 addStringConstant(keel::StringRef s);
    keel::i32 appendConstant(Value v);
    keel::i32 appendString(keel::StringRef s);
    keel::u16 reserveRegs(keel::usize n);

    keel::u16 compileNode(const ASTNode *node);
    keel::u16 compileNodeExpand(const ASTNode *node);
    keel::u16 compileBlock(const ASTNode *node);
    bool tryCompilePairedTransformStmt(const ASTNode *block, keel::usize &idx, keel::u16 &lastReg);
    bool tryCompileCoalescedFusionStmt(const ASTNode *block, keel::usize &idx, keel::u16 &lastReg);

    keel::u16 compileNumber(const ASTNode *node);
    keel::u16 compileString(const ASTNode *node);
    keel::u16 compileBool(const ASTNode *node);
    keel::u16 compileIdentifier(const ASTNode *node);
    keel::u16 compileAssign(const ASTNode *node);
    keel::u16 compileMultiAssign(const ASTNode *node);
    keel::u16 compileBinaryOp(const ASTNode *node);
    keel::u16 emitPlainBinary(keel::StringRef op, keel::u16 left, keel::u16 right);
    keel::u16 emitFusedMulAdd(bool isPlus, const ASTNode *rhs, keel::u16 acc);
    keel::u16 compileUnaryOp(const ASTNode *node);
    keel::u16 compileExprStmt(const ASTNode *node);

    keel::u16 compileIf(const ASTNode *node);
    keel::u16 compileSwitch(const ASTNode *node);
    keel::u16 compileTryCatch(const ASTNode *node);
    keel::u16 compileGlobalPersistent(const ASTNode *node);
    void setupFunctionArguments(const ASTNode *bodyRoot);
    void compileArgumentsPrologue(const ASTNode *bodyRoot);
    keel::u16 compileFieldAccess(const ASTNode *node);
    keel::u16 compileFieldAssign(const ASTNode *node);
    keel::u16 compileCellLiteral(const ASTNode *node);
    keel::u16 compileCellIndex(const ASTNode *node);
    keel::u16 compileCellAssign(const ASTNode *node);

    keel::u16 compileFieldStore(const ASTNode *lhs, const ASTNode *rhsNode,
                               keel::i32 inValReg, bool suppress);
    keel::u16 compileCellStore(const ASTNode *lhs, const ASTNode *rhsNode,
                              keel::i32 inValReg, bool suppress);
    keel::u16 compileIndexStore(const ASTNode *lhs, const ASTNode *rhsNode,
                               keel::i32 inValReg, bool suppress);
    void compileStoreLValue(const ASTNode *target, keel::u16 valReg, bool suppress);

    bool needsGeneralLValuePath(const ASTNode *lhs) const;
    keel::u16 compileLValueStore(const ASTNode *lhs, const ASTNode *rhsNode,
                                keel::i32 inValReg, bool suppress);
    bool tryCompileChainedSubsref(const ASTNode *node, keel::u16 &outReg);
    bool tryCompileChainedSubsasgn(const ASTNode *lhs, const ASTNode *rhsNode,
                                   keel::i32 inValReg, bool suppress,
                                   keel::u16 &outRootReg);
    keel::u16 compileSuperCall(const ASTNode *callNode, const ASTNode *superRef,
                              keel::i32 explicitOutBase, keel::u16 nout);
    keel::u16 compileAnonFunc(const ASTNode *node);
    void collectFreeVars(const ASTNode *node,
                         keel::ArrayRef<keel::String> params,
                         keel::Array<keel::String> &freeVars);
    keel::u16 compileWhile(const ASTNode *node);
    keel::u16 compileBreak(const ASTNode *node);
    keel::u16 compileContinue(const ASTNode *node);
    keel::u16 compileFor(const ASTNode *node);
    keel::u16 compileColonExpr(const ASTNode *node);
    keel::u16 compileMatrixLiteral(const ASTNode *node);
    keel::u16 compileIndexExpr(const ASTNode *node);
    keel::u16 compileIndexAssign(const ASTNode *node);

    keel::u16 compileCall(const ASTNode *node);
    keel::i32 tryCompilePairedPermuteCall(const ASTNode *node, keel::u16 callNargout);
    keel::i32 tryCompileWorkspaceBuiltinCall(const ASTNode *node, keel::StringRef name,
                                             keel::usize nargs);
    bool isFusionKnownIdent(const keel::String &name) const;
    bool isFusionPureSubtree(const ASTNode *op, keel::i32 depth) const;
    keel::i32 tryCompileFused(const ASTNode *node);
    keel::u16 compileFused(const ASTNode *node, keel::i32 ruleId,
                          keel::ArrayRef<const ASTNode *> operands);
    bool tryCompileCoalescedFused(const ASTNode *foldedRhs,
                                  const ASTNode *const *stmts,
                                  keel::usize numStmts,
                                  const keel::String &dstVar,
                                  keel::ArrayRef<keel::StringRef> elimVars);
    keel::u16 compileCommandCall(const ASTNode *node);
    void recordCallArgNames(const ASTNode *callNode, keel::usize callInstrIdx);
    keel::u16 compileFunctionDef(const ASTNode *node,
                                 keel::Arc<const keel::String> sourceCode = nullptr);
    keel::u16 compileReturn(const ASTNode *node);
    void emitVarargoutReturn();
    keel::u16 compileDeleteAssign(const ASTNode *node);
    static FastBuiltinId resolveBuiltinId(keel::StringRef name, keel::usize nargs);

    void emitUpvalLoadRawIfShared(keel::StringRef name, keel::u16 reg);
    void emitUpvalStoreIfShared(keel::StringRef name, keel::u16 reg);
    keel::u16 emitNestedFuncHandle(const NestedFuncInfo &info);
    void peepholeOptimize();

    CompileHost &host_;
    const CompileOrigin &origin_;
    const CompileContext *activeCtx_ = nullptr;
    const EnclosingLexicalContext *lexicalCtx_ = nullptr;

    BytecodeChunk chunk_;
    keel::HashMap<keel::String, keel::u16> varRegisters_;
    keel::i32 nextReg_ = 0;
    keel::i32 peakReg_ = 0;
    keel::i32 maxVarReg_ = 0;
    bool isTopLevel_ = false;
    bool inFunctionBody_ = false;
    const ASTNode *chunkRootAst_ = nullptr;
    bool inFusionFallback_ = false;
    keel::HashMap<const ASTNode *, keel::u16> fusedOperandRegs_;
    keel::u16 nargoutContext_ = 1;
    keel::i32 activeTryDepth_ = 0;
    keel::u16 indexContextArr_ = kInvalidReg;
    keel::u16 indexContextDim_ = 0;
    keel::u16 indexContextNdims_ = 1;
    SourceLoc currentLoc_{};
    bool inSubsrefNormalFallback_ = false;
    const ASTNode *skipSubsasgnChainLhs_ = nullptr;
    keel::HashMap<keel::i32, keel::u16> constRegCache_;
    keel::HashMap<keel::i32, keel::u16> pinnedConstRegs_;
    RegBitset scalarRegs_;
    RegBitset definedRegs_;
    bool mayClear_ = false;
    bool mayInjectVars_ = false;
    keel::HashMap<keel::String, keel::u16> upvalueRegs_;
    keel::HashMap<keel::String, keel::u16> allScopeUpvalueBoxRegs_;
    keel::HashMap<keel::String, NestedFuncInfo> nestedFuncInfo_;
    keel::Array<LoopContext> loopStack_;
};

} // namespace numkit
