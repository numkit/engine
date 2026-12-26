#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>
#include <keel/math.h>

namespace numkit {
namespace {

bool dimsEqual(keel::ArrayRef<NkShapeDim> a, keel::ArrayRef<NkShapeDim> b) noexcept
{
    if (a.size() != b.size()) return false;
    for (keel::usize i = 0; i < a.size(); ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

bool typesStructurallyEqual(const NkSemType &a, const NkSemType &b) noexcept
{
    if (a.kind != b.kind) return false;
    if (a.elemType != b.elemType || a.valType != b.valType) return false;
    if (a.isDynamicFn != b.isDynamicFn || a.isDynamicRef != b.isDynamicRef) return false;
    if (a.moduleId != b.moduleId || a.defIdx != b.defIdx) return false;
    if (a.paramIdx != b.paramIdx || a.isDimParam != b.isDimParam) return false;
    if (a.handleTag.as_ref() != b.handleTag.as_ref()) return false;
    if (!dimsEqual(a.dims.as_ref(), b.dims.as_ref())) return false;
    if (a.typeArgs.size() != b.typeArgs.size()) return false;
    for (keel::usize i = 0; i < a.typeArgs.size(); ++i) {
        if (a.typeArgs[i] != b.typeArgs[i]) return false;
    }
    if (a.fnParams.size() != b.fnParams.size()) return false;
    for (keel::usize i = 0; i < a.fnParams.size(); ++i) {
        if (a.fnParams[i].type != b.fnParams[i].type
            || a.fnParams[i].hasDefault != b.fnParams[i].hasDefault
            || a.fnParams[i].name.as_ref() != b.fnParams[i].name.as_ref())
            return false;
    }
    if (a.returnTypes.size() != b.returnTypes.size()) return false;
    for (keel::usize i = 0; i < a.returnTypes.size(); ++i) {
        if (a.returnTypes[i] != b.returnTypes[i]) return false;
    }
    return true;
}

keel::u64 hashDim(keel::u64 h, const NkShapeDim &d) noexcept
{
    h = keel::hash_combine(h, keel::as<keel::u64>(d.kind));
    h = keel::hash_combine(h, keel::as<keel::u64>(d.fixedVal));
    return keel::hash_combine(h, keel::as<keel::u64>(d.paramIdx));
}

bool isFiniteF32(keel::f64 v) noexcept
{
    if (!keel::is_finite(v)) return false;
    const keel::f32 fv = keel::as<keel::f32>(v);
    return keel::is_finite(keel::as<keel::f64>(fv));
}

} // namespace

NkTypePool::NkTypePool()
{
    const NkSemTypeKind fixed[] = {
        NkSemTypeKind::Invalid, NkSemTypeKind::Void, NkSemTypeKind::Never,
        NkSemTypeKind::Any, NkSemTypeKind::NoneType, NkSemTypeKind::Bool, NkSemTypeKind::Str,
        NkSemTypeKind::I8, NkSemTypeKind::I16, NkSemTypeKind::I32, NkSemTypeKind::I64,
        NkSemTypeKind::U8, NkSemTypeKind::U16, NkSemTypeKind::U32, NkSemTypeKind::U64,
        NkSemTypeKind::F32, NkSemTypeKind::F64, NkSemTypeKind::C32, NkSemTypeKind::C64,
        NkSemTypeKind::ErrorStruct,
    };
    types_.reserve(64u);
    for (NkSemTypeKind k : fixed) {
        NkSemType t;
        t.kind = k;
        types_.push_back(keel::move(t));
    }
}

NkTypeId NkTypePool::intern(NkSemType &&ty, keel::u64 h)
{
    if (auto *bucket = internBuckets_.get(h)) {
        for (NkTypeId id : *bucket) {
            if (typesStructurallyEqual(types_[id], ty))
                return id;
        }
        const NkTypeId id = keel::as<NkTypeId>(types_.size());
        types_.push_back(keel::move(ty));
        bucket->push_back(id);
        return id;
    }
    const NkTypeId id = keel::as<NkTypeId>(types_.size());
    types_.push_back(keel::move(ty));
    keel::SmallArray<NkTypeId, 2> bucket;
    bucket.push_back(id);
    internBuckets_.put(h, keel::move(bucket));
    return id;
}

NkTypeId NkTypePool::makeMat(NkTypeId elem, keel::ArrayRef<NkShapeDim> dims)
{
    NkSemType t;
    t.kind = NkSemTypeKind::Mat;
    t.elemType = elem;
    keel::u64 h = keel::hash_combine(keel::as<keel::u64>(t.kind), elem);
    for (const auto &d : dims) {
        t.dims.push_back(d);
        h = hashDim(h, d);
    }
    return intern(keel::move(t), h);
}

NkTypeId NkTypePool::makeList(NkTypeId elem)
{
    NkSemType t; t.kind = NkSemTypeKind::List; t.elemType = elem;
    return intern(keel::move(t), keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::List), elem));
}

NkTypeId NkTypePool::makeDict(NkTypeId key, NkTypeId val)
{
    NkSemType t; t.kind = NkSemTypeKind::Dict; t.elemType = key; t.valType = val;
    keel::u64 h = keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::Dict), key);
    return intern(keel::move(t), keel::hash_combine(h, val));
}

