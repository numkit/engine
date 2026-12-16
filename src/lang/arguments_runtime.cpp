// src/lang/arguments_runtime.cpp
// Runtime argument validation, coercion, and mustBe* validators for `arguments` blocks.
#include <keel/arena.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/string.h>
#include "lang/lang_internal.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/argcheck.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/tensor_ops.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include <numkit/value/coercions.hpp>

namespace numkit::lang {
namespace {

bool isNumericOrLogicalClassName(keel::StringRef cls) noexcept
{
    return cls == "double" || cls == "single"
        || cls == "int8" || cls == "uint8"
        || cls == "int16" || cls == "uint16"
        || cls == "int32" || cls == "uint32"
        || cls == "int64" || cls == "uint64"
        || cls == "logical";
}

keel::String asciiLowerStr(keel::StringRef s, keel::Allocator *alloc)
{
    keel::String out(alloc);
    out.reserve(s.size());
    for (char ch : s) {
        if (ch >= 'A' && ch <= 'Z')
            out.push_back(keel::as<char>(ch + ('a' - 'A')));
        else
            out.push_back(ch);
    }
    return out;
}

Value coerceToClass(const Value &val, keel::StringRef cls, Engine &eng)
{
    if (cls.empty())
        return val;
    keel::Allocator *mr = eng.allocator();

    keel::StringRef actualCls = val.isObject()
                                    ? objects::classNameRef(val)
                                    : keel::StringRef(mtypeName(val.type()));
    if (actualCls == cls)
        return val;

    if (val.isObject()) {
        const BuiltinClass *desc = eng.findClass(objects::classNameRef(val));
        if (desc) {
            for (const auto &s : desc->superclasses)
                if (s == cls)
                    return val;
            if (cls == "handle" && desc->isHandle)
                return val;
        }
    }

    if (isNumericOrLogicalClassName(cls)) {
        if (!val.isNumeric() && !val.isLogical()) {
            throw Error(keel::format("Invalid argument: unable to convert '{}' to '{}'.",
                                     actualCls, cls).c_str(),
                        0, 0, "arguments", "", "numkit:validation:UnableToConvert");
        }
        auto res = eng.callFunctionHandleMulti(fn_handle::create(cls, mr),
                                               keel::ArrayRef<Value>(&val, 1), 1);
        return res.empty() ? val : res[0];
    }

    if (cls == "string" || cls == "char") {
        if (!val.isText() && !val.isCell()) {
            throw Error(keel::format("Invalid argument: unable to convert '{}' to '{}'.",
                                     actualCls, cls).c_str(),
                        0, 0, "arguments", "", "numkit:validation:UnableToConvert");
        }
        auto res = eng.callFunctionHandleMulti(fn_handle::create(cls, mr),
                                               keel::ArrayRef<Value>(&val, 1), 1);
        return res.empty() ? val : res[0];
    }

    throw Error(keel::format("Invalid argument: expected '{}', got '{}'.",
                             cls, actualCls).c_str(),
                0, 0, "arguments", "", "numkit:validation:IncompatibleClass");
}

Value checkAndReshapeSize(const Value &val, const Value &dimsCell,
                          keel::StringRef label, keel::Allocator *mr)
{
    if (dimsCell.isEmpty())
        return val;
    const keel::usize nSpec = dimsCell.numel();
    const Dims &d = val.dims();

    auto isColonSpec = [](const Value &v) -> bool {
        return v.isText() && v.asStringRef() == ":";
    };
    auto readFixedDim = [](const Value &v) -> keel::usize {
        const keel::f64 fv = v.toScalar();
        if (!keel::is_finite(fv) || fv < 0.0 || keel::floor(fv) != fv)
            throw Error("Invalid dimension constraint in arguments block.");
        return keel::as<keel::usize>(fv);
    };

    // Row/column vector orientation reshaping: `(1,:)` or `(:,1)` accepts any
    // 2-D vector (including empty 0x0/0x1/1x0) and reshapes it to match.
    if (nSpec == 2u) {
        const bool c0 = isColonSpec(cells::at(dimsCell, 0u));
        const bool c1 = isColonSpec(cells::at(dimsCell, 1u));
        if (!c0 && c1 && readFixedDim(cells::at(dimsCell, 0u)) == 1u) {
            if (d.ndims() > 2 || (d.rows() > 1u && d.cols() > 1u)) {
                throw Error(keel::format("Invalid size for argument '{}': expected (1,:), got {}x{}.",
                                         label, d.rows(), d.cols()).c_str(),
                            0, 0, "arguments", "", "numkit:validation:IncompatibleSize");
            }
            if (d.rows() == 1u && d.ndims() == 2)
                return val;
            return reshape2D(val, 1u, d.numel(), mr);
        }
        if (c0 && !c1 && readFixedDim(cells::at(dimsCell, 1u)) == 1u) {
            if (d.ndims() > 2 || (d.rows() > 1u && d.cols() > 1u)) {
                throw Error(keel::format("Invalid size for argument '{}': expected (:,1), got {}x{}.",
                                         label, d.rows(), d.cols()).c_str(),
                            0, 0, "arguments", "", "numkit:validation:IncompatibleSize");
            }
            if (d.cols() == 1u && d.ndims() == 2)
                return val;
            return reshape2D(val, d.numel(), 1u, mr);
        }
    }

    const keel::usize actualNd = keel::as<keel::usize>(d.ndims());
    const keel::usize maxNd = (actualNd > nSpec) ? actualNd : nSpec;
    for (keel::usize k = 0u; k < maxNd; ++k) {
        const keel::usize actualDim = (k < actualNd) ? d.dim(keel::as<keel::i32>(k)) : 1u;
        if (k < nSpec) {
            const Value &spec = cells::at(dimsCell, k);
            if (isColonSpec(spec))
                continue;
            const keel::usize expDim = readFixedDim(spec);
            if (actualDim != expDim) {
                throw Error(keel::format("Invalid size for argument '{}': dimension {} expected {}, got {}.",
                                         label, k + 1u, expDim, actualDim).c_str(),
                            0, 0, "arguments", "", "numkit:validation:IncompatibleSize");
            }
        } else if (actualDim != 1u) {
            throw Error(keel::format("Invalid size for argument '{}': too many dimensions.",
                                     label).c_str(),
                        0, 0, "arguments", "", "numkit:validation:IncompatibleSize");
        }
    }
    return val;
}

Value validateSingleArg(const Value &rawVal, keel::StringRef clsName,
                        const Value &dimsCell, const Value &valsCell,
                        keel::StringRef label, Engine &eng)
{
    Value out = coerceToClass(rawVal, clsName, eng);
    out = checkAndReshapeSize(out, dimsCell, label, eng.allocator());
    for (keel::usize i = 0u; i < valsCell.numel(); ++i) {
        const Value &fn = cells::at(valsCell, i);
        if (fn.isFuncHandle())
            keel::discard(eng.callFunctionHandleMulti(fn, keel::ArrayRef<Value>(&out, 1), 0));
    }
    return out;
}

void rt_cell_pack(keel::ArrayRef<Value> args, keel::usize,
                  keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    keel::Allocator *mr = ctx.engine->allocator();
    if (args.empty()) {
        outs[0] = cells::create(0u, 0u, mr);
        return;
    }
    Value c = cells::create(1u, args.size(), mr);
    for (keel::usize i = 0u; i < args.size(); ++i)
        cells::atMut(c, i) = args[i];
    outs[0] = keel::move(c);
}

void rt_cell_at(keel::ArrayRef<Value> args, keel::usize,
                keel::MutArrayRef<Value> outs, CallContext &)
{
    const keel::usize idx = keel::as<keel::usize>(args[1].toScalar());
    outs[0] = cells::at(args[0], idx - 1u);
}

void rt_arg_required(keel::ArrayRef<Value> args, keel::usize,
                     keel::MutArrayRef<Value>, CallContext &)
{
    keel::StringRef name = args.size() >= 1u ? args[0].asStringRef() : keel::StringRef("arg");
    throw Error(keel::format("Not enough input arguments: missing required argument '{}'.",
                             name).c_str(),
                0, 0, "arguments", "", "numkit:minrhs");
}

void rt_validate_arg(keel::ArrayRef<Value> args, keel::usize,
                     keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    // (val, className, dimsCell, validatorsCell, label)
    outs[0] = validateSingleArg(args[0], args[1].asStringRef(),
                                args[2], args[3], args[4].asStringRef(),
                                coreEngine(ctx));
}

void rt_apply_repeating_args(keel::ArrayRef<Value> args, keel::usize,
                             keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    // (rawExtraCell, schemasCell) -> 1 x numRep cell, each element is a cell of validated values
    Engine &eng = coreEngine(ctx);
    keel::Allocator *mr = eng.allocator();
    const Value &extra = args[0];
    const Value &schemas = args[1];
    const keel::usize nRep = schemas.numel();
    const keel::usize nRaw = extra.numel();
    if (nRep == 0u) {
        outs[0] = cells::create(0u, 0u, mr);
        return;
    }
    if (nRaw % nRep != 0u) {
        throw Error("Repeating arguments must be supplied in complete groups.",
                    0, 0, "arguments", "", "numkit:validation:RepeatingGroupIncomplete");
    }
    const keel::usize groups = nRaw / nRep;
    Value res = cells::create(1u, nRep, mr);
    for (keel::usize r = 0u; r < nRep; ++r) {
        cells::atMut(res, r) = (groups == 0u) ? cells::create(0u, 0u, mr)
                                       : cells::create(1u, groups, mr);
    }
    for (keel::usize g = 0u; g < groups; ++g) {
        for (keel::usize r = 0u; r < nRep; ++r) {
            const Value &sch = cells::at(schemas, r);
            const Value &rawVal = cells::at(extra, g * nRep + r);
            Value v = validateSingleArg(rawVal, cells::at(sch, 1u).asStringRef(),
                                        cells::at(sch, 2u), cells::at(sch, 3u),
                                        cells::at(sch, 0u).asStringRef(), eng);
            cells::atMut(cells::atMut(res, r), g) = keel::move(v);
        }
    }
    outs[0] = keel::move(res);
}

void rt_apply_nv_args(keel::ArrayRef<Value> args, keel::usize,
                      keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    // (rawExtraCell, fieldSchemasCell) -> struct
    Engine &eng = coreEngine(ctx);
    keel::Allocator *mr = eng.allocator();
    const Value &extra = args[0];
    const Value &schemas = args[1];

    Value s = structs::create(mr);
    keel::HashMap<keel::String, keel::usize> lowerIndex(mr);

    for (keel::usize i = 0u; i < schemas.numel(); ++i) {
        const Value &sch = cells::at(schemas, i);
        // [fieldName, className, dimsCell, validatorsCell, defVal, hasDef]
        const keel::StringRef fname = cells::at(sch, 0u).asStringRef();
        lowerIndex.put(asciiLowerStr(fname, mr), i);
        if (cells::at(sch, 5u).toBool()) {
            Value v = validateSingleArg(cells::at(sch, 4u), cells::at(sch, 1u).asStringRef(),
                                        cells::at(sch, 2u), cells::at(sch, 3u),
                                        fname, eng);
            structs::fieldMut(s, fname) = keel::move(v);
        }
    }

    auto applyPair = [&](keel::StringRef key, const Value &val) {
        const keel::String lower = asciiLowerStr(key, mr);
        const keel::usize *idxPtr = lowerIndex.get(lower);
        if (!idxPtr) {
            throw Error(keel::format("Invalid argument name '{}'.", key).c_str(),
                        0, 0, "arguments", "", "numkit:arguments:UnknownParameter");
        }
        const Value &sch = cells::at(schemas, *idxPtr);
        const keel::StringRef canonical = cells::at(sch, 0u).asStringRef();
        Value v = validateSingleArg(val, cells::at(sch, 1u).asStringRef(),
                                    cells::at(sch, 2u), cells::at(sch, 3u),
                                    canonical, eng);
        structs::fieldMut(s, canonical) = keel::move(v);
    };

    const keel::usize nRaw = extra.numel();
    if (nRaw == 1u && cells::at(extra, 0u).isStruct()) {
        const Value &inSt = cells::at(extra, 0u);
        for (auto entry : structs::fields(inSt))
            applyPair(entry.key, entry.value);
    } else {
        if (nRaw % 2u != 0u) {
            throw Error("Name-value arguments must come in pairs.",
                        0, 0, "arguments", "", "numkit:arguments:InvalidNameValue");
        }
        for (keel::usize i = 0u; i < nRaw; i += 2u) {
            const Value &keyVal = cells::at(extra, i);
            if (!keyVal.isText()) {
                throw Error("Parameter name must be a string or char vector.",
                            0, 0, "arguments", "", "numkit:arguments:InvalidNameValue");
            }
            applyPair(keyVal.toString(mr), cells::at(extra, i + 1u));
        }
    }

    outs[0] = keel::move(s);
}

void rt_mustBeNumeric(keel::ArrayRef<Value> args, keel::usize nargout,
                      keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBeNumeric");
    if (args.empty() || !args[0].isNumeric())
        throw Error("Value must be numeric.", 0, 0, "mustBeNumeric", "",
                    "numkit:validators:mustBeNumeric");
}

void rt_mustBePositive(keel::ArrayRef<Value> args, keel::usize nargout,
                       keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBePositive");
    if (args.empty() || (!args[0].isNumeric() && !args[0].isLogical()))
        throw Error("Value must be numeric.", 0, 0, "mustBePositive", "",
                    "numkit:validators:mustBeNumeric");
    keel::ArenaTemp scratch = keel::get_scratch(nullptr);
    const auto av = coerce::viewDouble(args[0], scratch);
    for (keel::f64 v : av) {
        if (!(v > 0.0))
            throw Error("Value must be positive.", 0, 0, "mustBePositive", "",
                        "numkit:validators:mustBePositive");
    }
}

void rt_mustBeNonnegative(keel::ArrayRef<Value> args, keel::usize nargout,
                          keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBeNonnegative");
    if (args.empty() || (!args[0].isNumeric() && !args[0].isLogical()))
        throw Error("Value must be numeric.", 0, 0, "mustBeNonnegative", "",
                    "numkit:validators:mustBeNumeric");
    keel::ArenaTemp scratch = keel::get_scratch(nullptr);
    const auto av = coerce::viewDouble(args[0], scratch);
    for (keel::f64 v : av) {
        if (!(v >= 0.0))
            throw Error("Value must be nonnegative.", 0, 0, "mustBeNonnegative", "",
                        "numkit:validators:mustBeNonnegative");
    }
}

void rt_mustBeReal(keel::ArrayRef<Value> args, keel::usize nargout,
                   keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBeReal");
    if (!args.empty() && args[0].isComplex())
        throw Error("Value must be real.", 0, 0, "mustBeReal", "",
                    "numkit:validators:mustBeReal");
}

void rt_mustBeFinite(keel::ArrayRef<Value> args, keel::usize nargout,
                     keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBeFinite");
    if (args.empty())
        return;
    keel::ArenaTemp scratch = keel::get_scratch(nullptr);
    const auto av = coerce::viewDouble(args[0], scratch);
    for (keel::f64 v : av) {
        if (!keel::is_finite(v))
            throw Error("Value must be finite.", 0, 0, "mustBeFinite", "",
                        "numkit:validators:mustBeFinite");
    }
}

void rt_mustBeInteger(keel::ArrayRef<Value> args, keel::usize nargout,
                      keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBeInteger");
    if (args.empty() || (!args[0].isNumeric() && !args[0].isLogical()))
        throw Error("Value must be integer-valued.", 0, 0, "mustBeInteger", "",
                    "numkit:validators:mustBeInteger");
    keel::ArenaTemp scratch = keel::get_scratch(nullptr);
    const auto av = coerce::viewDouble(args[0], scratch);
    for (keel::f64 v : av) {
        if (!keel::is_finite(v) || keel::floor(v) != v)
            throw Error("Value must be finite integer values.", 0, 0, "mustBeInteger", "",
                        "numkit:validators:mustBeInteger");
    }
}

void rt_mustBeNonempty(keel::ArrayRef<Value> args, keel::usize nargout,
                       keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBeNonempty");
    if (args.empty() || args[0].isEmpty())
        throw Error("Value must not be empty.", 0, 0, "mustBeNonempty", "",
                    "numkit:validators:mustBeNonempty");
}

void rt_mustBeScalarOrEmpty(keel::ArrayRef<Value> args, keel::usize nargout,
                            keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBeScalarOrEmpty");
    if (!args.empty() && !args[0].isEmpty() && args[0].numel() != 1u)
        throw Error("Value must be scalar or empty.", 0, 0, "mustBeScalarOrEmpty", "",
                    "numkit:validators:mustBeScalarOrEmpty");
}

void rt_mustBeText(keel::ArrayRef<Value> args, keel::usize nargout,
                   keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBeText");
    if (args.empty() || (!args[0].isText() && !args[0].isCell()))
        throw Error("Value must be text.", 0, 0, "mustBeText", "",
                    "numkit:validators:mustBeText");
}

void rt_mustBeTextScalar(keel::ArrayRef<Value> args, keel::usize nargout,
                         keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBeTextScalar");
    if (args.empty())
        throw Error("Value must be a text scalar.", 0, 0, "mustBeTextScalar", "",
                    "numkit:validators:mustBeTextScalar");
    const Value &v = args[0];
    const bool ok = (v.isString() && v.isScalar() && !strings::isMissing(v, 0u))
                 || (v.isChar() && (v.dims().ndims() == 2 && (v.dims().rows() == 1u || v.isEmpty())));
    if (!ok)
        throw Error("Value must be a text scalar.", 0, 0, "mustBeTextScalar", "",
                    "numkit:validators:mustBeTextScalar");
}

void rt_mustBeMember(keel::ArrayRef<Value> args, keel::usize nargout,
                     keel::MutArrayRef<Value>, CallContext &)
{
    argcheck::checkNargout(nargout, 0u, "mustBeMember");
    argcheck::checkNargin(args.size(), 2u, 2u, "mustBeMember");
    const Value &val = args[0];
    const Value &set = args[1];

    if (val.isText()) {
        keel::ArenaTemp scratch = keel::get_scratch(nullptr);
        keel::Array<keel::StringRef> allowed(scratch.allocator());
        if (set.isCell()) {
            allowed.reserve(set.numel());
            for (keel::usize i = 0u; i < set.numel(); ++i) {
                const Value &el = cells::at(set, i);
                if (el.isText() && !(el.isString() && strings::isMissing(el, 0u)))
                    allowed.push_back(el.asStringRef());
            }
        } else if (set.isString()) {
            allowed.reserve(set.numel());
            for (keel::usize i = 0u; i < set.numel(); ++i) {
                if (!strings::isMissing(set, i))
                    allowed.push_back(strings::elemRef(set, i));
            }
        } else if (set.isChar()) {
            allowed.push_back(set.asStringRef());
        } else {
            throw Error("Value must be a member of the specified set.", 0, 0, "mustBeMember", "",
                        "numkit:validators:mustBeMember");
        }

        auto inAllowed = [&](keel::StringRef s) -> bool {
            for (keel::StringRef a : allowed) {
                if (s == a)
                    return true;
            }
            return false;
        };
        if (val.isChar()) {
            if (!inAllowed(val.asStringRef()))
                throw Error("Value must be a member of the specified set.", 0, 0, "mustBeMember", "",
                            "numkit:validators:mustBeMember");
            return;
        }
        for (keel::usize i = 0u; i < val.numel(); ++i) {
            if (strings::isMissing(val, i) || !inAllowed(strings::elemRef(val, i)))
                throw Error("Value must be a member of the specified set.", 0, 0, "mustBeMember", "",
                            "numkit:validators:mustBeMember");
        }
        return;
    }

    if ((val.isNumeric() || val.isLogical()) && (set.isNumeric() || set.isLogical())) {
        keel::ArenaTemp scratch = keel::get_scratch(nullptr);
        const auto vv = coerce::viewDouble(val, scratch);
        const auto sv = coerce::viewDouble(set, scratch);
        for (keel::f64 x : vv) {
            bool hit = false;
            for (keel::f64 y : sv) {
                if (x == y) {
                    hit = true;
                    break;
                }
            }
            if (!hit)
                throw Error("Value must be a member of the specified set.", 0, 0, "mustBeMember", "",
                            "numkit:validators:mustBeMember");
        }
        return;
    }

    throw Error("Value must be a member of the specified set.", 0, 0, "mustBeMember", "",
                "numkit:validators:mustBeMember");
}

} // namespace

void registerArgumentsRuntime(Engine &engine)
{
    engine.registerFunction("__nk_cell_pack",           &rt_cell_pack);
    engine.registerFunction("__nk_cell_at",             &rt_cell_at);
    engine.registerFunction("__nk_arg_required",        &rt_arg_required);
    engine.registerFunction("__nk_validate_arg",        &rt_validate_arg);
    engine.registerFunction("__nk_apply_repeating_args", &rt_apply_repeating_args);
    engine.registerFunction("__nk_apply_nv_args",       &rt_apply_nv_args);

    engine.registerFunction("mustBeNumeric",            &rt_mustBeNumeric);
    engine.registerFunction("mustBePositive",           &rt_mustBePositive);
    engine.registerFunction("mustBeNonnegative",        &rt_mustBeNonnegative);
    engine.registerFunction("mustBeReal",               &rt_mustBeReal);
    engine.registerFunction("mustBeFinite",             &rt_mustBeFinite);
    engine.registerFunction("mustBeInteger",            &rt_mustBeInteger);
    engine.registerFunction("mustBeNonempty",           &rt_mustBeNonempty);
    engine.registerFunction("mustBeScalarOrEmpty",      &rt_mustBeScalarOrEmpty);
    engine.registerFunction("mustBeText",               &rt_mustBeText);
    engine.registerFunction("mustBeTextScalar",         &rt_mustBeTextScalar);
    engine.registerFunction("mustBeMember",             &rt_mustBeMember);
}

} // namespace numkit::lang
