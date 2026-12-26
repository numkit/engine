#include "frontend/nk_builtin_sigs.hpp"

#include <keel/math.h>

namespace numkit {
namespace {

constexpr NkBuiltinConstSpec kPreludeConsts[] = {
    {"pi", kNkTypeF64, keel::kPi},
    {"inf", kNkTypeF64, keel::kInf},
    {"nan", kNkTypeF64, keel::kNaN},
};

constexpr NkBuiltinFnSpec kPreludeFns[] = {
    // Elementary & complex math (pure, real-domain closed per 8.5.2)
    {"sin", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"cos", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"tan", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"asin", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"acos", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"atan", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"atan2", NkBuiltinKind::ElemMathBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"y", "x"}, 2},
    {"sinh", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"cosh", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"tanh", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"exp", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"log", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"log2", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"log10", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"sqrt", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"cbrt", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"hypot", NkBuiltinKind::ElemMathBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    {"abs", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"sign", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"floor", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"ceil", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"round", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"trunc", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"real", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"z"}, 1},
    {"imag", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"z"}, 1},
    {"conj", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"z"}, 1},
    {"angle", NkBuiltinKind::ElemMathUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"z"}, 1},
    // Integer & saturating math
    {"idiv", NkBuiltinKind::IntMathBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    {"mod", NkBuiltinKind::IntMathBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    {"satadd", NkBuiltinKind::IntMathBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    {"satsub", NkBuiltinKind::IntMathBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    {"satmul", NkBuiltinKind::IntMathBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    // Bitwise
    {"bitand", NkBuiltinKind::BitBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    {"bitor", NkBuiltinKind::BitBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    {"bitxor", NkBuiltinKind::BitBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    {"bitnot", NkBuiltinKind::BitUnary, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"bitshl", NkBuiltinKind::BitBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "k"}, 2},
    {"bitshr", NkBuiltinKind::BitBinary, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "k"}, 2},
    // Matrix creation & geometry
    {"zeros", NkBuiltinKind::MatFactory, true, true, false, false, false, false, 0, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 1, {}, 0},
    {"ones", NkBuiltinKind::MatFactory, true, true, false, false, false, false, 0, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 1, {}, 0},
    {"eye", NkBuiltinKind::MatFactory, true, true, false, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 1, {}, 0},
    {"rand", NkBuiltinKind::MatFactory, false, true, false, false, false, false, 0, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 1, {}, 0},
    {"randn", NkBuiltinKind::MatFactory, false, true, false, false, false, false, 0, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 1, {}, 0},
    {"randi", NkBuiltinKind::MatFactory, false, true, false, false, false, false, 1, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 1, {}, 0},
    {"linspace", NkBuiltinKind::MatShape, true, false, false, false, false, false, 2, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x1", "x2", "n"}, 3},
    {"logspace", NkBuiltinKind::MatShape, true, false, false, false, false, false, 2, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x1", "x2", "n"}, 3},
    {"reshape", NkBuiltinKind::MatShape, true, true, false, false, false, false, 2, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"repmat", NkBuiltinKind::MatShape, true, true, false, false, false, false, 2, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"transpose", NkBuiltinKind::MatShape, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"outer", NkBuiltinKind::MatShape, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    {"dot", NkBuiltinKind::MatReduction, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2},
    {"scalar", NkBuiltinKind::MatReduction, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"sum", NkBuiltinKind::MatReduction, true, false, true, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "dim"}, 2},
    {"mean", NkBuiltinKind::MatReduction, true, false, true, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "dim"}, 2},
    {"min", NkBuiltinKind::MatReduction, true, false, true, false, false, true, 1, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "y", "dim"}, 3},
    {"max", NkBuiltinKind::MatReduction, true, false, true, false, false, true, 1, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "y", "dim"}, 3},
    {"size", NkBuiltinKind::MatPred, true, false, false, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "dim"}, 2},
    {"length", NkBuiltinKind::MatPred, true, false, false, false, false, false, 1, 1, kNkTypeI64, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"numel", NkBuiltinKind::MatPred, true, false, false, false, false, false, 1, 1, kNkTypeI64, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"ndims", NkBuiltinKind::MatPred, true, false, false, false, false, false, 1, 1, kNkTypeI64, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"isempty", NkBuiltinKind::MatPred, true, false, false, false, false, false, 1, 1, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"anyof", NkBuiltinKind::MatReduction, true, false, true, false, false, false, 1, 2, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"mask", "dim"}, 2},
    {"allof", NkBuiltinKind::MatReduction, true, false, true, false, false, false, 1, 2, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"mask", "dim"}, 2},
    {"isequal", NkBuiltinKind::MatPred, true, true, false, false, false, false, 2, -1, kNkTypeBool, kNkTypeInvalid, false, false, 0, {}, 0},
    {"isequaln", NkBuiltinKind::MatPred, true, true, false, false, false, false, 2, -1, kNkTypeBool, kNkTypeInvalid, false, false, 0, {}, 0},
    {"isnone", NkBuiltinKind::MatPred, true, false, false, false, false, false, 1, 1, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"isnan", NkBuiltinKind::MatPred, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"isinf", NkBuiltinKind::MatPred, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"isfinite", NkBuiltinKind::MatPred, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"find", NkBuiltinKind::MatShape, true, false, false, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"mask", "k"}, 2},
    {"nnz", NkBuiltinKind::MatPred, true, false, false, false, false, false, 1, 1, kNkTypeI64, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"where", NkBuiltinKind::ControlFlow, true, false, false, false, false, false, 3, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"mask", "a", "b"}, 3},
    {"swapelems", NkBuiltinKind::SwapElems, false, false, false, false, true, false, 3, 3, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"arr", "i", "j"}, 3},
    {"droprows", NkBuiltinKind::MatShape, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "idx"}, 2},
    {"dropcols", NkBuiltinKind::MatShape, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "idx"}, 2},
    {"eachrow", NkBuiltinKind::IterFactory, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"eachcol", NkBuiltinKind::IterFactory, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    {"eachslice", NkBuiltinKind::IterFactory, true, false, true, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "dim"}, 2},
    {"stack", NkBuiltinKind::MatShape, true, false, true, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "dim"}, 2},
    {"blockmat", NkBuiltinKind::MatShape, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1},
    // Type/utility intrinsics
    {"isa", NkBuiltinKind::TypeIntrinsic, true, false, false, false, false, false, 1, 1, kNkTypeBool, kNkTypeInvalid, false, false, 1, {"x"}, 1},
    {"unwrapOr", NkBuiltinKind::TypeIntrinsic, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "fallback"}, 2},
    {"bitcast", NkBuiltinKind::TypeIntrinsic, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 1, {"x"}, 1},
    {"fmt", NkBuiltinKind::Fmt, true, true, false, false, false, false, 1, -1, kNkTypeStr, kNkTypeInvalid, false, false, 0, {}, 0},
    {"print", NkBuiltinKind::IoPrint, false, true, false, false, true, false, 0, -1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0},
    {"error", NkBuiltinKind::ErrorFn, false, false, false, true, false, false, 1, 2, kNkTypeNever, kNkTypeInvalid, false, false, 0, {}, 0},
    {"assert", NkBuiltinKind::AssertFn, false, false, true, false, true, false, 1, 2, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"cond", "message"}, 2},
};