NkTypeId NkTypePool::makeRange(NkTypeId elem)
{
    NkSemType t; t.kind = NkSemTypeKind::Range; t.elemType = elem;
    return intern(keel::move(t), keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::Range), elem));
}

NkTypeId NkTypePool::makeIter(NkTypeId elem)
{
    NkSemType t; t.kind = NkSemTypeKind::Iter; t.elemType = elem;
    return intern(keel::move(t), keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::Iter), elem));
}

NkTypeId NkTypePool::makeOpt(NkTypeId inner)
{
    NkSemType t; t.kind = NkSemTypeKind::Opt; t.elemType = inner;
    return intern(keel::move(t), keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::Opt), inner));
}

NkTypeId NkTypePool::makeRef(NkTypeId inner, bool isDynamic)
{
    NkSemType t; t.kind = NkSemTypeKind::Ref; t.elemType = inner; t.isDynamicRef = isDynamic;
    keel::u64 h = keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::Ref), inner);
    return intern(keel::move(t), keel::hash_combine(h, isDynamic ? 1ULL : 0ULL));
}

NkTypeId NkTypePool::makeBox(NkTypeId inner)
{
    NkSemType t; t.kind = NkSemTypeKind::Box; t.elemType = inner;
    return intern(keel::move(t), keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::Box), inner));
}

NkTypeId NkTypePool::makeFn(keel::ArrayRef<NkSemFnParam> params,
                            keel::ArrayRef<NkTypeId> rets, bool isDynamic)
{
    NkSemType t;
    t.kind = NkSemTypeKind::Fn;
    t.isDynamicFn = isDynamic;
    keel::u64 h = keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::Fn), isDynamic ? 1ULL : 0ULL);
    for (const auto &p : params) {
        NkSemFnParam cp;
        cp.name = p.name.clone();
        cp.type = p.type;
        cp.hasDefault = p.hasDefault;
        h = keel::hash_combine(h, cp.type);
        h = keel::hash_combine(h, cp.hasDefault ? 1ULL : 0ULL);
        h = keel::hash_combine(h, keel::fnv1a64_bytes(cp.name.data(), cp.name.size()));
        t.fnParams.push_back(keel::move(cp));
    }
    for (NkTypeId r : rets) {
        t.returnTypes.push_back(r);
        h = keel::hash_combine(h, r);
    }
    return intern(keel::move(t), h);
}

NkTypeId NkTypePool::makeModuleNs(NkModuleId modId)
{
    NkSemType t; t.kind = NkSemTypeKind::ModuleNs; t.moduleId = modId;
    return intern(keel::move(t), keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::ModuleNs), modId));
}

NkTypeId NkTypePool::makeTypeParam(keel::u32 paramIdx, bool isDim)
{
    NkSemType t; t.kind = NkSemTypeKind::TypeParam; t.paramIdx = paramIdx; t.isDimParam = isDim;
    keel::u64 h = keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::TypeParam), paramIdx);
    return intern(keel::move(t), keel::hash_combine(h, isDim ? 1ULL : 0ULL));
}

NkTypeId NkTypePool::makeExtHandle(keel::StringRef tag, keel::ArrayRef<NkTypeId> args)
{
    NkSemType t;
    t.kind = NkSemTypeKind::ExtHandle;
    t.handleTag = keel::String::from(tag);
    keel::u64 h = keel::hash_combine(keel::as<keel::u64>(NkSemTypeKind::ExtHandle),
                                     keel::fnv1a64_bytes(tag.data(), tag.size()));
    for (NkTypeId a : args) {
        t.typeArgs.push_back(a);
        h = keel::hash_combine(h, a);
    }
    return intern(keel::move(t), h);
}

