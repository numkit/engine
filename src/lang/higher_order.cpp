// src/lang/higher_order.cpp
//
// Engine-coupled higher-order callback builtins (`cellfun`, `arrayfun`, `structfun`)
// along with their pausable VM CallbackBuiltin state machines.

#include <keel/arena.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/types.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include <numkit/value/coercions.hpp>
#include "common/callback_builtin.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "lang/handlefn_helpers.hpp"
#include "lang/lang_internal.hpp"

namespace numkit::lang {

namespace hf = ::numkit::lang::detail::handlefn;

namespace detail {

static Value allocMatrixShape(const Dims &d, ValueType t, keel::Allocator *mr)
{
    if (d.ndim() <= 2)
        return Value::matrix(d.rows(), d.cols(), t, mr);
    keel::usize buf[Dims::kMaxRank];
    const keel::i32 nd = d.ndim();
    for (keel::i32 i = 0; i < nd; ++i)
        buf[i] = d.dim(i);
    return Value::matrixND(buf, nd, t, mr);
}

static Value allocCellShape(const Dims &d, keel::Allocator *mr)
{
    if (d.ndim() <= 2)
        return cells::create(d.rows(), d.cols(), mr);
    keel::usize buf[Dims::kMaxRank];
    const keel::i32 nd = d.ndim();
    for (keel::i32 i = 0; i < nd; ++i)
        buf[i] = d.dim(i);
    return cells::createND(buf, nd, mr);
}

static Value packHigherOrderOutput(const keel::Array<Value> &results, const Dims &outDims,
                                   bool uniform, keel::StringRef fn, keel::Allocator *mr)
{
    const keel::usize n = results.size();
    if (!uniform) {
        Value out = allocCellShape(outDims, mr);
        for (keel::usize k = 0u; k < n; ++k)
            cells::atMut(out, k) = results[k];
        return out;
    }
    if (n == 0u)
        return allocMatrixShape(outDims, ValueType::DOUBLE, mr);
    for (keel::usize k = 0u; k < n; ++k) {
        if (!results[k].isScalar())
            throw Error(keel::format("{}: fn returned a non-scalar; pass 'UniformOutput', false", fn),
                        0, 0, fn, "", keel::format_small<96>("numkit:{}:notScalar", fn));
    }
    if (results[0].isObject())
        return objects::concatN(results.data(), n, outDims, mr);
    if (results[0].isLogical()) {
        Value out = allocMatrixShape(outDims, ValueType::LOGICAL, mr);
        for (keel::usize k = 0u; k < n; ++k)
            out.logicalSpanMut().data()[k] = results[k].toBool() ? 1u : 0u;
        return out;
    }
    if (results[0].isChar()) {
        Value out = allocMatrixShape(outDims, ValueType::CHAR, mr);
        char *od = out.dataMut<char>();
        for (keel::usize k = 0u; k < n; ++k) {
            od[k] = results[k].isChar() && !results[k].isEmpty()
                ? results[k].data<char>()[0]
                : '\0';
        }
        return out;
    }
    if (results[0].isString()) {
        keel::usize shape[Dims::kMaxRank];
        for (keel::i32 d = 0; d < outDims.ndim(); ++d)
            shape[d] = keel::as<keel::usize>(outDims.dim(d));
        Value out = strings::arrayND(shape, outDims.ndim(), mr);
        for (keel::usize k = 0u; k < n; ++k)
            strings::elemSet(out, k, results[k].toString(mr));
        return out;
    }
    bool anyComplex = false;
    bool allSingleOrCxSingle = true;
    for (keel::usize k = 0u; k < n; ++k) {
        if (results[k].isComplex()) {
            anyComplex = true;
            if (results[k].type() != ValueType::COMPLEX_SINGLE)
                allSingleOrCxSingle = false;
        } else if (results[k].type() != ValueType::SINGLE) {
            allSingleOrCxSingle = false;
        }
    }
    if (anyComplex) {
        if (allSingleOrCxSingle) {
            Value out = allocMatrixShape(outDims, ValueType::COMPLEX_SINGLE, mr);
            keel::c32 *od = out.dataMut<keel::c32>();
            for (keel::usize k = 0u; k < n; ++k) {
                od[k] = (results[k].type() == ValueType::COMPLEX_SINGLE)
                            ? results[k].data<keel::c32>()[0]
                            : keel::c32(results[k].data<keel::f32>()[0], keel::f32{0.0});
            }
            return out;
        }
        Value out = allocMatrixShape(outDims, ValueType::COMPLEX, mr);
        keel::c64 *od = out.dataMut<keel::c64>();
        for (keel::usize k = 0u; k < n; ++k)
            od[k] = results[k].isComplex() ? coerce::toComplex(results[k]) : keel::c64(results[k].toScalar(), 0.0);
        return out;
    }
    if (allSingleOrCxSingle) {
        Value out = allocMatrixShape(outDims, ValueType::SINGLE, mr);
        for (keel::usize k = 0u; k < n; ++k)
            out.dataMut<keel::f32>()[k] = results[k].data<keel::f32>()[0];
        return out;
    }
    Value out = allocMatrixShape(outDims, ValueType::DOUBLE, mr);
    for (keel::usize k = 0u; k < n; ++k)
        out.dataMut<keel::f64>()[k] = results[k].toScalar();
    return out;
}

template <typename Apply>
static void runHigherOrderMulti(keel::usize nElem, const Dims &outDims, bool uniform,
                                keel::usize nout, keel::StringRef fn, Apply applyElem,
                                keel::MutArrayRef<Value> outs, keel::Allocator *mr)
{
    keel::Array<keel::Array<Value>> cols(nout);
    for (keel::usize j = 0u; j < nout; ++j)
        cols[j].reserve(nElem);
    keel::Array<Value> rowOut(nout);
    for (keel::usize i = 0u; i < nElem; ++i) {
        applyElem(i, keel::MutArrayRef<Value>(rowOut.data(), nout));
        for (keel::usize j = 0u; j < nout; ++j)
            cols[j].push_back(keel::move(rowOut[j]));
    }
    for (keel::usize j = 0u; j < nout && j < outs.size(); ++j)
        outs[j] = packHigherOrderOutput(cols[j], outDims, uniform, fn, mr);
}

struct CellfunCallbackBuiltin : CallbackBuiltin
{
    keel::Arc<VmContinuation> tryStart(keel::ArrayRef<Value> args, keel::usize nargout,
                                       Value *dest, Engine &eng) override
    {
        if (args.size() < 2u || nargout > 1u)
            return nullptr;
        if (!engineImpl(eng).eval->isUserCodeHandle(args[0]))
            return nullptr;
        if (!args[1].isCell())
            return nullptr;
        if (args.size() > 2u && args[2].isCell())
            return nullptr;
        const hf::HigherOrderOpts opts = hf::parseHigherOrderOpts(args, 2u, "cellfun");
        if (!opts.errorHandler.isUnset())
            return nullptr;
        const bool uniform = opts.uniform;
        auto *mr = eng.allocator();
        Value cellArg = args[1];
        Dims outDims = cellArg.dims();
        auto cont = keel::make_arc<LoopContinuation>();
        cont->handle = args[0];
        cont->n = cellArg.numel();
        cont->dest = dest;
        cont->makeArgs = [cellArg](keel::usize i) -> keel::Array<Value> {
            keel::Array<Value> callArgs;
            callArgs.push_back(cells::at(cellArg, i));
            return callArgs;
        };
        cont->pack = [uniform, outDims, mr](keel::Array<Value> &results) -> Value {
            return packHigherOrderOutput(results, outDims, uniform, "cellfun", mr);
        };
        cont->results.reserve(cont->n);
        return cont;
    }
};

static Value cellfunStringForm(keel::ArrayRef<Value> args, keel::Allocator *mr,
                               const Engine *engine)
{
    const keel::String name = args[0].toString();
    if (args.size() < 2u || !args[1].isCell())
        throw Error(keel::format("cellfun: the '{}' form requires a cell array", name),
                    0, 0, "cellfun", "", "numkit:cellfun:notCell");
    const Value &C = args[1];
    const keel::usize n = C.numel();

    keel::i32 sizeDim = 0;
    keel::String clsName;
    const bool isSize = name.equals_ignore_ascii_case("size");
    const bool isIsclass = name.equals_ignore_ascii_case("isclass");
    const bool isIsempty = name.equals_ignore_ascii_case("isempty");
    const bool isIsreal = name.equals_ignore_ascii_case("isreal");
    const bool isIslogical = name.equals_ignore_ascii_case("islogical");
    const bool isLength = name.equals_ignore_ascii_case("length");
    const bool isNdims = name.equals_ignore_ascii_case("ndims");
    const bool isProdofsize = name.equals_ignore_ascii_case("prodofsize");
    const bool wantLogical = (isIsempty || isIsreal || isIslogical || isIsclass);

    if (isSize) {
        if (args.size() < 3u)
            throw Error("cellfun: the 'size' form needs a dimension: cellfun('size', C, k)",
                        0, 0, "cellfun", "", "numkit:cellfun:badName");
        sizeDim = keel::as<keel::i32>(args[2].toScalar());
        if (sizeDim < 1)
            throw Error("cellfun: 'size' dimension must be a positive integer",
                        0, 0, "cellfun", "", "numkit:cellfun:badName");
    } else if (isIsclass) {
        if (args.size() < 3u || !args[2].isText())
            throw Error("cellfun: the 'isclass' form needs a class name: cellfun('isclass', C, 'cls')",
                        0, 0, "cellfun", "", "numkit:cellfun:badName");
        clsName = args[2].toString();
    } else if (!(isIsempty || isLength || isNdims || isProdofsize || isIsreal || isIslogical)) {
        throw Error(keel::format("cellfun: '{}' is not a recognised function name; "
                                 "pass a function handle (e.g. @{}) instead",
                                 name, name),
                    0, 0, "cellfun", "", "numkit:cellfun:badName");
    }

    const auto &d = C.dims();
    const ValueType outT = wantLogical ? ValueType::LOGICAL : ValueType::DOUBLE;
    Value out = allocMatrixShape(d, outT, mr);
    for (keel::usize i = 0u; i < n; ++i) {
        if (engine && (i & 1023u) == 0u)
            engine->checkCancelled();
        const Value e = cells::at(C, i);
        keel::f64 val = 0.0;
        if (isIsempty) {
            val = (e.isEmpty() || e.numel() == 0u) ? 1.0 : 0.0;
        } else if (isIslogical) {
            val = e.isLogical() ? 1.0 : 0.0;
        } else if (isIsreal) {
            val = e.isComplex() ? 0.0 : 1.0;
        } else if (isNdims) {
            val = keel::as<keel::f64>(e.dims().ndim());
        } else if (isProdofsize) {
            val = keel::as<keel::f64>(e.numel());
        } else if (isLength) {
            if (e.numel() == 0u) {
                val = 0.0;
            } else {
                keel::usize mx = 0u;
                const auto &ed = e.dims();
                for (keel::i32 k = 0; k < ed.ndim(); ++k) {
                    if (ed.dim(k) > mx)
                        mx = ed.dim(k);
                }
                val = keel::as<keel::f64>(mx);
            }
        } else if (isSize) {
            val = keel::as<keel::f64>(e.dims().dim(sizeDim - 1));
        } else if (isIsclass) {
            val = (clsName == hf::classNameOf(e)) ? 1.0 : 0.0;
        }
        if (wantLogical)
            out.logicalSpanMut().data()[i] = (val != 0.0) ? 1u : 0u;
        else
            out.dataMut<keel::f64>()[i] = val;
    }
    return out;
}

void rt_cellfun(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                CallContext &ctx)
{
    if (args.size() < 2u)
        throw Error("cellfun: requires at least 2 arguments (fn, C)",
                    0, 0, "cellfun", "", "numkit:cellfun:nargin");
    auto *mr = ctx.engine->allocator();
    const keel::usize nout = keel::max<keel::usize>(nargout, 1u);

    if (args[0].isText()) {
        if (nout > 1u)
            throw Error("cellfun: too many output arguments", 0, 0, "cellfun", "", "numkit:cellfun:maxlhs");
        outs[0] = cellfunStringForm(args, mr, coreEnginePtr(ctx));
        return;
    }

    keel::usize nCells = 0u;
    while (1u + nCells < args.size() && args[1u + nCells].isCell())
        ++nCells;
    if (nCells == 0u)
        throw Error("cellfun: second argument must be a cell array",
                    0, 0, "cellfun", "", "numkit:cellfun:notCell");
    const hf::HigherOrderOpts opts = hf::parseHigherOrderOpts(args, 1u + nCells, "cellfun");

    const keel::usize n0 = args[1].numel();
    for (keel::usize k = 1u; k < nCells; ++k) {
        if (args[1u + k].numel() != n0)
            throw Error("cellfun: all of the input cell arrays must be the same size",
                        0, 0, "cellfun", "", "numkit:cellfun:size");
    }

    hf::BuiltinFn f = hf::BuiltinFn::Numel;
    const bool isBuiltin = (nCells == 1u && nout == 1u) ? hf::tryParseBuiltinHandle(args[0], f, "cellfun") : false;
    if (opts.uniform && isBuiltin && hf::builtinReturnsString(f))
        throw Error("cellfun: @class output must use UniformOutput=false",
                    0, 0, "cellfun", "", "numkit:cellfun:nonUniform");

    keel::Array<Value> argbuf(nCells);
    auto applyElem = [&](keel::usize i, keel::MutArrayRef<Value> ou) {
        for (keel::usize k = 0u; k < nCells; ++k)
            argbuf[k] = cells::at(args[1u + k], i);
        if (isBuiltin) {
            ou[0] = hf::applyBuiltin(mr, f, argbuf[0], "cellfun");
            return;
        }
        auto r = hf::evalHandleWithErrorHandler(coreEngine(ctx), args[0], opts.errorHandler,
                                                argbuf.as_ref(), i, nout, mr);
        for (keel::usize j = 0u; j < ou.size() && j < r.size(); ++j)
            ou[j] = keel::move(r[j]);
    };
    runHigherOrderMulti(n0, args[1].dims(), opts.uniform, nout, "cellfun", applyElem, outs, mr);
}

struct ArrayfunCallbackBuiltin : CallbackBuiltin
{
    keel::Arc<VmContinuation> tryStart(keel::ArrayRef<Value> args, keel::usize nargout,
                                       Value *dest, Engine &eng) override
    {
        if (args.size() < 2u || nargout > 1u)
            return nullptr;
        if (!engineImpl(eng).eval->isUserCodeHandle(args[0]))
            return nullptr;
        bool uniform = true;
        auto inputs = keel::make_arc<keel::Array<Value>>();
        for (keel::usize k = 1u; k < args.size(); ++k) {
            if (args[k].isText() && k + 1u < args.size()) {
                keel::String key = args[k].toString();
                if (key.equals_ignore_ascii_case("uniformoutput")) {
                    uniform = args[k + 1u].toScalar() != 0.0;
                    ++k;
                    continue;
                }
                if (key.equals_ignore_ascii_case("errorhandler")) {
                    ++k;
                    continue;
                }
            }
            inputs->push_back(args[k]);
        }
        if (inputs->empty())
            return nullptr;
        const keel::usize n = (*inputs)[0].numel();
        for (const auto &p : *inputs) {
            if (p.numel() != n)
                return nullptr;
        }
        auto *mr = eng.allocator();
        Dims outDims = (*inputs)[0].dims();
        auto dblInputs = keel::make_arc<keel::Array<Value>>();
        dblInputs->reserve(inputs->size());
        for (const auto &in : *inputs) {
            if (in.type() == ValueType::DOUBLE) {
                dblInputs->push_back(in);
            } else {
                Value dv = Value::matrix(1u, n, ValueType::DOUBLE, mr);
                coerce::copyAsDouble(in, dv.dataMut<keel::f64>());
                dblInputs->push_back(keel::move(dv));
            }
        }
        auto cont = keel::make_arc<LoopContinuation>();
        cont->handle = args[0];
        cont->n = n;
        cont->dest = dest;
        cont->makeArgs = [dblInputs, mr](keel::usize i) -> keel::Array<Value> {
            keel::Array<Value> callArgs(dblInputs->size());
            for (keel::usize k = 0u; k < dblInputs->size(); ++k)
                callArgs[k] = Value::scalar((*dblInputs)[k].data<keel::f64>()[i], mr);
            return callArgs;
        };
        cont->pack = [uniform, outDims, mr](keel::Array<Value> &results) -> Value {
            return packHigherOrderOutput(results, outDims, uniform, "arrayfun", mr);
        };
        cont->results.reserve(n);
        return cont;
    }
};

void rt_arrayfun(keel::ArrayRef<Value> args, keel::usize nargout,
                 keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.size() < 2u)
        throw numkit::Error("arrayfun requires at least 2 arguments");
    if (!args[0].isFuncHandle())
        throw numkit::Error("arrayfun: first argument must be a function handle");
    const Value &handle = args[0];

