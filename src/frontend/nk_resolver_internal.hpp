#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash.h>
#include <keel/hash_map.h>
#include <keel/small_array.h>
#include <keel/string.h>
#include <numkit/engine/nk_resolver.hpp>
#include "frontend/nk_builtin_sigs.hpp"

namespace numkit {

inline constexpr keel::u64 kNkMaxExactF64Int = 9007199254740992ULL; // 2^53
inline constexpr keel::u64 kNkMaxExactF32Int = 16777216ULL;         // 2^24

[[nodiscard]] inline keel::u64 nkPairKey(keel::u32 a, keel::u32 b) noexcept
{
    return (keel::as<keel::u64>(a) << 32) | keel::as<keel::u64>(b);
}

[[nodiscard]] inline keel::u64 nkPtrKey(const void *p) noexcept
{
    return keel::as<keel::u64>(reinterpret_cast<keel::usize>(p));
}

[[nodiscard]] NkConstVal nkCloneConstVal(const NkConstVal &src, keel::Allocator *alloc = nullptr);
void nkCopyDims(keel::SmallArray<NkShapeDim, 4> &dst, keel::ArrayRef<NkShapeDim> src);
[[nodiscard]] bool nkIsTopLevelBorrowRootIdent(const NkExpr *e, keel::String &outName);

enum class NkAliasState : keel::u8 { Unresolved, Resolving, Resolved };

struct NkAliasInfo
{
    NkAliasState state = NkAliasState::Unresolved;
    NkTypeId resolvedType = kNkTypeInvalid;
    bool wasAssignOrAlias = false;
    bool isValueAlias = false;
    NkSymbolId valueSymId = kNkInvalidId;
    const NkType *rhsAst = nullptr;
    const NkStmt *declStmt = nullptr;
};

struct NkLocalBinding
{
    NkSymbolId symId = kNkInvalidId;
    keel::String name;
    NkSymbolKind kind = NkSymbolKind::LocalVar;
    NkTypeId baseType = kNkTypeInvalid;
    NkTypeId flowType = kNkTypeInvalid;
    bool isAssigned = false;
    bool isRead = false;
    bool isMutated = false;
    bool isImmutableRecFn = false;
    bool hasExplicitTypeAnn = false;
    bool isNarrowedFromOpt = false;
    bool isNarrowedFromAny = false;
    bool lostValueMutChecked = false;
    bool hasPendingValueMut = false;
    bool readSincePendingMut = false;
    keel::u32 scopeDepth = 0u;
    keel::u32 fnDepth = 0u;
    keel::u32 loopId = 0u;
    NkSpan span;
    NkConstVal constVal;
};

struct NkBorrowPath
{
    keel::String rootName;
    keel::SmallArray<keel::String, 3> fields;
    bool hasIndex = false;
    bool crossesBox = false;
    bool crossesNarrowedOpt = false;
    bool crossesStrMat = false;
    bool isMutable = false;
    bool isLocalBorrowVar = false;
    bool canPruneInSubblock = false;
    keel::String borrowVarName;
    keel::u32 borrowScopeDepth = 0u;
    keel::u32 borrowFnDepth = 0u;
    NkSpan span;
};

struct NkFnContext
{
    keel::u32 fnDepth = 0u;
    bool isTrailingBlock = false;
    bool isModuleFn = false;
    bool isMethodByValueSelf = false;
    bool isInDefer = false;
    bool isInTaskWorker = false;
    bool hasExplicitReturn = false;
    bool sawReturn = false;
    bool returnArityKnown = false;
    keel::u32 returnArity = 0u;
    keel::u32 loopDepth = 0u;
    keel::u32 nextLoopId = 1u;
    keel::u32 endIndexDepth = 0u;
    NkTypeId endContainerType = kNkTypeInvalid;
    keel::Array<NkTypeId> expectedReturns;
    keel::Array<keel::String> typeParamNames;
    keel::Array<NkTypeId> typeParamIds;
    keel::Array<NkLocalBinding> locals;
    keel::Array<keel::usize> scopeMarks;
    keel::Array<NkBorrowPath> activeBorrows;
    keel::HashMap<keel::String, NkSpan> deferLockedVars;
    keel::HashMap<keel::String, NkTypeId> narrowedFields;
    keel::HashMap<keel::String, NkSpan> deadShadowCandidates;
    bool isNestedFn = false;
    bool isScriptMain = false;
    bool selfMutatedUnreturned = false;
    NkSpan selfMutSpan;
    const NkStmt *currentFnDecl = nullptr;
    keel::HashMap<keel::String, keel::u8> splitBoundLocals;
    keel::HashMap<keel::String, keel::u8> splitUsedExterns;
};

struct NkStructInfoTmp
{
    NkModuleId modId = kNkInvalidId;
    keel::u32 stmtIdx = 0u;
    NkTypeId typeId = kNkTypeInvalid;
};

struct NkResolverCtx
{
    NkResolvedProgram &prog;
    const NkResolveOptions &opts;
    keel::Allocator *alloc = nullptr;
    keel::HashMap<keel::String, NkModuleId> loadedModules;
    keel::HashMap<keel::String, keel::u8> moduleLoadState;
    keel::Array<keel::String> importStack;
    keel::HashMap<keel::u64, NkAliasInfo> aliases;
    keel::HashMap<keel::u64, keel::u8> pureFnCache;
    keel::HashMap<keel::u64, keel::u8> mfileCallCache;
    keel::HashMap<keel::u64, keel::u8> mutTopVars;
    keel::HashMap<keel::u64, keel::u32> monomorphMap;
    keel::Array<keel::u32> currentTypeParamIds;
    keel::HashMap<keel::String, keel::u32> currentTypeParamMap;
    keel::u32 activeMonomorphId = kNkInvalidId;
    bool inUninstantiatedGeneric = false;
    keel::HashMap<keel::String, NkTypeId> concreteTypeParams;
    keel::HashMap<keel::String, NkShapeDim> concreteDimParams;
    keel::HashMap<keel::String, keel::u8> usedAsValueDimParams;
    keel::u32 nextLoopCounter = 1u;