NkTypeId NkTypePool::registerStruct(NkSemStructInfo &&info)
{
    const keel::u32 idx = keel::as<keel::u32>(structs_.size());
    NkSemType t;
    t.kind = NkSemTypeKind::Struct;
    t.moduleId = info.moduleId;
    t.defIdx = idx;
    for (NkTypeId a : info.typeArgs) t.typeArgs.push_back(a);
    structs_.push_back(keel::move(info));
    const NkTypeId id = keel::as<NkTypeId>(types_.size());
    types_.push_back(keel::move(t));
    return id;
}

NkTypeId NkTypePool::registerEnum(NkSemEnumInfo &&info)
{
    const keel::u32 idx = keel::as<keel::u32>(enums_.size());
    NkSemType t;
    t.kind = NkSemTypeKind::Enum;
    t.moduleId = info.moduleId;
    t.defIdx = idx;
    enums_.push_back(keel::move(info));
    const NkTypeId id = keel::as<NkTypeId>(types_.size());
    types_.push_back(keel::move(t));
    return id;
}

NkTypeId NkTypePool::lookupStruct(NkModuleId modId, keel::StringRef name,
                                  keel::ArrayRef<NkTypeId> typeArgs,
                                  keel::ArrayRef<NkShapeDim> dimArgs) const noexcept
{
    const bool wantInst = !typeArgs.empty() || !dimArgs.empty();
    for (keel::usize i = 0; i < structs_.size(); ++i) {
        const auto &s = structs_[i];
        if (s.moduleId != modId || s.name.as_ref() != name)
            continue;
        if (wantInst && s.isGenericTemplate)
            continue;
        if (s.typeArgs.size() != typeArgs.size() || s.dimArgs.size() != dimArgs.size())
            continue;
        bool eq = true;
        for (keel::usize j = 0; j < typeArgs.size(); ++j) {
            if (s.typeArgs[j] != typeArgs[j]) { eq = false; break; }
        }
        if (!eq) continue;
        for (keel::usize j = 0; j < dimArgs.size(); ++j) {
            if (s.dimArgs[j] != dimArgs[j]) { eq = false; break; }
        }
        if (!eq) continue;
        for (keel::usize ti = 0; ti < types_.size(); ++ti) {
            if (types_[ti].kind == NkSemTypeKind::Struct && types_[ti].defIdx == keel::as<keel::u32>(i))
                return keel::as<NkTypeId>(ti);
        }
    }
    return kNkTypeInvalid;
}

const NkSemType &NkTypePool::get(NkTypeId id) const noexcept
{
    if (id < types_.size()) return types_[id];
    return types_[kNkTypeInvalid];
}

