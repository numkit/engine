// src/common/debug_hook.cpp
//
// DebugCallFrame::variables() and BreakpointManager shared by VM, SessionContext,
// lang builtins, and src/debug/.
#include <keel/core.h>
#include <keel/array.h>
#include "common/bytecode.hpp"
#include "common/debug_hook.hpp"
#include "common/environment.hpp"

namespace numkit {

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
    return addBreakpoint(line, keel::StringRef{});
}

keel::i32 BreakpointManager::addBreakpoint(keel::u16 line, keel::StringRef condition)
{
    keel::i32 id = nextId_++;
    breakpoints_.push_back({id, line, true, keel::String::from(condition)});
    indexDirty_ = true;
    return id;
}

keel::String BreakpointManager::conditionForLine(keel::u16 line) const
{
    if (breakpoints_.empty())
        return {};
    if (indexDirty_)
        rebuildIndex();
    const keel::usize *idx = lineIndex_.get(line);
    if (!idx)
        return {};
    return breakpoints_[*idx].condition.clone();
}

void BreakpointManager::removeBreakpoint(keel::i32 id)
{
    for (keel::usize i = breakpoints_.size(); i-- > 0;) {
        if (breakpoints_[i].id == id)
            breakpoints_.remove_at(i);
    }
    indexDirty_ = true;
}

void BreakpointManager::enableBreakpoint(keel::i32 id, bool enabled)
{
    for (auto &bp : breakpoints_) {
        if (bp.id == id) {
            bp.enabled = enabled;
            indexDirty_ = true;
            return;
        }
    }
}

void BreakpointManager::clearAll()
{
    breakpoints_.clear();
    lineIndex_.clear();
    indexDirty_ = false;
}

bool BreakpointManager::shouldBreak(keel::u16 line) const
{
    if (breakpoints_.empty())
        return false;
    if (indexDirty_)
        rebuildIndex();
    return lineIndex_.contains(line);
}

void BreakpointManager::rebuildIndex() const
{
    lineIndex_.clear();
    for (keel::usize i = 0; i < breakpoints_.size(); ++i)
        if (breakpoints_[i].enabled)
            lineIndex_.put(breakpoints_[i].line, i);
    indexDirty_ = false;
}

} // namespace numkit