struct StdModEntry { keel::StringRef mod; NkBuiltinFnSpec spec; };
constexpr StdModEntry kStdModFns[] = {
    {"dsp", {"fft", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "n", "dim"}, 3}},
    {"dsp", {"ifft", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x", "n", "dim"}, 3}},
    {"dsp", {"hann", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"n"}, 1}},
    {"dsp", {"hamming", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"n"}, 1}},
    {"dsp", {"blackman", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"n"}, 1}},
    {"dsp", {"window", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"kind", "n"}, 2}},
    {"dsp", {"rms", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 2, kNkTypeF64, kNkTypeInvalid, false, false, 0, {"x", "dim"}, 2}},
    {"dsp", {"db2mag", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"db"}, 1}},
    {"dsp", {"mag2db", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"x"}, 1}},
    {"signal", {"butter", NkBuiltinKind::ModuleFn, true, false, false, false, false, true, 2, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"n", "wn"}, 2}},
    {"signal", {"fir1", NkBuiltinKind::ModuleFn, true, true, false, false, false, false, 2, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"n", "wn"}, 2}},
    {"signal", {"filtfilt", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 3, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"b", "a", "x"}, 3}},
    {"signal", {"filter", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 3, 4, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"b", "a", "x"}, 3}},
    {"signal", {"freqz", NkBuiltinKind::ModuleFn, true, true, false, false, false, true, 2, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"signal", {"welch", NkBuiltinKind::ModuleFn, true, true, true, false, false, true, 1, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"signal", {"xcorr", NkBuiltinKind::ModuleFn, true, true, false, false, false, true, 1, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"linalg", {"inv", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a"}, 1}},
    {"linalg", {"pinv", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "tol"}, 2}},
    {"linalg", {"svd", NkBuiltinKind::ModuleFn, true, false, false, false, false, true, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a"}, 1}},
    {"linalg", {"eig", NkBuiltinKind::ModuleFn, true, false, false, false, false, true, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a"}, 1}},
    {"linalg", {"qr", NkBuiltinKind::ModuleFn, true, false, false, false, false, true, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a"}, 1}},
    {"linalg", {"chol", NkBuiltinKind::ModuleFn, true, false, false, false, false, true, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a"}, 1}},
    {"linalg", {"lu", NkBuiltinKind::ModuleFn, true, false, false, false, false, true, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a"}, 1}},
    {"linalg", {"norm", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 2, kNkTypeF64, kNkTypeInvalid, false, false, 0, {"a", "p"}, 2}},
    {"linalg", {"cond", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 2, kNkTypeF64, kNkTypeInvalid, false, false, 0, {"a"}, 1}},
    {"linalg", {"rank", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 2, kNkTypeI64, kNkTypeInvalid, false, false, 0, {"a"}, 1}},
    {"linalg", {"det", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 1, 1, kNkTypeF64, kNkTypeInvalid, false, false, 0, {"a"}, 1}},
    {"linalg", {"solve", NkBuiltinKind::ModuleFn, true, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"a", "b"}, 2}},
    {"ode", {"ode45", NkBuiltinKind::ModuleFn, false, false, true, false, false, true, 3, 4, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"fn", "tspan", "y0"}, 3}},
    {"ode", {"ode23", NkBuiltinKind::ModuleFn, false, false, true, false, false, true, 3, 4, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"fn", "tspan", "y0"}, 3}},
    {"ode", {"ode15s", NkBuiltinKind::ModuleFn, false, false, true, false, false, true, 3, 4, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"fn", "tspan", "y0"}, 3}},
    {"optim", {"fminsearch", NkBuiltinKind::ModuleFn, false, false, true, false, false, true, 2, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"fn", "x0"}, 2}},
    {"optim", {"fminbnd", NkBuiltinKind::ModuleFn, false, false, true, false, false, true, 3, 4, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"fn", "x1", "x2"}, 3}},
    {"optim", {"fmincon", NkBuiltinKind::ModuleFn, false, true, true, false, false, true, 2, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"optim", {"lsqnonlin", NkBuiltinKind::ModuleFn, false, true, true, false, false, true, 2, -1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"plot", {"plot", NkBuiltinKind::ModuleFn, false, true, true, false, true, false, 1, -1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"plot", {"stem", NkBuiltinKind::ModuleFn, false, true, true, false, true, false, 1, -1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"plot", {"scatter", NkBuiltinKind::ModuleFn, false, true, true, false, true, false, 2, -1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"plot", {"figure", NkBuiltinKind::ModuleFn, false, true, true, false, false, false, 0, -1, kNkTypeI64, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"plot", {"title", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 1, -1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"plot", {"xlabel", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 1, -1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"plot", {"ylabel", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 1, -1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"plot", {"grid", NkBuiltinKind::ModuleFn, false, false, false, false, true, false, 0, 1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"plot", {"legend", NkBuiltinKind::ModuleFn, false, true, true, false, true, false, 0, -1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"io", {"open", NkBuiltinKind::ModuleFn, false, false, false, false, false, false, 1, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"path", "mode"}, 2}},
    {"io", {"readText", NkBuiltinKind::ModuleFn, false, false, false, false, false, false, 1, 1, kNkTypeStr, kNkTypeInvalid, false, false, 0, {"path"}, 1}},
    {"io", {"writeText", NkBuiltinKind::ModuleFn, false, false, false, false, true, false, 2, 2, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"path", "text"}, 2}},
    {"io", {"readBytes", NkBuiltinKind::ModuleFn, false, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"path"}, 1}},
    {"io", {"writeBytes", NkBuiltinKind::ModuleFn, false, false, false, false, true, false, 2, 2, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"path", "bytes"}, 2}},
    {"io", {"exists", NkBuiltinKind::ModuleFn, false, false, false, false, false, false, 1, 1, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"path"}, 1}},
    {"json", {"encode", NkBuiltinKind::GenericBuiltin, true, false, true, false, false, false, 1, 3, kNkTypeStr, kNkTypeInvalid, false, false, 0, {"val", "pretty", "allowNonFinite"}, 3}},
    {"json", {"decode", NkBuiltinKind::GenericBuiltin, true, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 1, {"text"}, 1}},
    {"bin", {"pack", NkBuiltinKind::GenericBuiltin, true, false, true, false, false, false, 1, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"val", "endian", "align"}, 3}},
    {"bin", {"unpack", NkBuiltinKind::GenericBuiltin, true, false, true, false, false, true, 1, 4, kNkTypeInvalid, kNkTypeI64, false, false, 1, {"bytes", "offset", "endian", "align"}, 4}},
    // ui containers (trailing ref<fn()>) & controls
    {"ui", {"Card", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 0, 1, kNkTypeVoid, kNkTypeInvalid, true, false, 0, {"gap", "padding", "border"}, 3}},
    {"ui", {"Row", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 0, 1, kNkTypeVoid, kNkTypeInvalid, true, false, 0, {"gap", "padding"}, 2}},
    {"ui", {"Column", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 0, 1, kNkTypeVoid, kNkTypeInvalid, true, false, 0, {"gap", "padding"}, 2}},
    {"ui", {"SplitView", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 0, 2, kNkTypeVoid, kNkTypeInvalid, true, false, 0, {"ratio", "vertical"}, 2}},
    {"ui", {"TabBar", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 0, 1, kNkTypeVoid, kNkTypeInvalid, true, false, 0, {}, 0}},
    {"ui", {"Tab", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 1, 2, kNkTypeVoid, kNkTypeInvalid, true, false, 0, {"title"}, 1}},
    {"ui", {"Modal", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 0, 1, kNkTypeVoid, kNkTypeInvalid, true, false, 0, {"title", "onClose"}, 2}},
    {"ui", {"ScrollArea", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 0, 4, kNkTypeVoid, kNkTypeInvalid, true, false, 0, {"gap", "padding", "height", "maxHeight"}, 4}},
    {"ui", {"Heading", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 1, 2, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"text", "level"}, 2}},
    {"ui", {"Label", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 1, 1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"text"}, 1}},
    {"ui", {"Button", NkBuiltinKind::ModuleFn, false, false, true, false, false, false, 1, 3, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"label", "icon", "variant"}, 3}},
    {"ui", {"Slider", NkBuiltinKind::ModuleFn, false, false, true, false, false, false, 3, 4, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"value", "min", "max", "format"}, 4}},
    {"ui", {"StepSlider", NkBuiltinKind::ModuleFn, false, false, true, false, false, false, 3, 5, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"value", "min", "max", "step", "format"}, 5}},
    {"ui", {"Switch", NkBuiltinKind::ModuleFn, false, false, true, false, false, false, 1, 2, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"value", "label"}, 2}},
    {"ui", {"Checkbox", NkBuiltinKind::ModuleFn, false, false, true, false, false, false, 1, 2, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"value", "label"}, 2}},
    {"ui", {"InputField", NkBuiltinKind::ModuleFn, false, false, true, false, false, false, 1, 2, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"value", "placeholder"}, 2}},
    {"ui", {"Select", NkBuiltinKind::ModuleFn, false, false, true, false, false, false, 2, 3, kNkTypeBool, kNkTypeInvalid, false, false, 0, {"value", "items", "placeholder"}, 3}},
    {"ui", {"CanvasWidget", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 0, 2, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"height", "width", "draw"}, 3}},
    {"ui", {"run", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 1, 5, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"app", "title", "width", "height", "maxFrames"}, 5}},
    {"ui", {"wake", NkBuiltinKind::ModuleFn, false, false, false, false, true, false, 0, 0, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"ui", {"toast", NkBuiltinKind::ModuleFn, false, false, true, false, true, false, 1, 2, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"message", "variant"}, 2}},
    // task
    {"task", {"spawn", NkBuiltinKind::GenericBuiltin, false, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"fn"}, 1}},
    {"task", {"parMap", NkBuiltinKind::GenericBuiltin, false, false, false, false, false, false, 2, 3, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"src", "fn", "workers"}, 3}},
    {"task", {"Channel", NkBuiltinKind::GenericBuiltin, false, false, false, false, false, false, 0, 1, kNkTypeInvalid, kNkTypeInvalid, false, true, 1, {"capacity"}, 1}},
    {"task", {"Mutex", NkBuiltinKind::GenericBuiltin, false, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, true, 1, {"initial"}, 1}},
    {"task", {"isCancelled", NkBuiltinKind::ModuleFn, false, false, false, false, false, false, 0, 0, kNkTypeBool, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"task", {"checkCancel", NkBuiltinKind::ModuleFn, false, false, false, false, true, false, 0, 0, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {}, 0}},
    {"task", {"sleep", NkBuiltinKind::ModuleFn, false, false, false, false, true, false, 1, 1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"seconds"}, 1}},
    {"task", {"every", NkBuiltinKind::ModuleFn, false, false, false, false, false, false, 2, 2, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"intervalSec", "cb"}, 2}},
    // ffi
    {"ffi", {"open", NkBuiltinKind::ModuleFn, false, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"path"}, 1}},
    {"ffi", {"ptr", NkBuiltinKind::GenericBuiltin, false, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"mat"}, 1}},
    {"ffi", {"mutPtr", NkBuiltinKind::GenericBuiltin, false, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"mat"}, 1}},
    {"ffi", {"cstr", NkBuiltinKind::ModuleFn, false, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 0, {"s"}, 1}},
    {"ffi", {"callback", NkBuiltinKind::GenericBuiltin, false, false, false, false, false, false, 1, 1, kNkTypeInvalid, kNkTypeInvalid, false, false, 1, {"fn"}, 1}},
    {"ffi", {"free", NkBuiltinKind::ModuleFn, false, false, false, false, true, false, 1, 1, kNkTypeVoid, kNkTypeInvalid, false, false, 0, {"p"}, 1}},
};

