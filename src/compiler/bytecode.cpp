// src/compiler/bytecode.cpp
#include "common/bytecode.hpp"

namespace numkit {

VarRegEntry VarRegEntry::clone(keel::Allocator *alloc) const
{
    return VarRegEntry{name.clone(alloc), reg};
}

BytecodeChunk BytecodeChunk::clone(keel::Allocator *alloc) const
{
    BytecodeChunk cp;
    cp.code = code.clone(alloc);
    cp.constants = constants.clone(alloc);
    cp.strings = strings.clone(alloc);
    cp.name = name.clone(alloc);
    cp.parentFuncName = parentFuncName.clone(alloc);
    cp.numRegisters = numRegisters;
    cp.numParams = numParams;
    cp.numReturns = numReturns;
    cp.paramNames = paramNames.clone(alloc);
    cp.returnNames = returnNames.clone(alloc);
    cp.capturedRegisters = capturedRegisters.clone(alloc);
    cp.varMap = varMap.clone(alloc);
    cp.assignedVars = assignedVars.clone(alloc);
    cp.globalNames = globalNames.clone(alloc);
    cp.ownGlobalDecls = ownGlobalDecls.clone(alloc);
    cp.persistentNames = persistentNames.clone(alloc);
    cp.upvalueParamRegs = upvalueParamRegs.clone(alloc);
    cp.upvalueBoxRegs = upvalueBoxRegs.clone(alloc);
    cp.callSiteArgNames = callSiteArgNames.clone(alloc);
    cp.sourceMap = sourceMap.clone(alloc);
    cp.sourceCode = sourceCode;
    cp.sourceCodeFp = sourceCodeFp;
    cp.sourceBaseLine = sourceBaseLine;
    cp.hasBlockFusion = hasBlockFusion;
    cp.isAnonymous = isAnonymous;
    cp.narginReg = narginReg;
    cp.nargoutReg = nargoutReg;
    cp.vararginReg = vararginReg;
    cp.firstReturnReg = firstReturnReg;
    cp.mayUseInputname = mayUseInputname;
    cp.hasArgumentsBlock = hasArgumentsBlock;
    cp.hasArgumentsExtra = hasArgumentsExtra;
    cp.argumentsFixedParams = argumentsFixedParams;
    cp.argumentsExtraReg = argumentsExtraReg;
    cp.originKnown = originKnown;
    cp.originFs = originFs.clone(alloc);
    cp.originDir = originDir.clone(alloc);
    cp.originFile = originFile.clone(alloc);
    cp.fileSubfuncs = fileSubfuncs;
    return cp;
}

keel::StringRef fastBuiltinName(FastBuiltinId id) noexcept
{
    switch (id) {
    case FastBuiltinId::Abs:   return "abs";
    case FastBuiltinId::Floor: return "floor";
    case FastBuiltinId::Ceil:  return "ceil";
    case FastBuiltinId::Round: return "round";
    case FastBuiltinId::Fix:   return "fix";
    case FastBuiltinId::Sqrt:  return "sqrt";
    case FastBuiltinId::Exp:   return "exp";
    case FastBuiltinId::Log:   return "log";
    case FastBuiltinId::Log2:  return "log2";
    case FastBuiltinId::Log10: return "log10";
    case FastBuiltinId::Sin:   return "sin";
    case FastBuiltinId::Cos:   return "cos";
    case FastBuiltinId::Tan:   return "tan";
    case FastBuiltinId::Sign:  return "sign";
    case FastBuiltinId::IsNan: return "isnan";
    case FastBuiltinId::IsInf: return "isinf";
    case FastBuiltinId::Mod:   return "mod";
    case FastBuiltinId::Rem:   return "rem";
    case FastBuiltinId::Max:   return "max";
    case FastBuiltinId::Min:   return "min";
    case FastBuiltinId::Pow:   return "pow";
    case FastBuiltinId::Atan2: return "atan2";
    case FastBuiltinId::None:  return {};
    }
    return {};
}

} // namespace numkit
