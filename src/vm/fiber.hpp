// src/vm/fiber.hpp
//
// First-class VM execution fiber (`VmFiber`) and active/parked fiber stack (`FiberStack`).
// Each re-entrant invocation (`eval`, `run`, `callReentrant`, debug console eval)
// runs on its own heap-pinned `VmFiber`, eliminating register snapshot copies on pause.
#pragma once

#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "common/bytecode.hpp"
#include "common/debug_hook.hpp"
#include "common/callback_builtin.hpp"
#include "common/environment.hpp"
#include "vm/call_cache.hpp"
#include "vm/internal.hpp"
#include "vm/vm_host.hpp"
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

struct CallFrame
{
    keel::Arc<BytecodeChunk> chunkOwner;
    const BytecodeChunk *chunk = nullptr;
    const Instruction *ip = nullptr;
    Value *R = nullptr;
    keel::usize regBase = 0;
    keel::u32 nregs = 0;
    keel::usize forStackBase = 0;
    keel::usize tryStackBase = 0;
    keel::u16 destReg = 0;
    bool isMultiReturn = false;
    keel::u16 outBase = 0;
    keel::u16 nout = 0;
    keel::usize nargin = 0;
    keel::usize nargout = 1;
    keel::String ownerClass;
    bool isCtor = false;
    bool isScriptFrame = false;
    bool packCsl = false;
    bool returnScriptAns = false;
    bool hasLocalScriptScope = false;

    keel::HashMap<keel::String, Value> *dynVars = nullptr;
    keel::UniquePtr<keel::HashMap<keel::String, Value>> ownedDynVars;
    Environment *scriptScope = nullptr;
    keel::UniquePtr<Environment> env;
    keel::Array<keel::String> callerArgNames;
    keel::usize originDepth = 0;
    keel::String scriptFile;
    keel::Arc<VmContinuation> cont;
};

struct TryHandler
{
    const Instruction *catchIp = nullptr;
    keel::u16 exReg = 0;
    keel::usize forStackSize = 0;
    keel::usize frameIndex = 0;
};

struct LvalDetach
{
    enum class Kind : keel::u8 { Field, Cell };
    keel::usize containerRegAbs = 0;
    keel::usize valRegAbs = 0;
    Kind kind = Kind::Field;
    keel::String fieldName;
    keel::usize cellLinearIdx = 0;
};

struct VmFiber
{
    static constexpr keel::usize kInitialRegStackSize = 256u * 50u;

    struct OnStackSentry
    {
        VmFiber &fib;
        bool prev;
        explicit OnStackSentry(VmFiber &f) noexcept : fib(f), prev(f.onCppStack) { f.onCppStack = true; }
        ~OnStackSentry() noexcept { fib.onCppStack = prev; }
        OnStackSentry(const OnStackSentry &) = delete;
        OnStackSentry &operator=(const OnStackSentry &) = delete;
    };

    VmFiber() { regStack.resize(kInitialRegStackSize); }

    keel::Array<Value> regStack;
    keel::usize regStackTop = 0;
    keel::Array<CallFrame> frames;
    keel::Array<ForState> forStack;
    keel::Array<TryHandler> tryStack;
    keel::Array<LvalDetach> lvalDetaches;
    keel::Array<Value> returnBuf;
    Value lastResult;
    ChunkCallCache chunkCache;
    bool isReentrantEval = false;
    bool onCppStack = false;
    bool explicitScriptReturn = false;
    bool pendingInlineEvalReturn = false;

    void reset()
    {
        frames.clear();
        forStack.clear();
        tryStack.clear();
        lvalDetaches.clear();
        returnBuf.clear();
        lastResult = Value();
        regStackTop = 0;
        chunkCache.clear();
        isReentrantEval = false;
        onCppStack = false;
        explicitScriptReturn = false;
        pendingInlineEvalReturn = false;
    }

    Value *topRegs() noexcept
    {
        return frames.empty() ? nullptr : frames.back().R;
    }

    void ensureRegCapacity(keel::usize needed, DebugHook *dbgCtl)
    {
        if (needed <= regStack.size())
            return;
        keel::usize newCap = keel::max(regStack.size(), kInitialRegStackSize);
        while (newCap < needed)
            newCap *= 2u;
        regStack.resize(newCap);
        for (auto &f : frames)
            f.R = regStack.data() + f.regBase;
        if (dbgCtl) {
            auto &stack = dbgCtl->callStack();
            const keel::usize n = keel::min(stack.size(), frames.size());
            for (keel::usize i = 0; i < n; ++i)
                stack[i].registers = frames[i].R;
        }
    }