struct CoreMethodEntry { NkSemTypeKind owner; bool isStatic; NkStdMethodSpec spec; };
constexpr CoreMethodEntry kCoreMethods[] = {
    {NkSemTypeKind::Str, false, {"byteLen", true, false, true, 0, 0, kNkTypeI64, false, false, {}, 0}},
    {NkSemTypeKind::Str, false, {"charLen", true, false, true, 0, 0, kNkTypeI64, false, false, {}, 0}},
    {NkSemTypeKind::Str, false, {"bytes", true, false, true, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {NkSemTypeKind::Str, false, {"chars", true, false, true, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {NkSemTypeKind::Str, false, {"charIndices", true, false, true, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {NkSemTypeKind::Str, false, {"indexOf", true, false, true, 1, 2, kNkTypeInvalid, true, false, {"sub", "fromByte"}, 2}},
    {NkSemTypeKind::Str, false, {"lastIndexOf", true, false, true, 1, 1, kNkTypeInvalid, false, false, {"sub"}, 1}},
    {NkSemTypeKind::Str, false, {"trim", true, false, true, 0, 0, kNkTypeStr, false, false, {}, 0}},
    {NkSemTypeKind::Str, false, {"split", true, false, true, 1, 1, kNkTypeInvalid, false, false, {"sep"}, 1}},
    {NkSemTypeKind::Str, false, {"contains", true, false, true, 1, 1, kNkTypeBool, false, false, {"sub"}, 1}},
    {NkSemTypeKind::Str, false, {"startsWith", true, false, true, 1, 1, kNkTypeBool, false, false, {"prefix"}, 1}},
    {NkSemTypeKind::Str, false, {"endsWith", true, false, true, 1, 1, kNkTypeBool, false, false, {"suffix"}, 1}},
    {NkSemTypeKind::Str, false, {"replace", true, false, true, 2, 2, kNkTypeStr, false, false, {"old", "newStr"}, 2}},
    {NkSemTypeKind::Str, false, {"toLower", true, false, true, 0, 0, kNkTypeStr, false, false, {}, 0}},
    {NkSemTypeKind::Str, false, {"toUpper", true, false, true, 0, 0, kNkTypeStr, false, false, {}, 0}},
    {NkSemTypeKind::Str, true, {"fromUtf8", false, false, true, 1, 1, kNkTypeStr, false, false, {"bytes"}, 1}},
    {NkSemTypeKind::Str, true, {"join", false, false, true, 2, 2, kNkTypeStr, false, false, {"items", "sep"}, 2}},
    {NkSemTypeKind::F64, true, {"parse", false, false, true, 1, 1, kNkTypeInvalid, false, false, {"s"}, 1}},
    {NkSemTypeKind::I64, true, {"parse", false, false, true, 1, 2, kNkTypeInvalid, true, false, {"s", "base"}, 2}},
    {NkSemTypeKind::Mat, true, {"fill", false, false, true, 3, 3, kNkTypeInvalid, false, false, {"rows", "cols", "cb"}, 3}},
    {NkSemTypeKind::Mat, true, {"row", false, false, true, 1, 1, kNkTypeInvalid, false, false, {"items"}, 1}},
    {NkSemTypeKind::Mat, true, {"col", false, false, true, 1, 1, kNkTypeInvalid, false, false, {"items"}, 1}},
    {NkSemTypeKind::List, false, {"push", true, true, false, 1, 1, kNkTypeVoid, false, false, {"val"}, 1}},
    {NkSemTypeKind::List, false, {"pop", true, true, false, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {NkSemTypeKind::List, false, {"insert", true, true, false, 2, 2, kNkTypeVoid, false, false, {"idx", "val"}, 2}},
    {NkSemTypeKind::List, false, {"removeAt", true, true, false, 1, 1, kNkTypeInvalid, false, false, {"idx"}, 1}},
    {NkSemTypeKind::List, false, {"swap", true, true, false, 2, 2, kNkTypeVoid, false, false, {"i", "j"}, 2}},
    {NkSemTypeKind::List, false, {"clear", true, true, false, 0, 0, kNkTypeVoid, false, false, {}, 0}},
    {NkSemTypeKind::List, true, {"from", false, false, true, 1, 1, kNkTypeInvalid, false, false, {"src"}, 1}},
    {NkSemTypeKind::Dict, false, {"get", true, false, true, 1, 1, kNkTypeInvalid, false, false, {"key"}, 1}},
    {NkSemTypeKind::Dict, false, {"getOr", true, false, true, 2, 2, kNkTypeInvalid, false, false, {"key", "defaultVal"}, 2}},
    {NkSemTypeKind::Dict, false, {"has", true, false, true, 1, 1, kNkTypeBool, false, false, {"key"}, 1}},
    {NkSemTypeKind::Dict, false, {"remove", true, true, false, 1, 1, kNkTypeBool, false, false, {"key"}, 1}},
    {NkSemTypeKind::Dict, false, {"clear", true, true, false, 0, 0, kNkTypeVoid, false, false, {}, 0}},
    {NkSemTypeKind::Dict, false, {"keys", true, false, true, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {NkSemTypeKind::Dict, false, {"values", true, false, true, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {NkSemTypeKind::Range, false, {"toMat", true, false, true, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {NkSemTypeKind::Iter, false, {"next", true, false, false, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
};

struct HandleMethodEntry { keel::StringRef tag; NkStdMethodSpec spec; };
constexpr HandleMethodEntry kHandleMethods[] = {
    {"io.File", {"close", true, false, false, 0, 0, kNkTypeVoid, false, false, {}, 0}},
    {"io.File", {"read", true, false, false, 0, 1, kNkTypeInvalid, false, false, {}, 0}},
    {"io.File", {"write", true, false, false, 1, 1, kNkTypeVoid, false, false, {"data"}, 1}},
    {"io.File", {"flush", true, false, false, 0, 0, kNkTypeVoid, false, false, {}, 0}},
    {"io.File", {"lines", true, false, false, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {"ui.Canvas", {"fillRoundedRect", true, false, false, 1, 3, kNkTypeVoid, true, false, {"rect", "radius", "color"}, 3}},
    {"ui.Canvas", {"strokePolyline", true, false, false, 2, 7, kNkTypeVoid, true, false, {"rect", "data", "gridDivs", "minY", "maxY", "color", "lineWidth"}, 7}},
    {"ui.Canvas", {"drawText", true, false, false, 2, 5, kNkTypeVoid, true, false, {"rect", "text", "color", "fontSize", "align"}, 5}},
    {"ui.Canvas", {"fillRect", true, false, false, 1, 2, kNkTypeVoid, true, false, {"rect", "color"}, 2}},
    {"task.Handle", {"join", true, false, false, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {"task.Handle", {"cancel", true, false, false, 0, 0, kNkTypeVoid, false, false, {}, 0}},
    {"task.Handle", {"isDone", true, false, false, 0, 0, kNkTypeBool, false, false, {}, 0}},
    {"task.Channel", {"send", true, false, false, 1, 1, kNkTypeVoid, false, false, {"val"}, 1}},
    {"task.Channel", {"trySend", true, false, false, 1, 1, kNkTypeBool, false, false, {"val"}, 1}},
    {"task.Channel", {"sendTimeout", true, false, false, 2, 2, kNkTypeBool, false, false, {"val", "seconds"}, 2}},
    {"task.Channel", {"recv", true, false, false, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {"task.Channel", {"tryRecv", true, false, false, 0, 0, kNkTypeInvalid, false, false, {}, 0}},
    {"task.Channel", {"recvTimeout", true, false, false, 1, 1, kNkTypeInvalid, false, false, {"seconds"}, 1}},
    {"task.Channel", {"close", true, false, false, 0, 0, kNkTypeVoid, false, false, {}, 0}},
    {"task.Channel", {"isClosed", true, false, false, 0, 0, kNkTypeBool, false, false, {}, 0}},
    {"task.Mutex", {"withLock", true, false, false, 1, 1, kNkTypeInvalid, false, false, {"cb"}, 1}},
    {"ffi.Lib", {"close", true, false, false, 0, 0, kNkTypeVoid, false, false, {}, 0}},
    {"ffi.Lib", {"bind", true, false, false, 1, 1, kNkTypeInvalid, false, false, {"symbol"}, 1}},
    {"ffi.Callback", {"close", true, false, false, 0, 0, kNkTypeVoid, false, false, {}, 0}},
};

} // namespace

NkTypeId lookupNkBuiltinScalarType(keel::StringRef name) noexcept
{
    if (name == "bool") return kNkTypeBool;
    if (name == "str")  return kNkTypeStr;
    if (name == "i8")   return kNkTypeI8;
    if (name == "i16")  return kNkTypeI16;
    if (name == "i32")  return kNkTypeI32;
    if (name == "i64")  return kNkTypeI64;
    if (name == "u8")   return kNkTypeU8;
    if (name == "u16")  return kNkTypeU16;
    if (name == "u32")  return kNkTypeU32;
    if (name == "u64")  return kNkTypeU64;
    if (name == "f32")  return kNkTypeF32;
    if (name == "f64")  return kNkTypeF64;
    if (name == "c32")  return kNkTypeC32;
    if (name == "c64")  return kNkTypeC64;
    if (name == "any")  return kNkTypeAny;
    if (name == "none") return kNkTypeNone;
    if (name == "Error") return kNkTypeErrorStruct;
    return kNkTypeInvalid;
}

bool isNkBuiltinTypeName(keel::StringRef name) noexcept
{
    if (lookupNkBuiltinScalarType(name) != kNkTypeInvalid) return true;
    return name == "mat" || name == "list" || name == "dict" || name == "range"
        || name == "iter" || name == "ref" || name == "box" || name == "opt" || name == "fn";
}

const NkBuiltinConstSpec *findNkPreludeConst(keel::StringRef name) noexcept
{
    for (const auto &c : kPreludeConsts) {
        if (c.name == name) return &c;
    }
    return nullptr;
}

const NkBuiltinFnSpec *findNkPreludeFn(keel::StringRef name) noexcept
{
    for (const auto &f : kPreludeFns) {
        if (f.name == name) return &f;
    }
    return nullptr;
}

bool isNkStdModuleName(keel::StringRef name) noexcept
{
    static constexpr keel::StringRef kMods[] = {
        "dsp", "signal", "linalg", "ode", "optim", "plot", "io", "json", "bin", "ui", "task", "ffi",
    };
    for (keel::StringRef m : kMods) {
        if (m == name) return true;
    }
    return false;
}

const NkBuiltinFnSpec *findNkStdModuleFn(keel::StringRef modName, keel::StringRef fnName) noexcept
{
    for (const auto &e : kStdModFns) {
        if (e.mod == modName && e.spec.name == fnName) return &e.spec;
    }
    return nullptr;
}

bool isNkStdModuleType(keel::StringRef modName, keel::StringRef typeName) noexcept
{
    if (modName == "io") return typeName == "File";
    if (modName == "ui") return typeName == "Canvas" || typeName == "Rect";
    if (modName == "task") return typeName == "Handle" || typeName == "Channel" || typeName == "Mutex";
    if (modName == "ffi") return typeName == "Lib" || typeName == "Ptr" || typeName == "CPtr" || typeName == "Callback";
    return false;
}

const NkBuiltinConstSpec *findNkStdModuleConst(keel::StringRef modName, keel::StringRef name) noexcept
{
    static constexpr NkBuiltinConstSpec kFfiNull{"null", kNkTypeInvalid, 0.0};
    if (modName == "ffi" && name == "null") return &kFfiNull;
    return nullptr;
}

const NkStdMethodSpec *findNkCoreMethod(NkSemTypeKind ownerKind, keel::StringRef methodName,
                                        bool isStatic) noexcept
{
    for (const auto &e : kCoreMethods) {
        if (e.owner == ownerKind && e.isStatic == isStatic && e.spec.name == methodName)
            return &e.spec;
    }
    return nullptr;
}

const NkStdMethodSpec *findNkHandleMethod(keel::StringRef handleTag, keel::StringRef methodName) noexcept
{
    for (const auto &e : kHandleMethods) {
        if (e.tag == handleTag && e.spec.name == methodName)
            return &e.spec;
    }
    return nullptr;
}

} // namespace numkit