    NkResolverCtx(NkResolvedProgram &p, const NkResolveOptions &o, keel::Allocator *a)
        : prog(p), opts(o), alloc(a ? a : keel::default_allocator())
    {}

    void emitDiag(NkDiagSeverity sev, const NkSpan &sp, keel::StringRef code, keel::StringRef msg);
    void emitError(const NkSpan &sp, keel::StringRef code, keel::StringRef msg)
    {
        emitDiag(NkDiagSeverity::Error, sp, code, msg);
    }
    void emitWarn(const NkSpan &sp, keel::StringRef code, keel::StringRef msg)
    {
        emitDiag(opts.denyWarnings ? NkDiagSeverity::Error : NkDiagSeverity::Warning, sp, code, msg);
    }
    void recordExpr(NkResolvedModule &mod, const NkExpr *e, const NkResolvedExprInfo &info);
    [[nodiscard]] const NkResolvedExprInfo *findActiveExpr(NkModuleId modId, const NkExpr *e) const noexcept;

    // nk_resolver_modules.cpp
    [[nodiscard]] NkModuleId loadStdModule(keel::StringRef name, const NkSpan &sp);
    [[nodiscard]] NkModuleId loadImport(NkModuleId fromModId, keel::StringRef rawPath, const NkSpan &sp);
    [[nodiscard]] NkModuleId loadNkFileModule(keel::StringRef canonPath, keel::StringRef src, bool isEntry);
    [[nodiscard]] NkModuleId loadMFileModule(keel::StringRef canonPath, keel::StringRef src);
    [[nodiscard]] bool readVirtualOrFs(keel::StringRef path, keel::String &outSrc) const;
    [[nodiscard]] bool resolveImportFile(keel::StringRef baseDir, keel::StringRef rawPath,
                                         keel::String &outCanon, keel::String &outSrc,
                                         bool &outIsMFile) const;
    [[nodiscard]] keel::String normalizeRelPath(keel::StringRef baseDir, keel::StringRef rel) const;

