// src/lang/lang_library.cpp
//
// Master installer for the pure language runtime (numkit::lang).

#include "lang/lang.hpp"
#include "lang/lang_internal.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/sys/plugin.hpp>

namespace numkit {

namespace {

void registerCoreHelpTopics(Engine &engine)
{
    static constexpr sys::HelpItem kLangItems[] = {
        {"eval",        "eval(expression)",       "Evaluate expression string in current workspace"},
        {"evalin",      "evalin(ws, expression)", "Evaluate expression in 'base' or 'caller'"},
        {"feval",       "feval(fn, ...)",         "Evaluate function handle or name"},
        {"who",         "who / who -file f",      "List variables in workspace or MAT-file"},
        {"whos",        "whos / whos -file f",    "List variables with size, bytes, and class"},
        {"clear",       "clear / clearvars",      "Remove items from workspace"},
        {"exist",       "exist(name, kind)",      "Check existence of variable, function, or file"},
        {"format",      "format(style)",          "Control numeric and spacing display format"},
        {"dbstop",      "dbstop at line",         "Set debugger breakpoint or error trap"},
        {"dbclear",     "dbclear all / at line",  "Remove debugger breakpoints"},
        {"dbstatus",    "dbstatus",               "List active debugger breakpoints"},
        {"help",        "help(topic)",            "Display help for topic or function"},
    };
    static constexpr sys::HelpItem kOpsItems[] = {
        {"plus",        "A + B",                  "Element-wise addition"},
        {"minus",       "A - B",                  "Element-wise subtraction"},
        {"mtimes",      "A * B",                  "Matrix multiplication"},
        {"mrdivide",    "A / B",                  "Matrix right division"},
        {"mldivide",    "A \\ B",                 "Matrix left division / linear solve"},
        {"colon",       "j:k / j:i:k",            "Vector and subscript range generation"},
    };
    static constexpr sys::HelpItem kDatatypesItems[] = {
        {"struct",      "struct(field, val, ...)", "Construct scalar or array structure"},
        {"cell",        "cell(m, n)",             "Construct cell array"},
        {"dictionary",  "dictionary(keys, vals)", "Key-value mapping container"},
        {"isa",         "isa(obj, className)",    "Determine whether input matches type or class"},
        {"class",       "class(obj)",             "Return type/class name of value"},
        {"fieldnames",  "fieldnames(S)",          "List field or property names"},
    };

    engine.registerHelpTopic("lang", "Programming Language & Debugging", false, kLangItems);
    engine.registerHelpTopic("ops", "Operators and Elementary Syntax", false, kOpsItems);
    engine.registerHelpTopic("datatypes", "Core Data Types & Containers", false, kDatatypesItems);
}

} // namespace

void installLanguageRuntime(Engine &engine)
{
    lang::registerContainerBuiltins(engine);

    lang::registerEvalFamily(engine);
    lang::registerWorkspaceRuntime(engine);
    lang::registerWorkspaceInspectRuntime(engine);
    lang::registerFunctionHandles(engine);
    lang::registerHigherOrderBuiltins(engine);
    lang::registerReflectionRuntime(engine);
    lang::registerDiagnosticsRuntime(engine);
    lang::registerEnvAndProcessRuntime(engine);
    lang::registerSearchPathBuiltins(engine);
    lang::registerSessionTimerBuiltins(engine);
    lang::registerDebugBuiltins(engine);
    lang::registerHelpBuiltins(engine);
    lang::registerArgumentsRuntime(engine);
    lang::registerOopBuiltins(engine);

    registerCoreHelpTopics(engine);
}

namespace lang {

void install(Engine &engine)
{
    installLanguageRuntime(engine);
}

} // namespace lang

} // namespace numkit
