// runtime/src/function_handles.cpp
//
// Function-handle runtime builtins (str2func / func2str), extracted from
// toolboxes/builtin's Pack 13 into the runtime layer (L2, engine-coupled
// scripting runtime — NOT a math toolbox). They operate the engine: str2func
// parses an anonymous-function source via engine.eval and mints named handles
// through the engine allocator; func2str reads a handle's stored name. Neither
// has a core-free form, hence runtime (cf. feval, which stays in builtin for
// now because its pausable FevalCallbackBuiltin adapter belongs with the
// callback adapters that move to bundle in step F). Behaviour is unchanged;
// only the owning translation unit / layer differs. registerFunctionHandles is
// composed by installRuntimeLibrary (runtime.cpp), which
// bundle/installStandardLibrary calls.
#include <keel/core.h>
#include <keel/ref.h>
#include <keel/string.h>
#include "lang/lang_internal.hpp"
#include <numkit/value/error.hpp>

#include <numkit/engine/engine.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/fn_handle.hpp>


namespace numkit::lang {

namespace {

constexpr keel::StringRef kInlineClassSource = R"NUMKIT_M(

classdef inline
    % inline(expr, arg1, ...) — the legacy anonymous-function constructor.
    % Reference engine semantics (probed R2025b): class(f) == 'inline', formula(f)
    % and char(f) return the expression source, f(x) evaluates. Callable
    % via the subsref overload.
    properties
        expr
        args
        fh
    end
    methods
        function obj = inline(exprstr, varargin)
            if ~ischar(exprstr)
                error('inline: expression must be a char vector');
            end
            obj.expr = exprstr;
            obj.args = varargin;
            if isempty(varargin)
                toks = regexp(exprstr, '[0-9.]*[A-Za-z][A-Za-z0-9_]*', 'match');
                vname = 'x';
                for m = 1:numel(toks)
                    tk = toks{m};
                    if tk(1) <= '9'
                        continue;
                    end
                    if ~isempty(strfind(exprstr, [tk '(']))
                        continue;
                    end
                    if strcmp(tk, 'pi') || strcmp(tk, 'i') || strcmp(tk, 'j') || strcmp(tk, 'inf') || strcmp(tk, 'Inf') || strcmp(tk, 'nan') || strcmp(tk, 'NaN') || strcmp(tk, 'eps')
                        continue;
                    end
                    vname = tk;
                    break;
                end
                obj.args = {vname};
                obj.fh = str2func(['@(' vname ') ' exprstr]);
            else
                args = '';
                for k = 1:numel(varargin)
                    args = [args ',' varargin{k}];
                end
                obj.fh = str2func(['@(' args(2:end) ') ' exprstr]);
            end
        end
        function r = subsref(obj, s)
            if strcmp(s(1).type, '()')
                r = obj.fh(s(1).subs{:});
            else
                r = builtin('subsref', obj, s);
            end
        end
        function s = char(obj)
            s = obj.expr;
        end
        function s = formula(obj)
            s = obj.expr;
        end
        function disp(obj)
            fprintf(['     Inline function:' char(10) '     %s(%s)' char(10)], ...
                    strjoin(obj.args, ','), obj.expr);
        end
    end
end

)NUMKIT_M";

// str2func('name') — create a function handle by name or anonymous source.
void rt_str2func(keel::ArrayRef<Value> args, keel::usize /*nargout*/,
                 keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.empty())
        throw numkit::Error("str2func requires 1 argument");
    if (!args[0].isText())
        throw numkit::Error("str2func: argument must be a string");
    keel::String s = args[0].toString();
    // str2func accepts three forms:
    //   'sin'        -> named handle
    //   '@sin'       -> named handle (strip '@')
    //   '@(x) x+1'   -> anonymous function (parse)
    if (!s.empty() && s[0] == '@') {
        keel::usize j = 1;
        while (j < s.size() && (s[j] == ' ' || s[j] == '\t'))
            ++j;
        if (j >= s.size())
            throw numkit::Error("str2func: function name must not be empty",
                                0, 0, "str2func", "", "numkit:str2func:emptyName");
        if (s[j] == '(') {
            outs[0] = coreEngine(ctx).eval(s.as_ref(), true);
        } else {
            outs[0] = fn_handle::create(s.substr(j), ctx.engine->allocator());
        }
    } else {
        if (s.empty())
            throw numkit::Error("str2func: function name must not be empty",
                                0, 0, "str2func", "", "numkit:str2func:emptyName");
        outs[0] = fn_handle::create(s.as_ref(), ctx.engine->allocator());
    }
}

// func2str(@fn) — recover a function handle's text.
void rt_func2str(keel::ArrayRef<Value> args, keel::usize /*nargout*/,
                  keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.empty())
        throw numkit::Error("func2str requires 1 argument");
    const Value *h = &args[0];
    if (!h->isFuncHandle())
        throw numkit::Error("func2str: argument must be a function handle");
    const keel::StringRef name = fn_handle::nameRef(*h);
    const keel::StringRef src = fn_handle::sourceRef(*h);
    const bool isAnon = name.starts_with("__anon_");
    if (!src.empty()) {
        outs[0] = Value::fromString(src, ctx.engine->allocator());
    } else if (isAnon) {
        keel::String text;
        text.reserve(1 + name.size());
        text.push_back('@');
        text.append(name);
        outs[0] = Value::fromString(text.as_ref(), ctx.engine->allocator());
    } else {
        outs[0] = Value::fromString(name, ctx.engine->allocator());
    }
}

} // namespace

void registerFunctionHandles(Engine &engine)
{
    engine.registerFunction("str2func", &rt_str2func);
    engine.registerFunction("func2str", &rt_func2str);
    engine.registerBuiltinClassSource(kInlineClassSource);
}

} // namespace numkit::lang