    // nk_resolver_decls.cpp
    void resolveModuleDecls(NkModuleId modId);
    [[nodiscard]] NkTypeId resolveTypeAst(NkModuleId modId, const NkType *tyAst, bool allowRef = true,
                                          bool allowDynamicRef = false, bool reportErrors = true);
    [[nodiscard]] NkTypeId expandAlias(NkModuleId modId, NkSymbolId symId,
                                       keel::ArrayRef<NkTypeOrDim> args, const NkSpan &sp);
    [[nodiscard]] bool evalCompileTimeConst(NkModuleId modId, const NkExpr *e, NkConstVal &out,
                                            bool reportErr = false);
    [[nodiscard]] bool checkPureInitExpr(NkModuleId modId, const NkExpr *e, keel::u32 declIdx,
                                         bool reportErr);
    [[nodiscard]] bool isModuleFnPure(NkModuleId modId, NkSymbolId symId);
    [[nodiscard]] bool doesFnCallMFile(NkModuleId modId, NkSymbolId symId);
    [[nodiscard]] bool doesFnLitCallMFile(NkModuleId modId, const NkExpr *fnLit);
    void checkPrivateInPublic(NkModuleId modId);
    void checkStructValueCycles(NkModuleId modId);
    [[nodiscard]] bool isShadowingTypeParam(keel::StringRef name) const noexcept;

    // nk_resolver_generics.cpp
    [[nodiscard]] bool unifyType(NkTypeId pattern, NkTypeId actual, keel::HashMap<keel::u32, NkTypeId> &typeSubst,
                                 keel::HashMap<keel::u32, NkShapeDim> &dimSubst, const NkConstVal *actualConst = nullptr);
    [[nodiscard]] NkTypeId substituteType(NkTypeId ty, const keel::HashMap<keel::u32, NkTypeId> &typeSubst,
                                          const keel::HashMap<keel::u32, NkShapeDim> &dimSubst);
    [[nodiscard]] keel::u32 recordMonomorph(NkModuleId modId, NkSymbolId symId, keel::ArrayRef<NkTypeId> targs,
                                            keel::ArrayRef<NkShapeDim> dargs, NkTypeId concreteFnType);
    [[nodiscard]] keel::u32 recordMethodMonomorph(NkModuleId modId, NkSymbolId structSymId, keel::u32 methodIdx,
                                                  NkTypeId ownerStructTy, keel::ArrayRef<NkTypeId> targs,
                                                  keel::ArrayRef<NkShapeDim> dargs, NkTypeId concreteFnType);
    [[nodiscard]] NkTypeId instantiateStruct(NkModuleId defModId, NkSymbolId structSymId, keel::ArrayRef<NkTypeOrDim> astArgs,
                                             NkModuleId callerModId, const NkSpan &sp, bool reportErrors);
    [[nodiscard]] NkTypeId instantiateStructResolved(NkModuleId defModId, keel::u32 baseDefIdx,
                                                     keel::ArrayRef<NkTypeId> targs, keel::ArrayRef<NkShapeDim> dargs);
    void instantiatePendingMonomorphs();
    [[nodiscard]] bool evalStaticIsa(NkTypeId valType, NkTypeId targetType, bool &outResult) const noexcept;