    void writeRegAtOffset(keel::usize regOffset, Value val, DebugHook *dbgCtl)
    {
        ensureRegCapacity(regOffset + 1u, dbgCtl);
        regStack[regOffset] = keel::move(val);
    }

    void rollbackLvalDetaches()
    {
        while (!lvalDetaches.empty()) {
            LvalDetach d = keel::move(lvalDetaches.back());
            lvalDetaches.pop_back();
            if (d.containerRegAbs < regStack.size() && d.valRegAbs < regStack.size()) {
                Value &cont = regStack[d.containerRegAbs];
                Value &val = regStack[d.valRegAbs];
                if (d.kind == LvalDetach::Kind::Field) {
                    if (cont.isStruct() && !structs::isArray(cont))
                        structs::fieldMut(cont, d.fieldName) = keel::move(val);
                } else {
                    if (cont.isCell() && d.cellLinearIdx < cont.numel())
                        cells::atMut(cont, d.cellLinearIdx) = keel::move(val);
                }
            }
        }
    }
};

class FiberStack
{
public:
    VmFiber *current() noexcept { return active_.empty() ? nullptr : active_.back().get(); }
    const VmFiber *current() const noexcept { return active_.empty() ? nullptr : active_.back().get(); }
    bool empty() const noexcept { return active_.empty(); }
    bool hasActiveFrames() const noexcept { return !active_.empty() && !active_.back()->frames.empty(); }
    bool hasParked() const noexcept { return !parked_.empty(); }

    VmFiber &pushFiber(bool reentrantEval)
    {
        keel::UniquePtr<VmFiber> fib;
        if (!pool_.empty()) {
            fib = keel::move(pool_.back());
            pool_.pop_back();
            fib->reset();
        } else {
            fib = keel::make_unique<VmFiber>();
        }
        fib->isReentrantEval = reentrantEval;
        active_.push_back(keel::move(fib));
        return *active_.back();
    }

    void popFiber(VmHost &host)
    {
        if (active_.empty())
            return;
        keel::UniquePtr<VmFiber> fib = keel::move(active_.back());
        active_.pop_back();
        for (keel::usize i = fib->frames.size(); i-- > 0u;) {
            if (fib->frames[i].hasLocalScriptScope)
                host.endScriptScope();
        }
        if (!fib->frames.empty())
            host.truncateScriptOrigins(fib->frames.front().originDepth);
        fib->reset();
        if (pool_.size() < 4u)
            pool_.push_back(keel::move(fib));
    }

    keel::UniquePtr<VmFiber> parkCurrent()
    {
        if (active_.empty())
            return {};
        keel::UniquePtr<VmFiber> fib = keel::move(active_.back());
        active_.pop_back();
        parked_.push_back(fib.get());
        return fib;
    }

    void unpark(keel::UniquePtr<VmFiber> fib, VmHost &host)
    {
        if (!fib)
            return;
        for (keel::usize i = parked_.size(); i-- > 0;) {
            if (parked_[i] == fib.get()) {
                parked_.remove_at(i);
                break;
            }
        }
        while (!active_.empty() && !active_.back()->onCppStack)
            popFiber(host);
        active_.push_back(keel::move(fib));
    }

    const keel::Array<keel::UniquePtr<VmFiber>> &active() const noexcept { return active_; }
    const keel::Array<VmFiber *> &parked() const noexcept { return parked_; }

    template <typename Fn>
    void forEachFiberTopDown(Fn &&fn)
    {
        for (keel::usize i = active_.size(); i-- > 0;) {
            if (active_[i])
                fn(*active_[i], i == active_.size() - 1u && parked_.empty());
        }
        for (keel::usize i = parked_.size(); i-- > 0;) {
            if (parked_[i])
                fn(*parked_[i], false);
        }
    }

    template <typename Fn>
    void forEachFiberTopDown(Fn &&fn) const
    {
        for (keel::usize i = active_.size(); i-- > 0;) {
            if (active_[i])
                fn(static_cast<const VmFiber &>(*active_[i]),
                   i == active_.size() - 1u && parked_.empty());
        }
        for (keel::usize i = parked_.size(); i-- > 0;) {
            if (parked_[i])
                fn(static_cast<const VmFiber &>(*parked_[i]), false);
        }
    }

private:
    keel::Array<keel::UniquePtr<VmFiber>> active_;
    keel::Array<VmFiber *> parked_;
    keel::Array<keel::UniquePtr<VmFiber>> pool_;
};

} // namespace numkit
