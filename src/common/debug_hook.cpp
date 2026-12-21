// src/common/debug_hook.cpp
//
// DebugCallFrame::variables() and BreakpointManager shared by VM, SessionContext,
// lang builtins, and src/debug/.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/fs.h>
#include "common/bytecode.hpp"
#include "common/debug_hook.hpp"
#include "common/environment.hpp"

namespace numkit {

namespace {

keel::StringRef debugFileBasenameStem(keel::StringRef key) noexcept
{
    keel::usize slash = key.rfind('/');
    keel::StringRef base = (slash == keel::kInvalidIndex) ? key : key.substr(slash + 1);
    if (base.size() >= 2 && base[base.size() - 2] == '.'
        && (base[base.size() - 1] == 'm' || base[base.size() - 1] == 'M')) {
        base.remove_suffix(2);
    }
    return base;
}

bool breakpointMatchesFile(const BreakpointManager::Breakpoint &bp,
                           keel::StringRef frameFs, keel::StringRef frameFile,
                           keel::StringRef frameKey, keel::StringRef rootKey,
                           bool isRootFrame,
                           const DebugPathResolver *resolver) noexcept
{
    if (bp.fileKey.empty())
        return frameKey.empty() || isRootFrame || (!rootKey.empty() && frameKey == rootKey);
    if (frameKey.empty())
        return false;
    const keel::StringRef effKey = !bp.resolvedKey.empty()
                                       ? bp.resolvedKey.as_ref()
                                       : bp.fileKey.as_ref();
    if (effKey == frameKey)
        return true;
    if (bp.resolvedKey.empty() && bp.fileKey.find('/') == keel::kInvalidIndex)
        return debugFileBasenameStem(bp.fileKey.as_ref()) == debugFileBasenameStem(frameKey);
    if (resolver != nullptr && !bp.resolvedPath.empty() && !frameFile.empty()
        && (bp.resolvedFs.empty() || frameFs.empty() || bp.resolvedFs == frameFs)
        && debugFileBasenameStem(effKey) == debugFileBasenameStem(frameKey)) {
        const keel::StringRef effFs = frameFs.empty() ? bp.resolvedFs.as_ref() : frameFs;
        return resolver->sameResolvedFile(effFs, bp.resolvedPath.as_ref(), frameFile);
    }
    return false;
}

bool isFunctionHeaderStart(keel::StringRef trimmed) noexcept
{
    if (!trimmed.starts_with("function"))
        return false;
    if (trimmed.size() == 8u)
        return false;
    const char next = trimmed[8u];
    return next == ' ' || next == '\t' || next == '[' || next == '(';
}

bool lineEndsWithEllipsis(keel::StringRef trimmed) noexcept
{
    keel::StringRef s = trimmed;
    const keel::usize pct = s.find('%');
    if (pct != keel::kInvalidIndex)
        s = s.substr(0u, pct).trim_right();
    return s.ends_with("...");
}

bool canSnapToExecLine(const BytecodeChunk *chunk, keel::u16 bpLine,
                       keel::u16 targetLine, keel::u16 minExec) noexcept
{
    if (!chunk || chunk->isAnonymous || bpLine == 0 || bpLine >= targetLine)
        return false;
    const bool isScriptChunk = (chunk->name == "<script>");
    const bool allowFuncHeader = (!isScriptChunk && bpLine < minExec);
    if (!chunk->sourceCode || chunk->sourceCode->empty()) {
        return allowFuncHeader && chunk->name.find('>') == keel::kInvalidIndex
               && chunk->parentFuncName.empty();
    }

    const keel::StringRef src = chunk->sourceCode->as_ref();
    keel::u32 curLine = keel::max<keel::u32>(1u, chunk->sourceBaseLine);
    keel::usize pos = 0u;
    bool seenFuncHeader = false;
    bool inHeaderContinuation = false;

    while (pos <= src.size() && curLine < targetLine) {
        keel::usize nl = src.find('\n', pos);
        const keel::usize end = (nl == keel::kInvalidIndex) ? src.size() : nl;
        if (curLine >= bpLine) {
            keel::StringRef line = src.substr(pos, end - pos);
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1u);
            const keel::StringRef trimmed = line.trim();
            if (!trimmed.empty() && trimmed[0u] != '%') {
                if (!allowFuncHeader)
                    return false;
                if (inHeaderContinuation) {
                    inHeaderContinuation = lineEndsWithEllipsis(trimmed);
                } else if (!seenFuncHeader && isFunctionHeaderStart(trimmed)) {
                    seenFuncHeader = true;
                    inHeaderContinuation = lineEndsWithEllipsis(trimmed);
                } else {
                    return false;
                }
            }
        }
        if (nl == keel::kInvalidIndex)
            break;
        pos = nl + 1u;
        ++curLine;
    }
    return true;
}

} // namespace