    bool uniformOutput = true;
    Value errorHandler;
    keel::Array<const Value *> inputs;
    inputs.reserve(args.size() - 1u);
    for (keel::usize i = 1u; i < args.size(); ++i) {
        if (args[i].isText() && i + 1u < args.size()) {
            keel::String key = args[i].toString();
            if (key.equals_ignore_ascii_case("uniformoutput")) {
                uniformOutput = args[i + 1u].toBool();
                ++i;
                continue;
            }
            if (key.equals_ignore_ascii_case("errorhandler")) {
                errorHandler = args[i + 1u];
                ++i;
                continue;
            }
        }
        inputs.push_back(&args[i]);
    }
    if (inputs.empty())
        throw numkit::Error("arrayfun: at least one input array required");

    const keel::usize n = inputs[0]->numel();
    for (const auto *p : inputs) {
        if (p->numel() != n)
            throw numkit::Error("arrayfun: all input arrays must be the same size");
    }
    auto *mr = ctx.engine->allocator();
    const keel::usize nout = keel::max<keel::usize>(nargout, 1u);

    keel::Array<Value> callArgs(inputs.size());
    auto applyElem = [&](keel::usize i, keel::MutArrayRef<Value> ou) {
        for (keel::usize k = 0u; k < inputs.size(); ++k)
            callArgs[k] = elemAt(*inputs[k], i, mr);
        auto r = hf::evalHandleWithErrorHandler(coreEngine(ctx), handle, errorHandler,
                                                callArgs.as_ref(), i, nout, mr);
        for (keel::usize j = 0u; j < ou.size() && j < r.size(); ++j)
            ou[j] = keel::move(r[j]);
    };
    runHigherOrderMulti(n, inputs[0]->dims(), uniformOutput, nout, "arrayfun", applyElem, outs, mr);
}

Value packStructfunOutput(const keel::Array<Value> &results,
                           keel::ArrayRef<keel::String> ordered,
                           bool uniform, keel::Allocator *mr)
{
    if (uniform) {
        return packHigherOrderOutput(results, Dims(results.size(), 1u), true, "structfun", mr);
    }
    Value out = structs::create(mr);
    for (keel::usize k = 0u; k < ordered.size() && k < results.size(); ++k) {
        structs::fieldMut(out, ordered[k].as_ref()) = results[k];
    }
    return out;
}

struct StructfunCallbackBuiltin : CallbackBuiltin
{
    keel::Arc<VmContinuation> tryStart(keel::ArrayRef<Value> args, keel::usize nargout,
                                       Value *dest, Engine &eng) override
    {
        if (args.size() < 2u || nargout > 1u)
            return nullptr;
        if (!engineImpl(eng).eval->isUserCodeHandle(args[0]))
            return nullptr;
        if (!args[1].isStruct() || structs::isArray(args[1]))
            return nullptr;
        const hf::HigherOrderOpts opts = hf::parseHigherOrderOpts(args, 2u, "structfun");
        if (!opts.errorHandler.isUnset())
            return nullptr;
        const bool uniform = opts.uniform;
        auto *mr = eng.allocator();
        const auto &fields = structs::fields(args[1]);
        const auto ordered = structs::fieldNamesInOrder(args[1]);
        auto orderedArc = keel::make_arc<keel::Array<keel::String>>();
        orderedArc->reserve(ordered.size());
        auto fieldVals = keel::make_arc<keel::Array<Value>>();
        fieldVals->reserve(ordered.size());
        for (keel::usize i = 0u; i < ordered.size(); ++i) {
            orderedArc->push_back(ordered[i].clone());
            const auto *valPtr = fields.get(ordered[i]);
            fieldVals->push_back(valPtr ? *valPtr : Value());
        }
        auto cont = keel::make_arc<LoopContinuation>();
        cont->handle = args[0];
        cont->n = fieldVals->size();
        cont->dest = dest;
        cont->makeArgs = [fieldVals](keel::usize i) -> keel::Array<Value> {
            keel::Array<Value> callArgs;
            callArgs.push_back((*fieldVals)[i]);
            return callArgs;
        };
        cont->pack = [uniform, orderedArc, mr](keel::Array<Value> &results) -> Value {
            return packStructfunOutput(results, orderedArc->as_ref(), uniform, mr);
        };
        cont->results.reserve(cont->n);
        return cont;
    }
};

void rt_structfun(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                  CallContext &ctx)
{
    if (args.size() < 2u)
        throw Error("structfun: requires at least 2 arguments (fn, S)",
                    0, 0, "structfun", "", "numkit:structfun:nargin");
    if (!args[1].isStruct() || structs::isArray(args[1]))
        throw Error("structfun: second argument must be a scalar struct",
                    0, 0, "structfun", "", "numkit:structfun:notStruct");
    const hf::HigherOrderOpts opts = hf::parseHigherOrderOpts(args, 2u, "structfun");
    auto *mr = ctx.engine->allocator();
    const keel::usize nout = keel::max<keel::usize>(nargout, 1u);

    hf::BuiltinFn f = hf::BuiltinFn::Numel;
    const bool isBuiltin = (nout == 1u) ? hf::tryParseBuiltinHandle(args[0], f, "structfun") : false;
    if (opts.uniform && isBuiltin && hf::builtinReturnsString(f))
        throw Error("structfun: @class output must use UniformOutput=false",
                    0, 0, "structfun", "", "numkit:structfun:nonUniform");

    const auto &fields = structs::fields(args[1]);
    const auto ordered = structs::fieldNamesInOrder(args[1], mr);
    const keel::usize n = ordered.size();
    auto applyElem = [&](keel::usize i, keel::MutArrayRef<Value> ou) {
        const auto *valPtr = fields.get(ordered[i]);
        Value arg = valPtr ? *valPtr : Value();
        if (isBuiltin) {
            ou[0] = hf::applyBuiltin(mr, f, arg, "structfun");
            return;
        }
        auto r = hf::evalHandleWithErrorHandler(coreEngine(ctx), args[0], opts.errorHandler,
                                                keel::ArrayRef<Value>(&arg, 1u), i, nout, mr);
        for (keel::usize j = 0u; j < ou.size() && j < r.size(); ++j)
            ou[j] = keel::move(r[j]);
    };
    if (opts.uniform) {
        runHigherOrderMulti(n, Dims(n, 1u), true, nout, "structfun", applyElem, outs, mr);
        return;
    }
    keel::Array<keel::Array<Value>> cols(nout);
    for (keel::usize j = 0u; j < nout; ++j)
        cols[j].reserve(n);
    keel::Array<Value> rowOut(nout);
    for (keel::usize i = 0u; i < n; ++i) {
        applyElem(i, keel::MutArrayRef<Value>(rowOut.data(), nout));
        for (keel::usize j = 0u; j < nout; ++j)
            cols[j].push_back(keel::move(rowOut[j]));
    }
    for (keel::usize j = 0u; j < nout && j < outs.size(); ++j)
        outs[j] = packStructfunOutput(cols[j], ordered.as_ref(), false, mr);
}

} // namespace detail

void registerHigherOrderBuiltins(Engine &engine)
{
    engine.registerFunction("cellfun",   &detail::rt_cellfun);
    engine.registerFunction("arrayfun",  &detail::rt_arrayfun);
    engine.registerFunction("structfun", &detail::rt_structfun);

    auto &funcs = *engineImpl(engine).funcs;
    funcs.registerCallbackBuiltin("cellfun",   keel::make_arc<detail::CellfunCallbackBuiltin>());
    funcs.registerCallbackBuiltin("arrayfun",  keel::make_arc<detail::ArrayfunCallbackBuiltin>());
    funcs.registerCallbackBuiltin("structfun", keel::make_arc<detail::StructfunCallbackBuiltin>());
}

} // namespace numkit::lang
