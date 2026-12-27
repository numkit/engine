// src/common/debug_hook.hpp
//
// Narrow VM/session debugger SPI, call-frame descriptor, and breakpoint manager.
// Concrete DebugController + DebugObserver implementations live in src/debug/.
#pragma once

#include <keel/array.h>
#include <keel/atomic.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/hash_map.h>
#include <keel/string.h>
#include <keel/sync.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

class Environment;

// Language-neutral code-unit interface for debug frame & breakpoint handling.
struct IDebugCodeUnit
{
    virtual ~IDebugCodeUnit() = default;
    virtual keel::StringRef debugOriginFs() const noexcept { return "native"; }
    virtual const keel::String *debugSourceCode() const noexcept { return nullptr; }
    virtual void collectDebugExecLines(keel::Array<keel::u16> &out) const { keel::discard(out); }
    virtual bool canSnapDebugBreakpoint(keel::u16 bpLine, keel::u16 targetLine, keel::u16 minExec) const noexcept
    {
        keel::discard(bpLine);
        keel::discard(targetLine);
        keel::discard(minExec);
        return false;
    }
    virtual void collectDebugFrameVars(const Value *registers,
                                       keel::Array<keel::Pair<keel::String, const Value *>> &out) const
    {
        keel::discard(registers);
        keel::discard(out);
    }
};

keel::String canonicalizeDebugFileKey(keel::StringRef raw);

class DebugPathResolver
{
public:
    virtual ~DebugPathResolver() = default;
    virtual keel::u64 resolutionEpoch() const noexcept = 0;
    virtual bool resolveBreakpointFile(keel::StringRef rawFile,
                                       keel::String &outFsName,
                                       keel::String &outCanonicalPath) const = 0;
    virtual bool sameResolvedFile(keel::StringRef fsName,
                                  keel::StringRef pathA,
                                  keel::StringRef pathB) const noexcept = 0;
};

struct DebugCallFrame
{
    keel::String file;
    keel::String functionName;
    keel::u16 line = 0;
    keel::u16 col = 0;

    const IDebugCodeUnit *chunk = nullptr;
    const Value *registers = nullptr;
    Environment *env = nullptr;

    struct VarEntry
    {
        keel::String name;
        const Value *value;
    };
    keel::Array<VarEntry> variables() const;

    DebugCallFrame clone(keel::Allocator *alloc = nullptr) const
    {
        DebugCallFrame cp;
        cp.file = file.clone(alloc);
        cp.functionName = functionName.clone(alloc);
        cp.line = line;
        cp.col = col;
        cp.chunk = chunk;
        cp.registers = registers;
        cp.env = env;
        return cp;
    }

    StackFrame toPublicFrame(keel::Allocator *alloc = nullptr) const
    {
        StackFrame sf;
        sf.file = file.clone(alloc);
        sf.functionName = functionName.clone(alloc);
        sf.line = line;
        sf.col = col;
        return sf;
    }
};

class BreakpointManager
{
public:
    struct Breakpoint
    {
        keel::i32 id = 0;
        keel::u16 line = 0;
        bool enabled = true;
        keel::String condition;
        keel::String file;
        keel::String fileKey;
        bool fromIde = false;
        mutable keel::String resolvedFs;
        mutable keel::String resolvedPath;
        mutable keel::String resolvedKey;
        mutable keel::u64 resolvedEpoch = 0u;

        Breakpoint clone(keel::Allocator *alloc = nullptr) const
        {
            return Breakpoint{
                id,
                line,
                enabled,
                condition.clone(alloc),
                file.clone(alloc),
                fileKey.clone(alloc),
                fromIde,
                resolvedFs.clone(alloc),
                resolvedPath.clone(alloc),
                resolvedKey.clone(alloc),
                resolvedEpoch,
            };
        }
    };

    struct FileSpec
    {
        keel::StringRef file;
        keel::u16 line = 0;
        keel::StringRef condition;
    };

    struct ResolvedLine
    {
        keel::u16 execLine = 0;
        keel::i32 bpId = 0;
    };

    keel::i32 addBreakpoint(keel::u16 line);
    keel::i32 addBreakpoint(keel::u16 line, keel::StringRef condition);
    keel::i32 addBreakpointInFile(keel::StringRef file, keel::u16 line,
                                  keel::StringRef condition = {});
    void replaceIdeBreakpoints(keel::ArrayRef<FileSpec> specs);
    void removeBreakpoint(keel::i32 id);
    keel::usize removeBreakpointsMatching(keel::StringRef file, keel::u16 line);
    void enableBreakpoint(keel::i32 id, bool enabled);
    void clearAll();
    bool hasAnyEnabled() const;
    bool hasAnyFileScopedEnabled() const;
    keel::u64 revision() const noexcept { return revision_.load(keel::MemoryOrder::Acquire); }
    keel::Array<Breakpoint> snapshotBreakpoints(keel::Allocator *alloc = nullptr) const;
    bool shouldBreak(keel::u16 line) const;
    keel::String conditionForId(keel::i32 id) const;
    keel::String conditionForLine(keel::u16 line) const;
    void resolveForChunk(const IDebugCodeUnit *chunk, keel::StringRef frameFile,
                         keel::StringRef rootFile, bool isRootFrame,
                         keel::Array<ResolvedLine> &out,
                         keel::StringRef frameFs = {},
                         const DebugPathResolver *resolver = nullptr) const;

private:
    mutable keel::Mutex mutex_;
    keel::Array<Breakpoint> breakpoints_;
    keel::i32 nextId_ = 1;
    keel::Atomic<keel::u64> revision_{1u};
    mutable keel::HashMap<keel::u16, keel::usize> lineIndex_;
    mutable bool indexDirty_ = true;
    void rebuildIndexLocked() const;
};

class DebugHook
{
public:
    virtual ~DebugHook() = default;

    virtual void reset(DebugAction initialAction = DebugAction::StepInto) = 0;
    virtual bool checkLine(keel::u16 line, keel::u16 col, keel::i32 callDepth) = 0;

    virtual void pushFrame(DebugCallFrame frame) = 0;
    virtual void popFrame() = 0;

    virtual keel::Array<DebugCallFrame> &callStack() noexcept = 0;
    virtual const keel::Array<DebugCallFrame> &callStack() const noexcept = 0;
    virtual DebugCallFrame *currentFrame() noexcept = 0;

    virtual void setResumeAction(DebugAction action, keel::i32 callDepth) = 0;
    virtual void setLastLine(keel::u16 line) noexcept = 0;

    virtual bool isPaused() const noexcept = 0;
    virtual void setPaused(bool paused) noexcept = 0;
    virtual void requestAction(DebugAction action) noexcept = 0;
    virtual bool hasRequestedAction() const noexcept = 0;
    virtual DebugAction takeRequestedAction() noexcept = 0;
};

class DebugStopException : public keel::Exception
{
public:
    DebugStopException()
        : keel::Exception("Execution stopped by debugger", keel::Error{keel::ErrorCode::Unknown, 0})
    {}
};

} // namespace numkit