keel::String NkTypePool::format(NkTypeId id) const
{
    const NkSemType &t = get(id);
    switch (t.kind) {
    case NkSemTypeKind::Invalid: return keel::String::from("<error>");
    case NkSemTypeKind::Void: return keel::String::from("void");
    case NkSemTypeKind::Never: return keel::String::from("never");
    case NkSemTypeKind::Any: return keel::String::from("any");
    case NkSemTypeKind::NoneType: return keel::String::from("none");
    case NkSemTypeKind::Bool: return keel::String::from("bool");
    case NkSemTypeKind::Str: return keel::String::from("str");
    case NkSemTypeKind::I8: return keel::String::from("i8");
    case NkSemTypeKind::I16: return keel::String::from("i16");
    case NkSemTypeKind::I32: return keel::String::from("i32");
    case NkSemTypeKind::I64: return keel::String::from("i64");
    case NkSemTypeKind::U8: return keel::String::from("u8");
    case NkSemTypeKind::U16: return keel::String::from("u16");
    case NkSemTypeKind::U32: return keel::String::from("u32");
    case NkSemTypeKind::U64: return keel::String::from("u64");
    case NkSemTypeKind::F32: return keel::String::from("f32");
    case NkSemTypeKind::F64: return keel::String::from("f64");
    case NkSemTypeKind::C32: return keel::String::from("c32");
    case NkSemTypeKind::C64: return keel::String::from("c64");
    case NkSemTypeKind::ErrorStruct: return keel::String::from("Error");
    case NkSemTypeKind::Mat: {
        keel::String s = keel::String::from("mat<");
        s.append(format(t.elemType).as_ref());
        for (const auto &d : t.dims) {
            s.append(", ");
            if (d.kind == NkShapeDimKind::Dynamic) s.append("_");
            else if (d.kind == NkShapeDimKind::Fixed) s.append(keel::format("{}", d.fixedVal).as_ref());
            else s.append(keel::format("N{}", d.paramIdx).as_ref());
        }
        s.append(">");
        return s;
    }
    case NkSemTypeKind::List: return keel::format("list<{}>", format(t.elemType));
    case NkSemTypeKind::Dict: return keel::format("dict<{}, {}>", format(t.elemType), format(t.valType));
    case NkSemTypeKind::Range: return keel::format("range<{}>", format(t.elemType));
    case NkSemTypeKind::Iter: return keel::format("iter<{}>", format(t.elemType));
    case NkSemTypeKind::Opt: return keel::format("opt<{}>", format(t.elemType));
    case NkSemTypeKind::Ref: return t.isDynamicRef ? keel::String::from("ref") : keel::format("ref<{}>", format(t.elemType));
    case NkSemTypeKind::Box: return keel::format("box<{}>", format(t.elemType));
    case NkSemTypeKind::Fn: {
        if (t.isDynamicFn) return keel::String::from("fn");
        keel::String s = keel::String::from("fn(");
        for (keel::usize i = 0; i < t.fnParams.size(); ++i) {
            if (i > 0u) s.append(", ");
            if (!t.fnParams[i].name.empty()) { s.append(t.fnParams[i].name.as_ref()); s.append(": "); }
            s.append(format(t.fnParams[i].type).as_ref());
        }
        s.append(")");
        if (t.returnTypes.size() == 1u && t.returnTypes[0] != kNkTypeVoid) {
            s.append(" "); s.append(format(t.returnTypes[0]).as_ref());
        } else if (t.returnTypes.size() > 1u) {
            s.append(" (");
            for (keel::usize i = 0; i < t.returnTypes.size(); ++i) {
                if (i > 0u) s.append(", ");
                s.append(format(t.returnTypes[i]).as_ref());
            }
            s.append(")");
        }
        return s;
    }
    case NkSemTypeKind::Struct: {
        const auto &si = structs_[t.defIdx];
        if (si.typeArgs.empty() && si.dimArgs.empty()) return si.name.clone();
        keel::String s = si.name.clone();
        s.append("<");
        bool first = true;
        for (NkTypeId a : si.typeArgs) {
            if (!first) s.append(", ");
            first = false;
            s.append(format(a).as_ref());
        }
        for (const auto &d : si.dimArgs) {
            if (!first) s.append(", ");
            first = false;
            if (d.kind == NkShapeDimKind::Fixed) s.append(keel::format("{}", d.fixedVal).as_ref());
            else if (d.kind == NkShapeDimKind::Dynamic) s.append("_");
            else s.append(keel::format("N{}", d.paramIdx).as_ref());
        }
        s.append(">");
        return s;
    }
    case NkSemTypeKind::Enum: return enums_[t.defIdx].name.clone();
    case NkSemTypeKind::ModuleNs: return keel::String::from("<module>");
    case NkSemTypeKind::TypeParam: return keel::format("T{}", t.paramIdx);
    case NkSemTypeKind::ExtHandle: {
        if (t.typeArgs.empty()) return t.handleTag.clone();
        keel::String s = t.handleTag.clone();
        s.append("<");
        for (keel::usize i = 0; i < t.typeArgs.size(); ++i) {
            if (i > 0u) s.append(", ");
            s.append(format(t.typeArgs[i]).as_ref());
        }
        s.append(">");
        return s;
    }
    }
    return keel::String::from("<unknown>");
}

bool NkTypePool::isSignedInt(NkTypeId id) const noexcept
{
    const auto k = get(id).kind;
    return k == NkSemTypeKind::I8 || k == NkSemTypeKind::I16 || k == NkSemTypeKind::I32 || k == NkSemTypeKind::I64;
}
bool NkTypePool::isUnsignedInt(NkTypeId id) const noexcept
{
    const auto k = get(id).kind;
    return k == NkSemTypeKind::U8 || k == NkSemTypeKind::U16 || k == NkSemTypeKind::U32 || k == NkSemTypeKind::U64;
}
bool NkTypePool::isInt(NkTypeId id) const noexcept { return isSignedInt(id) || isUnsignedInt(id); }
bool NkTypePool::isFloat(NkTypeId id) const noexcept
{
    const auto k = get(id).kind;
    return k == NkSemTypeKind::F32 || k == NkSemTypeKind::F64;
}
bool NkTypePool::isComplex(NkTypeId id) const noexcept
{
    const auto k = get(id).kind;
    return k == NkSemTypeKind::C32 || k == NkSemTypeKind::C64;
}
bool NkTypePool::isNumeric(NkTypeId id) const noexcept { return isInt(id) || isFloat(id) || isComplex(id); }
bool NkTypePool::isScalar(NkTypeId id) const noexcept
{
    const auto k = get(id).kind;
    return isNumeric(id) || k == NkSemTypeKind::Bool || k == NkSemTypeKind::Str || k == NkSemTypeKind::Enum;
}

