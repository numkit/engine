#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>
#include <keel/fs.h>
#include <numkit/engine/m_lexer.hpp>
#include <numkit/engine/m_parser.hpp>
#include <numkit/sys/fs_context.hpp>

namespace numkit {
namespace {

keel::String normalizeSlashesAndDots(keel::StringRef path)
{
    keel::Array<keel::String> parts;
    keel::String cur;
    const bool isAbs = (!path.empty() && (path[0] == '/' || path[0] == '\\'))
        || (path.size() >= 2u && path[1] == ':');
    keel::String drive;
    keel::usize i = 0u;
    if (path.size() >= 2u && path[1] == ':') {
        drive.push_back(path[0]);
        drive.push_back(':');
        i = 2u;
    }
    auto flush = [&]() {
        if (cur.empty()) return;
        if (cur.as_ref() == ".") {
            cur.clear();
            return;
        }
        if (cur.as_ref() == "..") {
            if (!parts.empty() && parts.back().as_ref() != "..") {
                parts.pop_back();
            } else if (!isAbs) {
                parts.push_back(cur.clone());
            }
            cur.clear();
            return;
        }
        parts.push_back(keel::move(cur));
        cur = keel::String();
    };
    for (; i < path.size(); ++i) {
        const char ch = path[i];
        if (ch == '/' || ch == '\\') flush();
        else cur.push_back(ch);
    }
    flush();

    keel::String out;
    if (!drive.empty()) out.append(drive.as_ref());
    if (isAbs) out.push_back('/');
    for (keel::usize k = 0; k < parts.size(); ++k) {
        if (k > 0u) out.push_back('/');
        out.append(parts[k].as_ref());
    }
    if (out.empty()) out.assign(".");
    return out;
}

void extractMFileFuncMeta(const ASTNode *fnNode, NkMFileSig &sig)
{
    sig.primaryName = fnNode->strValue.clone();
    sig.maxOutputs = keel::as<keel::i32>(fnNode->returnNames.size());
    for (const auto &p : fnNode->paramNames) {
        if (p.as_ref() == "varargin") {
            sig.hasVarargin = true;
        } else {
            sig.paramNames.push_back(p.clone());
        }
    }
    if (fnNode->children.empty() || !fnNode->children[0]) return;
    const ASTNode *body = fnNode->children[0].get();
    for (const auto &st : body->children) {
        if (!st || st->type != NodeType::ARGUMENTS_BLOCK) continue;
        for (const auto &decl : st->children) {
            if (!decl || decl->type != NodeType::ARG_DECL) continue;
            const keel::StringRef nm = decl->strValue.as_ref();
            const keel::usize dot = nm.find('.');
            if (dot != keel::npos) {
                sig.argBlockFields.push_back(keel::String::from(nm.substr(dot + 1u)));
            }
        }
    }
}

void extractMFileSig(keel::StringRef src, keel::StringRef stem, NkMFileSig &sig)
{
    sig.primaryName = keel::String::from(stem);
    sig.maxOutputs = 1;
    try {
        MLexer lex(src, 1);
        keel::Array<Token> toks = lex.tokenize();
        MParser parser(keel::move(toks));
        ASTNodePtr ast = parser.parse();
        if (!ast) return;
        const ASTNode *root = ast.get();
        if (root->type == NodeType::BLOCK) {
            for (const auto &ch : root->children) {
                if (!ch) continue;
                if (ch->type == NodeType::CLASSDEF_DEF) {
                    sig.isClassDef = true;
                    sig.primaryName = ch->strValue.clone();
                    for (const auto &mem : ch->children) {
                        if (!mem || mem->type != NodeType::FUNCTION_DEF) continue;
                        bool isStatic = false;
                        for (const auto &attr : mem->classAttrs) {
                            if (attr.as_ref() == "Static") isStatic = true;
                        }
                        if (isStatic) sig.staticMethods.push_back(mem->strValue.clone());
                        if (mem->strValue.as_ref() == sig.primaryName.as_ref()) {
                            extractMFileFuncMeta(mem.get(), sig);
                            sig.isClassDef = true;
                        }
                    }
                    return;
                }
                if (ch->type == NodeType::FUNCTION_DEF) {
                    extractMFileFuncMeta(ch.get(), sig);
                    return;
                }
            }
        } else if (root->type == NodeType::FUNCTION_DEF) {
            extractMFileFuncMeta(root, sig);
        } else if (root->type == NodeType::CLASSDEF_DEF) {
            sig.isClassDef = true;
            sig.primaryName = root->strValue.clone();
        }
    } catch (...) {
        // Keep conservative fallback signature on malformed .m input.
    }
}

} // namespace

void NkResolverCtx::emitDiag(NkDiagSeverity sev, const NkSpan &sp,
                             keel::StringRef code, keel::StringRef msg)
{
    NkDiagnostic d;
    d.severity = sev;
    d.code = keel::String::from(code, alloc);
    d.message = keel::String::from(msg, alloc);
    d.line = sp.line;
    d.col = sp.col;
    d.offset = sp.offset;
    d.length = sp.length;
    prog.diagnostics.push_back(keel::move(d));
}

void NkResolverCtx::recordExpr(NkResolvedModule &mod, const NkExpr *e,
                               const NkResolvedExprInfo &info)
{
    if (!e) return;
    NkResolvedExprInfo cp;
    cp.type = info.type;
    for (NkTypeId mt : info.multiTypes) cp.multiTypes.push_back(mt);
    cp.resolvedSym = info.resolvedSym;
    cp.monomorphId = info.monomorphId;
    cp.indexMode = info.indexMode;
    cp.borrowSlot = info.borrowSlot;
    cp.isLValue = info.isLValue;
    cp.staticIsaKnown = info.staticIsaKnown;
    cp.staticIsaResult = info.staticIsaResult;
    cp.unpackedArgMask = info.unpackedArgMask;
    cp.constVal.kind = info.constVal.kind;
    cp.constVal.isAdaptableInt = info.constVal.isAdaptableInt;
    cp.constVal.isAdaptableFloat = info.constVal.isAdaptableFloat;
    cp.constVal.isAdaptableComplex = info.constVal.isAdaptableComplex;
    cp.constVal.boolVal = info.constVal.boolVal;
    cp.constVal.i64Val = info.constVal.i64Val;
    cp.constVal.u64Bits = info.constVal.u64Bits;
    cp.constVal.f64Real = info.constVal.f64Real;
    cp.constVal.f64Imag = info.constVal.f64Imag;
    cp.constVal.strVal = info.constVal.strVal.clone(alloc);
    cp.constVal.enumType = info.constVal.enumType;
    const keel::u64 key = nkPtrKey(e);
    if (activeMonomorphId != kNkInvalidId && activeMonomorphId < prog.monomorphs.size()) {
        if (!mod.exprInfo.contains(key)) {
            NkResolvedExprInfo mc;
            mc.type = cp.type;
            for (NkTypeId mt : cp.multiTypes) mc.multiTypes.push_back(mt);
            mc.resolvedSym = cp.resolvedSym;
            mc.monomorphId = cp.monomorphId;
            mc.indexMode = cp.indexMode;
            mc.borrowSlot = cp.borrowSlot;
            mc.isLValue = cp.isLValue;
            mc.staticIsaKnown = cp.staticIsaKnown;
            mc.staticIsaResult = cp.staticIsaResult;
            mc.unpackedArgMask = cp.unpackedArgMask;
            mc.constVal = nkCloneConstVal(cp.constVal, alloc);
            mod.exprInfo.put(key, keel::move(mc));
        }
        prog.monomorphs[activeMonomorphId].exprInfo.put(key, keel::move(cp));
        return;
    }
    mod.exprInfo.put(key, keel::move(cp));
}

const NkResolvedExprInfo *NkResolverCtx::findActiveExpr(NkModuleId modId, const NkExpr *e) const noexcept
{
    if (!e) return nullptr;
    if (activeMonomorphId != kNkInvalidId && activeMonomorphId < prog.monomorphs.size()) {
        if (const NkResolvedExprInfo *mi = prog.monomorphs[activeMonomorphId].findExpr(e))
            return mi;
    }
    if (modId < prog.modules.size()) return prog.modules[modId].findExpr(e);
    return nullptr;
}

keel::String NkResolverCtx::normalizeRelPath(keel::StringRef baseDir, keel::StringRef rel) const
{
    if (rel.size() >= 2u && rel[1] == ':') return normalizeSlashesAndDots(rel);
    if (!rel.empty() && (rel[0] == '/' || rel[0] == '\\')) return normalizeSlashesAndDots(rel);
    if (baseDir.empty() || baseDir == ".") return normalizeSlashesAndDots(rel);
    keel::String joined = keel::String::from(baseDir);
    if (joined.back() != '/' && joined.back() != '\\') joined.push_back('/');
    joined.append(rel);
    return normalizeSlashesAndDots(joined.as_ref());
}

bool NkResolverCtx::readVirtualOrFs(keel::StringRef path, keel::String &outSrc) const
{
    const keel::String norm = normalizeSlashesAndDots(path);
    if (opts.virtualFiles) {
        if (const keel::String *vs = opts.virtualFiles->find(norm.as_ref())) {
            outSrc = vs->clone(alloc);
            return true;
        }
        if (const keel::String *vs = opts.virtualFiles->find(path)) {
            outSrc = vs->clone(alloc);
            return true;
        }
    }
    const sys::FsContext *fs = opts.fs;
    if (fs) {
        const auto rp = fs->resolvePath(norm.as_ref());
        if (rp.fs && rp.fs->exists(rp.path.as_ref())) {
            try {
                outSrc = rp.fs->readFile(rp.path.as_ref());
                return true;
            } catch (...) {
                return false;
            }
        }
    }
    return false;
}

bool NkResolverCtx::resolveImportFile(keel::StringRef baseDir, keel::StringRef rawPath,
                                      keel::String &outCanon, keel::String &outSrc,
                                      bool &outIsMFile) const
{
    outIsMFile = false;
    const keel::String base = normalizeRelPath(baseDir, rawPath);
    const keel::StringRef ext = keel::path_extension(base.as_ref());
    if (ext == ".nk" || ext == ".m") {
        if (readVirtualOrFs(base.as_ref(), outSrc)) {
            outCanon = base.clone();
            outIsMFile = (ext == ".m");
            return true;
        }
        return false;
    }
    const keel::String cNk = keel::format("{}.nk", base);
    if (readVirtualOrFs(cNk.as_ref(), outSrc)) {
        outCanon = cNk.clone();
        return true;
    }
    const keel::String cMod = keel::format("{}/mod.nk", base);
    if (readVirtualOrFs(cMod.as_ref(), outSrc)) {
        outCanon = cMod.clone();
        return true;
    }
    const keel::String cM = keel::format("{}.m", base);
    if (readVirtualOrFs(cM.as_ref(), outSrc)) {
        outCanon = cM.clone();
        outIsMFile = true;
        return true;
    }
    return false;
}

NkModuleId NkResolverCtx::loadStdModule(keel::StringRef name, const NkSpan & /*sp*/)
{
    const keel::String key = keel::format("std:{}", name);
    if (const NkModuleId *ex = loadedModules.get(key.as_ref()))
        return *ex;
    const NkModuleId id = keel::as<NkModuleId>(prog.modules.size());
    NkResolvedModule m;
    m.id = id;
    m.kind = NkModuleKind::StdBuiltin;
    m.canonicalPath = keel::String::from(name, alloc);
    prog.modules.push_back(keel::move(m));
    loadedModules.put(key.clone(), id);
    moduleLoadState.put(key.clone(), keel::u8{2});
    return id;
}

NkModuleId NkResolverCtx::loadMFileModule(keel::StringRef canonPath, keel::StringRef src)
{
    if (const NkModuleId *ex = loadedModules.get(canonPath))
        return *ex;
    const NkModuleId id = keel::as<NkModuleId>(prog.modules.size());
    NkResolvedModule m;
    m.id = id;
    m.source = keel::String::from(src, alloc);
    m.canonicalPath = keel::String::from(canonPath, alloc);
    const keel::StringRef stem = keel::path_stem(canonPath);
    extractMFileSig(src, stem, m.mfileSig);
    m.kind = m.mfileSig.isClassDef ? NkModuleKind::MFileClass : NkModuleKind::MFileFunction;
    prog.modules.push_back(keel::move(m));
    loadedModules.put(keel::String::from(canonPath), id);
    moduleLoadState.put(keel::String::from(canonPath), keel::u8{2});
    return id;
}

NkModuleId NkResolverCtx::loadNkFileModule(keel::StringRef canonPath, keel::StringRef src, bool isEntry)
{
    const keel::String norm = normalizeSlashesAndDots(canonPath);
    if (const keel::u8 *st = moduleLoadState.get(norm.as_ref())) {
        if (*st == 1u) {
            keel::String chain;
            for (const auto &s : importStack) {
                if (!chain.empty()) chain.append(" -> ");
                chain.append(s.as_ref());
            }
            if (!chain.empty()) chain.append(" -> ");
            chain.append(norm.as_ref());
            emitError({}, "nk:resolve:import_cycle",
                      keel::format("Circular module import detected: {}", chain).as_ref());
            return kNkInvalidId;
        }
        if (const NkModuleId *ex = loadedModules.get(norm.as_ref()))
            return *ex;
    }

    moduleLoadState.put(norm.clone(), keel::u8{1});
    importStack.push_back(norm.clone());

    const NkModuleId id = keel::as<NkModuleId>(prog.modules.size());
    NkResolvedModule m;
    m.id = id;
    m.kind = NkModuleKind::NkSource;
    m.canonicalPath = norm.clone(alloc);
    m.source = keel::String::from(src, alloc);
    m.parse = parseNkModule(m.source.as_ref(), alloc);
    for (const auto &d : m.parse.diagnostics) {
        prog.diagnostics.push_back({d.severity, d.code.clone(alloc), d.message.clone(alloc),
                                    d.line, d.col, d.offset, d.length});
    }
    prog.modules.push_back(keel::move(m));
    loadedModules.put(norm.clone(), id);

    // First load all top-level use("...") dependencies (DAG order).
    const keel::usize itemCount = prog.modules[id].parse.module.items.size();
    for (keel::usize i = 0; i < itemCount; ++i) {
        const NkStmt *it = prog.modules[id].parse.module.items[i].get();
        if (!it || it->kind != NkStmtKind::Use) continue;
        const NkModuleId depId = loadImport(id, it->usePath.as_ref(), it->span);
        if (depId == kNkInvalidId) continue;
        // Record import symbol right away (Phase 1A may also inspect it).
        keel::String symName = it->name.clone(alloc);
        NkSymbol sym;
        sym.id = keel::as<NkSymbolId>(prog.modules[id].symbols.size());
        sym.kind = NkSymbolKind::ModuleImport;
        sym.isPub = it->isPub;
        sym.name = symName.clone(alloc);
        sym.span = it->span;
        sym.targetModuleId = depId;
        sym.declStmtIdx = keel::as<keel::u32>(i);
        sym.type = prog.types.makeModuleNs(depId);
        // Resolve optional member projection: hann = use("dsp").hann;
        if (!it->useMemberPath.empty()) {
            const NkResolvedModule &dep = prog.modules[depId];
            const keel::StringRef mem0 = it->useMemberPath[0].as_ref();
            if (dep.kind == NkModuleKind::StdBuiltin) {
                if (isNkStdModuleType(dep.canonicalPath.as_ref(), mem0)) {
                    sym.kind = NkSymbolKind::StructType;
                    sym.type = prog.types.makeExtHandle(keel::format("{}.{}", dep.canonicalPath, mem0));
                } else if (const auto *fn = findNkStdModuleFn(dep.canonicalPath.as_ref(), mem0)) {
                    sym.kind = NkSymbolKind::BuiltinFn;
                    sym.isPure = fn->isPure;
                    sym.type = prog.types.makeFn({}, {}, true);
                    sym.name = symName.clone(alloc);
                    sym.constVal.strVal = keel::format("{}.{}", dep.canonicalPath, mem0);
                } else if (const auto *cs = findNkStdModuleConst(dep.canonicalPath.as_ref(), mem0)) {
                    sym.kind = NkSymbolKind::ModuleConst;
                    sym.isPure = true;
                    sym.type = (cs->type != kNkTypeInvalid) ? cs->type
                                                            : prog.types.makeExtHandle("ffi.Ptr");
                } else {
                    emitError(it->span, "nk:resolve:unknown_member",
                              keel::format("Module '{}' has no exported member '{}'",
                                           dep.canonicalPath, mem0).as_ref());
                }
            } else if (dep.kind == NkModuleKind::NkSource) {
                if (const NkSymbolId *es = dep.exports.get(mem0)) {
                    const NkSymbol &srcSym = dep.symbols[*es];
                    sym.kind = srcSym.kind;
                    sym.type = srcSym.type;
                    sym.isPure = srcSym.isPure;
                    sym.targetModuleId = srcSym.targetModuleId;
                    sym.constVal.kind = srcSym.constVal.kind;
                    sym.constVal.i64Val = srcSym.constVal.i64Val;
                    sym.constVal.u64Bits = srcSym.constVal.u64Bits;
                    sym.constVal.f64Real = srcSym.constVal.f64Real;
                    sym.constVal.f64Imag = srcSym.constVal.f64Imag;
                    sym.constVal.boolVal = srcSym.constVal.boolVal;
                    sym.constVal.strVal = srcSym.constVal.strVal.clone(alloc);
                    sym.constVal.enumType = srcSym.constVal.enumType;
                    sym.constVal.isAdaptableInt = srcSym.constVal.isAdaptableInt;
                    sym.constVal.isAdaptableFloat = srcSym.constVal.isAdaptableFloat;
                    sym.constVal.isAdaptableComplex = srcSym.constVal.isAdaptableComplex;
                } else if (dep.allTopSymbols.contains(mem0) && !opts.allowInternalModuleAccess) {
                    emitError(it->span, "nk:resolve:private_symbol",
                              keel::format("Member '{}' of module '{}' is private; add 'pub' in target module",
                                           mem0, dep.canonicalPath).as_ref());
                } else {
                    emitError(it->span, "nk:resolve:unknown_member",
                              keel::format("Module '{}' has no exported member '{}'",
                                           dep.canonicalPath, mem0).as_ref());
                }
            }
        }
        prog.modules[id].allTopSymbols.put(sym.name.clone(alloc), sym.id);
        if (sym.isPub) prog.modules[id].exports.put(sym.name.clone(alloc), sym.id);
        prog.modules[id].symbols.push_back(keel::move(sym));
    }

    resolveModuleDecls(id);
    if (isEntry || opts.isEntryScript || true) {
        // Resolve bodies of all modules in the DAG so semantic errors and monomorphs are complete.
        resolveModuleBodies(id);
    }
    instantiatePendingMonomorphs();
    checkUnusedSymbols(id);

    importStack.pop_back();
    moduleLoadState.put(norm.clone(), keel::u8{2});
    return id;
}

NkModuleId NkResolverCtx::loadImport(NkModuleId fromModId, keel::StringRef rawPath, const NkSpan &sp)
{
    const bool isRel = rawPath.starts_with("./") || rawPath.starts_with("../")
        || rawPath.starts_with(".\\") || rawPath.starts_with("..\\");
    if (!isRel && isNkStdModuleName(rawPath)) {
        return loadStdModule(rawPath, sp);
    }
    const keel::StringRef fromPath = prog.modules[fromModId].canonicalPath.as_ref();
    const keel::StringRef baseDir = keel::path_dirname(fromPath);
    keel::String canon, src;
    bool isM = false;
    if (!resolveImportFile(baseDir, rawPath, canon, src, isM)) {
        emitError(sp, "nk:resolve:module_not_found",
                  keel::format("Cannot find module '{}'", rawPath).as_ref());
        return kNkInvalidId;
    }
    if (isM) return loadMFileModule(canon.as_ref(), src.as_ref());
    return loadNkFileModule(canon.as_ref(), src.as_ref(), false);
}

NkResolvedProgram resolveNkSource(keel::StringRef source, const NkResolveOptions &opts,
                                  keel::Allocator *alloc)
{
    NkResolvedProgram prog;
    NkResolverCtx ctx(prog, opts, alloc);
    const keel::StringRef entryPath = opts.entryVirtualPath.empty()
        ? keel::StringRef("<main>.nk")
        : opts.entryVirtualPath.as_ref();
    prog.entryModuleId = ctx.loadNkFileModule(entryPath, source, true);
    return prog;
}

NkResolvedProgram resolveNkFile(keel::StringRef entryPath, const NkResolveOptions &opts,
                                keel::Allocator *alloc)
{
    NkResolvedProgram prog;
    NkResolverCtx ctx(prog, opts, alloc);
    keel::String src;
    if (!ctx.readVirtualOrFs(entryPath, src)) {
        ctx.emitError({}, "nk:resolve:module_not_found",
                      keel::format("Cannot open entry file '{}'", entryPath).as_ref());
        return prog;
    }
    prog.entryModuleId = ctx.loadNkFileModule(entryPath, src.as_ref(), true);
    return prog;
}

} // namespace numkit