    // nk_resolver_expr.cpp
    [[nodiscard]] NkResolvedExprInfo resolveExpr(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkTypeId expectedType = kNkTypeInvalid);
    [[nodiscard]] bool resolveAmbiguousExprList(NkModuleId modId, NkFnContext *fnCtx, keel::Array<NkExprPtr> &exprs, NkExprListMeta &meta);
    [[nodiscard]] bool resolveAmbiguousCallRow(NkModuleId modId, NkFnContext *fnCtx, NkCallArgRow &row);
    [[nodiscard]] NkResolvedExprInfo resolveBinary(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e);
    [[nodiscard]] NkResolvedExprInfo resolveUnary(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e);
    [[nodiscard]] NkResolvedExprInfo resolveFieldAccess(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e);
    [[nodiscard]] NkResolvedExprInfo resolveIndex(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e);
    [[nodiscard]] NkResolvedExprInfo resolveMatLit(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkTypeId expectedType);
    [[nodiscard]] NkResolvedExprInfo resolveStructLit(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkTypeId expectedType);
    [[nodiscard]] NkResolvedExprInfo resolveFnLit(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkTypeId expectedType,
                                                  bool isLocalRecGroup = false, const keel::HashMap<keel::String, keel::u8> *recGroupNames = nullptr,
                                                  bool forceTaskWorker = false);
    [[nodiscard]] NkResolvedExprInfo resolveIfExpr(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkTypeId expectedType);
    [[nodiscard]] NkResolvedExprInfo resolveMatchExpr(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkTypeId expectedType);
    [[nodiscard]] NkResolvedExprInfo resolveTryExpr(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkTypeId expectedType);
    [[nodiscard]] bool extractBorrowPath(const NkExpr *e, NkFnContext *fnCtx, NkBorrowPath &out) const;

    // nk_resolver_calls.cpp
    [[nodiscard]] NkResolvedExprInfo resolveCall(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkTypeId expectedType, bool hasTrailingBlock = false);
    [[nodiscard]] NkResolvedExprInfo resolveCallWithBlock(NkModuleId modId, NkFnContext *fnCtx, NkStmt *st);
    [[nodiscard]] NkResolvedExprInfo resolveMatOrDictCtor(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, bool isDict, NkTypeId targetType);
    [[nodiscard]] NkResolvedExprInfo resolveBuiltinCall(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, const NkBuiltinFnSpec *spec,
                                                        keel::StringRef modName, NkTypeId expectedType);
    [[nodiscard]] NkResolvedExprInfo resolveStructCtor(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkTypeId structType);
    [[nodiscard]] NkResolvedExprInfo resolveMFileCall(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkModuleId mModId, keel::StringRef fnName);
    [[nodiscard]] NkResolvedExprInfo bindAndResolveFnCall(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e, NkTypeId calleeFnTy,
                                                          NkModuleId declModId, NkSymbolId declSymId, keel::u32 methodIdx,
                                                          NkTypeId ownerStructTy, bool takesSelf, bool hasTrailingBlock);
    void validateCAbiFnType(NkTypeId fnTy, const NkSpan &sp, keel::StringRef apiName);
    void checkFmtString(keel::StringRef fmtStr, const NkSpan &sp, keel::ArrayRef<NkTypeId> argTypes);
    void resolveCompoundAssignStmt(NkModuleId modId, NkFnContext &fnCtx, NkStmt *st);
    void invalidateNarrowedFieldsForRoot(NkFnContext &fnCtx, keel::StringRef root, keel::StringRef fullPath = {}, bool isImpureCall = false);

