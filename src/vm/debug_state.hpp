// src/vm/debug_state.hpp
//
// Encapsulated VM debug/error-pause state (`dbstop if error`).
#pragma once

#include <keel/core.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/value/error.hpp>

namespace numkit {

struct VmDebugState
{
    bool stopOnError = false;
    bool atErrorPause = false;
    keel::UniquePtr<Error> pausedError;
    keel::String errorPauseMsg;

    void clearPause() noexcept
    {
        atErrorPause = false;
        pausedError.reset();
        errorPauseMsg.clear();
    }

    void enterErrorPause(Error err, keel::StringRef msg)
    {
        errorPauseMsg.assign(msg);
        pausedError = keel::make_unique<Error>(keel::move(err));
        atErrorPause = true;
    }

    keel::UniquePtr<Error> takePausedError() noexcept
    {
        atErrorPause = false;
        errorPauseMsg.clear();
        return keel::move(pausedError);
    }
};

} // namespace numkit