keel::u32 NkTypePool::byteWidthOfScalar(NkTypeId id) const noexcept
{
    switch (get(id).kind) {
    case NkSemTypeKind::I8: case NkSemTypeKind::U8: case NkSemTypeKind::Bool: return 1u;
    case NkSemTypeKind::I16: case NkSemTypeKind::U16: return 2u;
    case NkSemTypeKind::I32: case NkSemTypeKind::U32: case NkSemTypeKind::F32: return 4u;
    case NkSemTypeKind::I64: case NkSemTypeKind::U64: case NkSemTypeKind::F64: case NkSemTypeKind::C32: return 8u;
    case NkSemTypeKind::C64: return 16u;
    case NkSemTypeKind::Enum: return byteWidthOfScalar(enums_[get(id).defIdx].underlyingIntType);
    default: return 0u;
    }
}

bool NkTypePool::isHashableKey(NkTypeId id) const noexcept
{
    const auto &t = get(id);
    if (isInt(id) || t.kind == NkSemTypeKind::Bool || t.kind == NkSemTypeKind::Str || t.kind == NkSemTypeKind::Enum)
        return true;
    if (t.kind == NkSemTypeKind::Struct) {
        const auto &si = structs_[t.defIdx];
        for (const auto &f : si.fields) {
            if (!isHashableKey(f.type)) return false;
        }
        return true;
    }
    return false;
}

bool NkTypePool::isSendable(NkTypeId id) const noexcept
{
    const auto &t = get(id);
    switch (t.kind) {
    case NkSemTypeKind::Bool: case NkSemTypeKind::Str: case NkSemTypeKind::Enum:
    case NkSemTypeKind::Void: case NkSemTypeKind::Never: case NkSemTypeKind::NoneType:
    case NkSemTypeKind::ErrorStruct:
        return true;
    case NkSemTypeKind::I8: case NkSemTypeKind::I16: case NkSemTypeKind::I32: case NkSemTypeKind::I64:
    case NkSemTypeKind::U8: case NkSemTypeKind::U16: case NkSemTypeKind::U32: case NkSemTypeKind::U64:
    case NkSemTypeKind::F32: case NkSemTypeKind::F64: case NkSemTypeKind::C32: case NkSemTypeKind::C64:
        return true;
    case NkSemTypeKind::Mat: case NkSemTypeKind::List: case NkSemTypeKind::Opt: case NkSemTypeKind::Range:
        return isSendable(t.elemType);
    case NkSemTypeKind::Dict:
        return isSendable(t.elemType) && isSendable(t.valType);
    case NkSemTypeKind::Struct:
        for (const auto &f : structs_[t.defIdx].fields) {
            if (!isSendable(f.type)) return false;
        }
        return true;
    case NkSemTypeKind::ExtHandle:
        if (t.handleTag.as_ref() == "task.Channel" || t.handleTag.as_ref() == "task.Mutex") {
            for (NkTypeId a : t.typeArgs) {
                if (!isSendable(a)) return false;
            }
            return true;
        }
        return false;
    default:
        return false; // Ref, Box, Iter, Fn, Any, ModuleNs, UI/FFI handles
    }
}

bool NkTypePool::isJsonSerializable(NkTypeId id) const noexcept
{
    const auto &t = get(id);
    if (isNumeric(id) || t.kind == NkSemTypeKind::Bool || t.kind == NkSemTypeKind::Str
        || t.kind == NkSemTypeKind::Enum || t.kind == NkSemTypeKind::NoneType
        || t.kind == NkSemTypeKind::Any || t.kind == NkSemTypeKind::ErrorStruct)
        return true;
    if (t.kind == NkSemTypeKind::Opt || t.kind == NkSemTypeKind::List || t.kind == NkSemTypeKind::Mat)
        return isJsonSerializable(t.elemType);
    if (t.kind == NkSemTypeKind::Dict)
        return t.elemType == kNkTypeStr && isJsonSerializable(t.valType);
    if (t.kind == NkSemTypeKind::Struct) {
        for (const auto &f : structs_[t.defIdx].fields) {
            if (!isJsonSerializable(f.type)) return false;
        }
        return true;
    }
    return false;
}