    // nk_resolver_flow.cpp
    void resolveModuleBodies(NkModuleId modId);
    [[nodiscard]] bool resolveBlock(NkModuleId modId, NkFnContext &fnCtx, NkBlock &blk, bool allowTrailing,
                                    NkTypeId expectedTrail, NkTypeId &outTrailType, bool &outDiverges);
    void resolveStmt(NkModuleId modId, NkFnContext &fnCtx, NkStmt *st, bool &outDiverges);
    void resolveAssignStmt(NkModuleId modId, NkFnContext &fnCtx, NkStmt *st);
    void resolveMatchExhaustiveness(NkModuleId modId, NkTypeId scrutType, const keel::Array<NkMatchArm> &arms,
                                    bool isExpr, const NkSpan &sp, bool &outCoversAll);
    [[nodiscard]] NkLocalBinding *findLocal(NkFnContext &fnCtx, keel::StringRef name) noexcept;
    [[nodiscard]] const NkLocalBinding *findLocal(const NkFnContext &fnCtx, keel::StringRef name) const noexcept;
    [[nodiscard]] NkSymbol *findTopSymbol(NkModuleId modId, keel::StringRef name) noexcept;
    [[nodiscard]] NkSymbol *findExportSymbol(NkModuleId modId, keel::StringRef name, const NkSpan &sp, bool reportPrivate);
    void prescanSplitBinding(NkModuleId modId, NkFnContext &fnCtx, const NkExpr *fnLit,
                             const keel::Array<keel::String> &outerNames, const keel::HashMap<keel::String, keel::u8> &recGroupNames);
    void checkDisjointBorrows(const keel::Array<NkBorrowPath> &paths, const NkSpan &callSp);
    void checkBorrowConflictWithAccess(NkFnContext &fnCtx, const NkBorrowPath &access, bool isWrite, bool isRead);
    void checkUnusedSymbols(NkModuleId modId);
};

// Semantic type conversion & lattice helpers (nk_sema_lattice.cpp)
[[nodiscard]] bool nkAdaptConstLiteral(const NkConstVal &cv, NkTypeId target, const NkTypePool &pool, keel::String &outErr);
[[nodiscard]] bool nkCanImplicitlyConvert(const NkTypePool &pool, NkTypeId from, NkTypeId to, const NkConstVal *fromConst = nullptr);
[[nodiscard]] NkTypeId nkCommonNumericType(const NkTypePool &pool, NkTypeId a, NkTypeId b, const NkConstVal *ca = nullptr, const NkConstVal *cb = nullptr);
[[nodiscard]] NkTypeId nkJoinTypes(NkTypePool &pool, NkTypeId a, NkTypeId b);
[[nodiscard]] bool nkBroadcastDimsND(keel::ArrayRef<NkShapeDim> a, keel::ArrayRef<NkShapeDim> b, keel::SmallArray<NkShapeDim, 4> &out, bool &outOuterWarn);
[[nodiscard]] bool nkJoinShapes(keel::ArrayRef<NkShapeDim> a, keel::ArrayRef<NkShapeDim> b, keel::SmallArray<NkShapeDim, 4> &out);
[[nodiscard]] bool nkIsMat1D(const NkTypePool &pool, NkTypeId ty, bool &outDefinitelyND);
[[nodiscard]] bool nkIntRangeOf(NkTypeId intTy, bool &isSigned, keel::i64 &sMin, keel::i64 &sMax, keel::u64 &uMax) noexcept;
[[nodiscard]] bool nkIsPureBuiltinCall(keel::StringRef modName, keel::StringRef fnName) noexcept;
[[nodiscard]] bool nkBlockUsesIdentFrom(const NkBlock &blk, keel::usize startStmtIdx, keel::StringRef name) noexcept;
void nkCollectBlockRootPaths(const NkBlock &blk, const NkFnContext &fnCtx, keel::Array<NkBorrowPath> &out);

struct NkNarrowSnapshot
{
    keel::Array<keel::String> varNames;
    keel::Array<NkTypeId> varTypes;
    keel::Array<bool> varOpts;
    keel::Array<bool> varAnys;
    keel::Array<keel::String> fieldKeys;
    keel::Array<bool> fieldExisted;
    keel::Array<NkTypeId> fieldOldTypes;
};

[[nodiscard]] bool nkExtractFieldPathKey(const NkExpr *e, keel::String &outKey, keel::String &outRoot);
void nkExtractNarrowingFromCond(NkResolverCtx &ctx, NkModuleId modId, NkFnContext &fnCtx, const NkExpr *cond, bool negate, NkNarrowSnapshot &snap);
void nkApplyMatchArmNarrowing(NkResolverCtx &ctx, NkFnContext &fnCtx, const NkExpr *scrut, NkTypeId scrutType, const NkMatchArm &arm, NkNarrowSnapshot &snap);
void nkRestoreNarrowings(NkResolverCtx &ctx, NkFnContext &fnCtx, const NkNarrowSnapshot &snap);
void nkWidenLoopMutatedMats(NkResolverCtx &ctx, NkFnContext &fnCtx, const NkBlock &blk, keel::usize nLoc);
void nkResolveLocalFnGroup(NkResolverCtx &ctx, NkModuleId modId, NkFnContext &fnCtx, NkStmt *const *stmts, keel::usize count, keel::u32 curDepth);

} // namespace numkit