keel::String canonicalizeDebugFileKey(keel::StringRef raw)
{
    keel::StringRef trimmed = raw.trim();
    if (trimmed.empty())
        return {};

    const bool isUnc = trimmed.size() >= 2u
                       && (trimmed[0] == '/' || trimmed[0] == '\\')
                       && (trimmed[1] == '/' || trimmed[1] == '\\')
                       && (trimmed.size() == 2u || (trimmed[2] != '/' && trimmed[2] != '\\'));

    keel::String normStorage;
    keel::StringRef src = trimmed;
    if (trimmed.find('/') != keel::kInvalidIndex || trimmed.find('\\') != keel::kInvalidIndex) {
        normStorage = keel::path_normalize(trimmed);
        if (!normStorage.empty() && normStorage != ".")
            src = normStorage.as_ref();
    }

    keel::String out;
    out.reserve(src.size() + (isUnc ? 2u : 0u));
    bool prevSlash = false;
    if (isUnc) {
        out.append("//");
        prevSlash = true;
    }
    for (keel::usize i = 0; i < src.size(); ++i) {
        char c = src[i];
        if (c == '\\')
            c = '/';
        if (c == '/') {
            if (!isUnc && i == 1 && src.size() >= 2 && (src[0] == '/' || src[0] == '\\')) {
                out.push_back('/');
                prevSlash = true;
                continue;
            }
            if (prevSlash)
                continue;
            prevSlash = true;
            out.push_back('/');
        } else {
            prevSlash = false;
#ifdef _WIN32
            if (c >= 'A' && c <= 'Z')
                c = keel::as<char>(c - 'A' + 'a');
#endif
            out.push_back(c);
        }
    }
    while (out.size() > (isUnc ? 2u : 1u) && out.back() == '/')
        out.pop_back();
    return out;
}

keel::Array<DebugCallFrame::VarEntry> DebugCallFrame::variables() const
{
    keel::Array<VarEntry> result;

    if (env) {
        for (auto &name : env->localNames()) {
            auto *val = env->getLocal(name);
            if (val && !val->isUnset() && !val->isDeleted())
                result.push_back({keel::move(name), val});
        }
    } else if (chunk && registers) {
        for (const auto &[name, reg] : chunk->varMap) {
            if (reg < chunk->numRegisters) {
                const Value &val = registers[reg];
                if (!val.isUnset() && !val.isDeleted())
                    result.push_back({name.clone(), &val});
            }
        }
    }

    return result;
}

keel::i32 BreakpointManager::addBreakpoint(keel::u16 line)
{
    return addBreakpointInFile({}, line, {});
}

keel::i32 BreakpointManager::addBreakpoint(keel::u16 line, keel::StringRef condition)
{
    return addBreakpointInFile({}, line, condition);
}

keel::i32 BreakpointManager::addBreakpointInFile(keel::StringRef file, keel::u16 line,
                                                 keel::StringRef condition)
{
    keel::LockGuard<keel::Mutex> lock(mutex_);
    keel::i32 id = nextId_++;
    keel::String fileKey = canonicalizeDebugFileKey(file);
    breakpoints_.push_back(Breakpoint{
        id,
        line,
        true,
        keel::String::from(condition),
        keel::String::from(file.trim()),
        keel::move(fileKey),
        false,
        {},
        {},
        {},
        0u,
    });
    indexDirty_ = true;
    revision_.fetch_add(1u, keel::MemoryOrder::Release);
    return id;
}