bool NkTypePool::isBinPod(NkTypeId id) const noexcept
{
    const auto &t = get(id);
    if (isNumeric(id) || t.kind == NkSemTypeKind::Bool || t.kind == NkSemTypeKind::Enum)
        return true;
    if (t.kind == NkSemTypeKind::Mat) {
        if (t.dims.empty() || !isBinPod(t.elemType)) return false;
        for (const auto &d : t.dims) {
            if (d.kind != NkShapeDimKind::Fixed || d.fixedVal < 0) return false;
        }
        return true;
    }
    if (t.kind == NkSemTypeKind::Struct) {
        for (const auto &f : structs_[t.defIdx].fields) {
            if (!isBinPod(f.type)) return false;
        }
        return true;
    }
    return false;
}

bool NkTypePool::isCAbiCompatible(NkTypeId id) const noexcept
{
    const auto &t = get(id);
    if (isNumeric(id) || t.kind == NkSemTypeKind::Bool || t.kind == NkSemTypeKind::Enum
        || t.kind == NkSemTypeKind::Void)
        return true;
    if (t.kind == NkSemTypeKind::ExtHandle)
        return t.handleTag.as_ref() == "ffi.Ptr" || t.handleTag.as_ref() == "ffi.CPtr"
            || t.handleTag.as_ref() == "ffi.Callback";
    if (t.kind == NkSemTypeKind::Mat) {
        if (t.dims.empty() || !isCAbiCompatible(t.elemType)) return false;
        for (const auto &d : t.dims) {
            if (d.kind != NkShapeDimKind::Fixed || d.fixedVal <= 0) return false;
        }
        return true;
    }
    if (t.kind == NkSemTypeKind::Struct) {
        for (const auto &f : structs_[t.defIdx].fields) {
            if (!isCAbiCompatible(f.type)) return false;
        }
        return true;
    }
    return false;
}

bool NkTypePool::supportsEquality(NkTypeId id) const noexcept
{
    bool hasRef = false, hasBox = false, hasFn = false;
    const auto &t = get(id);
    if (t.kind == NkSemTypeKind::Iter || t.kind == NkSemTypeKind::Fn || t.kind == NkSemTypeKind::Ref)
        return false;
    if (t.kind == NkSemTypeKind::Box) return true; // identity comparison
    keel::discard(containsRefOrBoxOrFn(id, hasRef, hasBox, hasFn));
    if (hasRef || hasFn) return false;
    if (t.kind == NkSemTypeKind::Struct) {
        for (const auto &f : structs_[t.defIdx].fields) {
            if (!supportsEquality(f.type)) return false;
        }
    }
    return true;
}

bool NkTypePool::containsRefOrBoxOrFn(NkTypeId id, bool &hasRef, bool &hasBox, bool &hasFn) const noexcept
{
    const auto &t = get(id);
    switch (t.kind) {
    case NkSemTypeKind::Ref: hasRef = true; return true;
    case NkSemTypeKind::Box: hasBox = true; return true;
    case NkSemTypeKind::Fn: hasFn = true; return true;
    case NkSemTypeKind::Mat: case NkSemTypeKind::List: case NkSemTypeKind::Opt: case NkSemTypeKind::Range:
    case NkSemTypeKind::Iter:
        return containsRefOrBoxOrFn(t.elemType, hasRef, hasBox, hasFn);
    case NkSemTypeKind::Dict: {
        const bool a = containsRefOrBoxOrFn(t.elemType, hasRef, hasBox, hasFn);
        const bool b = containsRefOrBoxOrFn(t.valType, hasRef, hasBox, hasFn);
        return a || b;
    }
    case NkSemTypeKind::Struct: {
        bool any = false;
        for (const auto &f : structs_[t.defIdx].fields) {
            if (containsRefOrBoxOrFn(f.type, hasRef, hasBox, hasFn)) any = true;
        }
        return any;
    }
    default:
        return false;
    }
}

} // namespace numkit