void BreakpointManager::replaceIdeBreakpoints(keel::ArrayRef<FileSpec> specs)
{
    keel::LockGuard<keel::Mutex> lock(mutex_);
    for (keel::usize i = breakpoints_.size(); i-- > 0;) {
        if (breakpoints_[i].fromIde)
            breakpoints_.remove_at(i);
    }
    for (const auto &spec : specs) {
        if (spec.line == 0)
            continue;
        keel::i32 id = nextId_++;
        breakpoints_.push_back(Breakpoint{
            id,
            spec.line,
            true,
            keel::String::from(spec.condition),
            keel::String::from(spec.file.trim()),
            canonicalizeDebugFileKey(spec.file),
            true,
            {},
            {},
            {},
            0u,
        });
    }
    indexDirty_ = true;
    revision_.fetch_add(1u, keel::MemoryOrder::Release);
}

keel::String BreakpointManager::conditionForId(keel::i32 id) const
{
    if (id <= 0)
        return {};
    keel::LockGuard<keel::Mutex> lock(mutex_);
    for (const auto &bp : breakpoints_) {
        if (bp.id == id && bp.enabled)
            return bp.condition.clone();
    }
    return {};
}

keel::String BreakpointManager::conditionForLine(keel::u16 line) const
{
    keel::LockGuard<keel::Mutex> lock(mutex_);
    if (breakpoints_.empty())
        return {};
    if (indexDirty_)
        rebuildIndexLocked();
    const keel::usize *idx = lineIndex_.get(line);
    if (!idx)
        return {};
    return breakpoints_[*idx].condition.clone();
}

void BreakpointManager::removeBreakpoint(keel::i32 id)
{
    keel::LockGuard<keel::Mutex> lock(mutex_);
    bool changed = false;
    for (keel::usize i = breakpoints_.size(); i-- > 0;) {
        if (breakpoints_[i].id == id) {
            breakpoints_.remove_at(i);
            changed = true;
        }
    }
    if (changed) {
        indexDirty_ = true;
        revision_.fetch_add(1u, keel::MemoryOrder::Release);
    }
}

keel::usize BreakpointManager::removeBreakpointsMatching(keel::StringRef file, keel::u16 line)
{
    const keel::String filterKey = canonicalizeDebugFileKey(file);
    keel::LockGuard<keel::Mutex> lock(mutex_);
    keel::usize removed = 0;
    for (keel::usize i = breakpoints_.size(); i-- > 0;) {
        const auto &bp = breakpoints_[i];
        if (bp.line != line)
            continue;
        const keel::StringRef effKey = !bp.resolvedKey.empty()
                                           ? bp.resolvedKey.as_ref()
                                           : bp.fileKey.as_ref();
        bool match = false;
        if (filterKey.empty()) {
            match = true;
        } else if (bp.fileKey == filterKey || (!bp.resolvedKey.empty() && bp.resolvedKey == filterKey)) {
            match = true;
        } else if (filterKey.find('/') == keel::kInvalidIndex && !effKey.empty()) {
            match = debugFileBasenameStem(filterKey.as_ref())
                    == debugFileBasenameStem(effKey);
        } else if (bp.fileKey.find('/') == keel::kInvalidIndex && !bp.fileKey.empty()) {
            match = debugFileBasenameStem(bp.fileKey.as_ref())
                    == debugFileBasenameStem(filterKey.as_ref());
        }
        if (match) {
            breakpoints_.remove_at(i);
            ++removed;
        }
    }
    if (removed > 0) {
        indexDirty_ = true;
        revision_.fetch_add(1u, keel::MemoryOrder::Release);
    }
    return removed;
}

void BreakpointManager::enableBreakpoint(keel::i32 id, bool enabled)
{
    keel::LockGuard<keel::Mutex> lock(mutex_);
    for (auto &bp : breakpoints_) {
        if (bp.id == id) {
            bp.enabled = enabled;
            indexDirty_ = true;
            revision_.fetch_add(1u, keel::MemoryOrder::Release);
            return;
        }
    }
}

void BreakpointManager::clearAll()
{
    keel::LockGuard<keel::Mutex> lock(mutex_);
    breakpoints_.clear();
    lineIndex_.clear();
    indexDirty_ = false;
    revision_.fetch_add(1u, keel::MemoryOrder::Release);
}

bool BreakpointManager::hasAnyEnabled() const
{
    keel::LockGuard<keel::Mutex> lock(mutex_);
    for (const auto &bp : breakpoints_) {
        if (bp.enabled)
            return true;
    }
    return false;
}

bool BreakpointManager::hasAnyFileScopedEnabled() const
{
    keel::LockGuard<keel::Mutex> lock(mutex_);
    for (const auto &bp : breakpoints_) {
        if (bp.enabled && !bp.fileKey.empty())
            return true;
    }
    return false;
}

keel::Array<BreakpointManager::Breakpoint>
BreakpointManager::snapshotBreakpoints(keel::Allocator *alloc) const
{
    keel::LockGuard<keel::Mutex> lock(mutex_);
    keel::Array<Breakpoint> out(alloc);
    out.reserve(breakpoints_.size());
    for (const auto &bp : breakpoints_)
        out.push_back(bp.clone(alloc));
    return out;
}

bool BreakpointManager::shouldBreak(keel::u16 line) const
{
    keel::LockGuard<keel::Mutex> lock(mutex_);
    if (breakpoints_.empty())
        return false;
    if (indexDirty_)
        rebuildIndexLocked();
    return lineIndex_.contains(line);
}

void BreakpointManager::resolveForChunk(const BytecodeChunk *chunk, keel::StringRef frameFile,
                                        keel::StringRef rootFile, bool isRootFrame,
                                        keel::Array<ResolvedLine> &out,
                                        keel::StringRef frameFs,
                                        const DebugPathResolver *resolver) const
{
    out.clear();
    const keel::String frameKey = canonicalizeDebugFileKey(frameFile);
    const keel::String rootKey = canonicalizeDebugFileKey(rootFile);
    const keel::u64 rEpoch = resolver ? keel::max<keel::u64>(1u, resolver->resolutionEpoch()) : 0u;

    keel::Array<keel::u16> execLines;
    if (chunk && !chunk->sourceMap.empty()) {
        execLines.reserve(chunk->sourceMap.size());
        for (const auto &loc : chunk->sourceMap) {
            if (loc.line >= 1 && loc.line <= 65535)
                execLines.push_back(keel::as<keel::u16>(loc.line));
        }
        if (!execLines.empty()) {
            keel::sort(execLines.begin(), execLines.end());
            keel::usize writeIdx = 1;
            for (keel::usize i = 1; i < execLines.size(); ++i) {
                if (execLines[i] != execLines[writeIdx - 1])
                    execLines[writeIdx++] = execLines[i];
            }
            while (execLines.size() > writeIdx)
                execLines.pop_back();
        }
    }

    keel::LockGuard<keel::Mutex> lock(mutex_);
    for (const auto &bp : breakpoints_) {
        if (!bp.enabled || bp.line == 0)
            continue;
        if (resolver != nullptr && !bp.file.empty() && bp.resolvedEpoch != rEpoch) {
            bp.resolvedFs.clear();
            bp.resolvedPath.clear();
            bp.resolvedKey.clear();
            if (resolver->resolveBreakpointFile(bp.file.as_ref(), bp.resolvedFs, bp.resolvedPath)
                && !bp.resolvedPath.empty()) {
                bp.resolvedKey = canonicalizeDebugFileKey(bp.resolvedPath.as_ref());
            }
            bp.resolvedEpoch = rEpoch;
        }
        if (!breakpointMatchesFile(bp, frameFs, frameFile,
                                   frameKey.as_ref(), rootKey.as_ref(),
                                   isRootFrame, resolver))
            continue;

        keel::u16 targetLine = 0;
        if (execLines.empty()) {
            targetLine = bp.line;
        } else {
            const keel::u16 minExec = execLines.front();
            const keel::u16 maxExec = execLines.back();
            if (bp.line > maxExec)
                continue;
            for (keel::u16 el : execLines) {
                if (el >= bp.line) {
                    targetLine = el;
                    break;
                }
            }
            if (targetLine > bp.line
                && !canSnapToExecLine(chunk, bp.line, targetLine, minExec))
                continue;
        }

        if (targetLine == 0)
            continue;
        bool duplicate = false;
        for (const auto &existing : out) {
            if (existing.execLine == targetLine) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            out.push_back(ResolvedLine{targetLine, bp.id});
    }
}

void BreakpointManager::rebuildIndexLocked() const
{
    lineIndex_.clear();
    for (keel::usize i = 0; i < breakpoints_.size(); ++i)
        if (breakpoints_[i].enabled)
            lineIndex_.put(breakpoints_[i].line, i);
    indexDirty_ = false;
}

} // namespace numkit
