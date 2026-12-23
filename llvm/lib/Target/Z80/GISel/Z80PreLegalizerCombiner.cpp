//=== lib/CodeGen/GlobalISel/Z80PreLegalizerCombiner.cpp ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass does combining of machine instructions at the generic MI level,
// before the legalizer.
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80CodeGenOptions.h"
#include "Z80InstrInfo.h"
#include "Z80LegalizerInfo.h"
#include "Z80Subtarget.h"
#include "llvm/CodeGen/GlobalISel/CSEInfo.h"
#include "llvm/CodeGen/GlobalISel/Combiner.h"
#include "llvm/CodeGen/GlobalISel/CombinerHelper.h"
#include "llvm/CodeGen/GlobalISel/CombinerInfo.h"
#include "llvm/CodeGen/GlobalISel/GIMatchTableExecutorImpl.h"
#include "llvm/CodeGen/GlobalISel/GISelValueTracking.h"
#include "llvm/CodeGen/GlobalISel/MIPatternMatch.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/TargetPassConfig.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Target/TargetMachine.h"

#define DEBUG_TYPE "z80-prelegalizer-combiner"

using namespace llvm;
using namespace llvm::MIPatternMatch;

static cl::opt<bool> EnableMaskedEquality("z80-masked-equality", cl::Hidden,
                                        cl::init(true));

struct MaskedXorCompareInfo {
  Register LHS, RHS;
};

#define GET_GICOMBINER_DEPS
#include "Z80GenPreLegalizeGICombiner.inc"
#undef GET_GICOMBINER_DEPS

namespace {
#define GET_GICOMBINER_TYPES
#include "Z80GenPreLegalizeGICombiner.inc"
#undef GET_GICOMBINER_TYPES

class Z80PreLegalizerCombinerImpl : public Combiner {
protected:
  mutable CombinerHelper Helper;
  const Z80PreLegalizerCombinerImplRuleConfig &RuleConfig;
  const Z80Subtarget &STI;

public:
  Z80PreLegalizerCombinerImpl(
      MachineFunction &MF, CombinerInfo &CInfo, const TargetPassConfig *TPC,
      GISelValueTracking &VT, GISelCSEInfo *CSEInfo,
      const Z80PreLegalizerCombinerImplRuleConfig &RuleConfig,
      const Z80Subtarget &STI, MachineDominatorTree *MDT,
      const LegalizerInfo *LI);

  static const char *getName() { return "Z80PreLegalizerCombiner"; }

  bool tryCombineAll(MachineInstr &I) const override;

private:
  bool canLowerByteDivide(MachineInstr &MI) const {
    return static_cast<const Z80LegalizerInfo *>(STI.getLegalizerInfo())
        ->canLowerByteDivide(MI, *VT);
  }

#define GET_GICOMBINER_CLASS_MEMBERS
#include "Z80GenPreLegalizeGICombiner.inc"
#undef GET_GICOMBINER_CLASS_MEMBERS
};

// Dropping a tag bit before comparing an XOR with zero tests equality modulo
// 2^23. Double their wrapping difference instead: only differences 0 and
// 2^23 become zero. The selector can set the zero flag using native subtraction
// and ADC HL,HL, avoiding both XOR and one-bit right-shift helpers.
static bool matchMaskedXorCompare(MachineInstr &MI, MachineRegisterInfo &MRI,
                                  const Z80Subtarget &STI,
                                  MaskedXorCompareInfo &Info) {
  if (!EnableMaskedEquality || !STI.has24BitEZ80Ops())
    return false;
  auto Pred = CmpInst::Predicate(MI.getOperand(1).getPredicate());
  if (Pred != CmpInst::ICMP_EQ && Pred != CmpInst::ICMP_NE)
    return false;
  Register Value = MI.getOperand(2).getReg();
  Register Zero = MI.getOperand(3).getReg();
  auto C = getIConstantVRegValWithLookThrough(Zero, MRI);
  if (!C || !C->Value.isZero()) {
    std::swap(Value, Zero);
    C = getIConstantVRegValWithLookThrough(Zero, MRI);
    if (!C || !C->Value.isZero())
      return false;
  }
  if (MRI.getType(Value) != LLT::scalar(24))
    return false;
  int64_t Mask;
  return mi_match(Value, MRI,
                  m_OneUse(m_GAnd(m_OneUse(m_GXor(m_Reg(Info.LHS),
                                                 m_Reg(Info.RHS))),
                                   m_ICst(Mask)))) &&
         Mask == 0x7FFFFF;
}

static void applyMaskedXorCompare(MachineInstr &MI, MachineIRBuilder &Builder,
                                  GISelChangeObserver &Observer,
                                  const MaskedXorCompareInfo &Info) {
  Builder.setInstrAndDebugLoc(MI);
  auto One = Builder.buildConstant(LLT::scalar(8), 1);
  auto Difference = Builder.buildSub(LLT::scalar(24), Info.LHS, Info.RHS);
  auto Doubled = Builder.buildShl(LLT::scalar(24), Difference, One);
  auto Zero = Builder.buildConstant(LLT::scalar(24), 0);
  Builder.buildICmp(CmpInst::Predicate(MI.getOperand(1).getPredicate()),
                    MI.getOperand(0), Doubled, Zero);
  Observer.erasingInstr(MI);
  MI.eraseFromParent();
}

// Narrow wide multiplies whose operands fit in bytes, or consecutive factors
// from counting-loop closed forms where N fits in a byte. When N is zero,
// truncating the smaller factor is safe because the product is zero either way.
static bool matchByteProduct(MachineInstr &MI, MachineRegisterInfo &MRI, const Z80Subtarget &STI,
                             GISelValueTracking &VT, std::function<void(MachineIRBuilder &)> &MatchInfo) {
  if (!STI.hasZ180Ops() || !z80UseWideByteMultiply())
    return false;

  Register Dst = MI.getOperand(0).getReg();
  LLT Ty = MRI.getType(Dst);
  if (!Ty.isScalar() || Ty.getSizeInBits() < 16)
    return false;

  LLT Byte = LLT::scalar(8);
  LLT Word = LLT::scalar(16);
  LLT MulTy = Word;
  if (Ty.getSizeInBits() >= 24 && STI.has24BitEZ80Ops())
    MulTy = LLT::scalar(24);

  auto BuildByteMul = [=, &MI](Register LHS, Register RHS) {
    return [=, &MI](MachineIRBuilder &B) {
      B.setInstrAndDebugLoc(MI);

      auto L = B.buildZExt(MulTy, B.buildTrunc(Byte, LHS));
      auto R = B.buildZExt(MulTy, B.buildTrunc(Byte, RHS));

      if (Ty == MulTy)
        B.buildMul(Dst, L, R);
      else
        B.buildZExt(Dst, B.buildMul(MulTy, L, R));
    };
  };

  Register A = MI.getOperand(1).getReg();
  Register B = MI.getOperand(2).getReg();

  bool AIsByte = VT.getKnownBits(A).countMaxActiveBits() <= 8;
  bool BIsByte = VT.getKnownBits(B).countMaxActiveBits() <= 8;
  if (AIsByte && BIsByte) {
    if (Ty == MulTy)
      return false;

    MatchInfo = BuildByteMul(A, B);
    return true;
  }

  Register X = A;
  Register Y = B;
  bool HasZExt = false;
  if (mi_match(A, MRI, m_GZExt(m_Reg(X))) && mi_match(B, MRI, m_GZExt(m_Reg(Y))) &&
      MRI.getType(X).getSizeInBits() > 8 && MRI.getType(Y).getSizeInBits() > 8) {
    HasZExt = true;
  } else {
    X = A;
    Y = B;
  }

  auto Split = [&](Register R) -> std::pair<Register, int64_t> {
    Register Base;
    int64_t K;
    if (mi_match(R, MRI, m_GAdd(m_Reg(Base), m_ICst(K))))
      return {Base, K};
    return {R, 0};
  };

  auto [BaseX, KX] = Split(X);
  auto [BaseY, KY] = Split(Y);
  if (BaseX != BaseY)
    return false;

  if (KX < KY) {
    std::swap(A, B);
    std::swap(X, Y);
    std::swap(KX, KY);
  }

  if (KX > 0 || uint64_t(KX) - uint64_t(KY) != 1 ||
      VT.getKnownBits(BaseX).countMaxActiveBits() > 8)
    return false;

  // A non-positive offset cannot increase the maximum. If it can cause
  // underflow, require a factor to be known non-negative to rule that out.
  if (KX < 0) {
    bool NonNeg =
        (HasZExt && (MRI.getVRegDef(A)->getFlag(MachineInstr::NonNeg) ||
                     MRI.getVRegDef(B)->getFlag(MachineInstr::NonNeg))) ||
        VT.getKnownBits(X).isNonNegative() || VT.getKnownBits(Y).isNonNegative();
    if (!NonNeg)
      return false;
  }

  MatchInfo = BuildByteMul(X, Y);
  return true;
}

static bool matchWordShift(MachineInstr &MI, MachineRegisterInfo &MRI, const Z80Subtarget &STI,
                           GISelValueTracking &VT, std::function<void(MachineIRBuilder &)> &MatchInfo) {
  Register Dst = MI.getOperand(0).getReg();
  LLT Ty = MRI.getType(Dst);
  if (!Ty.isScalar())
    return false;

  unsigned Bits = Ty.getSizeInBits();
  if (Bits != 16 && !(Bits == 24 && STI.has24BitEZ80Ops()))
    return false;

  Register Wide = MI.getOperand(1).getReg();
  if (!MRI.hasOneNonDBGUse(Wide))
    return false;

  LLT WideTy = MRI.getType(Wide);
  if (!WideTy.isScalar() || WideTy.getSizeInBits() <= Bits)
    return false;

  unsigned Opc = MRI.getVRegDef(Wide)->getOpcode();
  Register X, Amt;

  // Undo integer promotion only when the shift is defined at word width
  // and the extension supplies the same fill bits as the narrow shift.
  if ((mi_match(Wide, MRI, m_GLShr(m_GZExt(m_Reg(X)), m_Reg(Amt))) ||
       mi_match(Wide, MRI, m_GAShr(m_GSExt(m_Reg(X)), m_Reg(Amt)))) &&
      MRI.getType(X) == Ty && VT.getKnownBits(Amt).getMaxValue().ult(Bits)) {
    MatchInfo = [=, &MI](MachineIRBuilder &B) {
      B.setInstrAndDebugLoc(MI);
      B.buildInstr(Opc, {Dst}, {X, Amt});
    };
    return true;
  }

  if (mi_match(Wide, MRI, m_GShl(m_Reg(X), m_Reg(Amt))) &&
      VT.getKnownBits(Amt).getMaxValue().ult(Bits)) {
    MatchInfo = [=, &MI](MachineIRBuilder &B) {
      B.setInstrAndDebugLoc(MI);
      B.buildShl(Dst, B.buildTrunc(Ty, X), Amt);
    };
    return true;
  }

  // When only a word of a right-shifted odd-width value is needed, the upper
  // bits introduced by widening to 24 bits cannot reach the result.
  if (STI.has24BitEZ80Ops() && Bits == 16 && WideTy.getSizeInBits() < 24 &&
      (mi_match(Wide, MRI, m_GLShr(m_Reg(X), m_Reg(Amt))) ||
       mi_match(Wide, MRI, m_GAShr(m_Reg(X), m_Reg(Amt)))) &&
      VT.getKnownBits(Amt).getMaxValue().ule(WideTy.getSizeInBits() - 16)) {
    MatchInfo = [=, &MI](MachineIRBuilder &B) {
      B.setInstrAndDebugLoc(MI);
      LLT Native = LLT::scalar(24);
      B.buildTrunc(Dst, B.buildLShr(Native, B.buildAnyExt(Native, X), Amt));
    };
    return true;
  }

  return false;
}

// Keep disjoint single-bit ORs available for SET instead of adding a constant
// held in another register pair. Leave bit 0 for INC.
static bool preferBitSet(MachineInstr &MI, MachineRegisterInfo &MRI, const Z80Subtarget &STI) {
  LLT Ty = MRI.getType(MI.getOperand(0).getReg());
  if (!Ty.isScalar())
    return false;

  unsigned Size = Ty.getSizeInBits();
  if (Size != 8 && Size != 16 && !(Size == 24 && STI.is24Bit()))
    return false;

  for (unsigned Idx : {1, 2})
    if (auto K = getIConstantVRegValWithLookThrough(MI.getOperand(Idx).getReg(), MRI))
      return K->Value.isPowerOf2() && K->Value.ugt(1) && K->Value.getActiveBits() <= 16;

  return false;
}

// Select between the original value and a single INC, DEC, or SET.
// Materializing a boolean as a word and then shifting it can otherwise
// require two calls.
static bool matchConditionalWordOp(MachineInstr &MI, MachineRegisterInfo &MRI, const Z80Subtarget &STI,
                                   std::function<void(MachineIRBuilder &)> &MatchInfo) {
  Register Dst = MI.getOperand(0).getReg();
  LLT Ty = MRI.getType(Dst);
  if (!Ty.isScalar())
    return false;

  unsigned Size = Ty.getSizeInBits();
  unsigned Opc = MI.getOpcode();
  bool IsWord = Size == 16 || (Size == 24 && STI.is24Bit());
  if (!IsWord && !(Opc == TargetOpcode::G_OR && Size == 8))
    return false;

  Register Base, Cond;
  int64_t Imm = 0;
  auto CondS1 = m_all_of(m_Reg(Cond), m_SpecificType(LLT::scalar(1)));
  auto ZExt = m_OneNonDBGUse(m_GZExt(CondS1));
  auto SExt = m_OneNonDBGUse(m_GSExt(CondS1));

  if (Opc == TargetOpcode::G_OR) {
    int64_t Bit = 0;
    auto Shift = m_OneNonDBGUse(m_GShl(ZExt, m_ICst(Bit)));
    int64_t MinBit = Size == 8 ? 3 : 0;
    int64_t MaxBit = Size == 8 ? 8 : 16;

    if ((Size == 8 || !mi_match(Dst, MRI, m_GOr(m_Reg(Base), ZExt))) &&
        (!mi_match(Dst, MRI, m_GOr(m_Reg(Base), Shift)) || Bit < MinBit || Bit >= MaxBit))
      return false;

    Imm = int64_t(1) << Bit;
  } else if (Opc == TargetOpcode::G_ADD) {
    if (mi_match(Dst, MRI, m_GAdd(m_Reg(Base), ZExt)))
      Imm = 1;
    else if (mi_match(Dst, MRI, m_GAdd(m_Reg(Base), SExt)))
      Imm = -1;
    else
      return false;
  } else {
    if (mi_match(Dst, MRI, m_GSub(m_Reg(Base), ZExt)))
      Imm = -1;
    else if (mi_match(Dst, MRI, m_GSub(m_Reg(Base), SExt)))
      Imm = 1;
    else
      return false;

    Opc = TargetOpcode::G_ADD;
  }

  // A constant base folds the update into another constant. In particular,
  // select C, K+1, K becomes K + zext C again in the generic combiner.
  if (getIConstantVRegValWithLookThrough(Base, MRI))
    return false;

  MatchInfo = [=, &MI](MachineIRBuilder &B) {
    B.setInstrAndDebugLoc(MI);
    auto K = B.buildConstant(Ty, Imm);
    auto Updated = B.buildInstr(Opc, {Ty}, {Base, K});
    B.buildSelect(Dst, Cond, Updated, Base);
  };
  return true;
}

static bool isInlineByteLShr(int64_t Shift, const Z80Subtarget &STI) {
  return Shift > 0 && Shift < 8 && (Shift <= 2 || STI.has24BitEZ80Ops());
}

// lshr (zext i8 X), K -> zext (lshr i8 X, K)
static bool matchNarrowZExtLShr(MachineInstr &MI, MachineRegisterInfo &MRI, const Z80Subtarget &STI,
                                std::function<void(MachineIRBuilder &)> &MatchInfo) {
  Register Dst = MI.getOperand(0).getReg();
  LLT DstTy = MRI.getType(Dst);
  LLT Byte = LLT::scalar(8);
  if (!DstTy.isScalar() || DstTy.getSizeInBits() <= 8)
    return false;

  Register Src;
  int64_t Shift;
  if (!mi_match(Dst, MRI, m_GLShr(m_GZExt(m_Reg(Src)), m_ICst(Shift))))
    return false;
  if (MRI.getType(Src) != Byte || !isInlineByteLShr(Shift, STI))
    return false;

  MatchInfo = [=, &MI](MachineIRBuilder &B) {
    B.setInstrAndDebugLoc(MI);
    auto Amt = B.buildConstant(Byte, Shift);
    B.buildZExt(Dst, B.buildLShr(Byte, Src, Amt));
  };
  return true;
}

// narrow masked right shifts whose bits come solely from the low byte of X:
//   (X >> K) & M        -> zext ((trunc X >> K) & M)
//   trunc(X >> K) & M   -> (trunc X >> K) & M
static bool matchNarrowMaskedRShr(MachineInstr &MI, MachineRegisterInfo &MRI, const Z80Subtarget &STI,
                                  std::function<void(MachineIRBuilder &)> &MatchInfo) {
  Register Dst = MI.getOperand(0).getReg();
  LLT DstTy = MRI.getType(Dst);
  LLT Byte = LLT::scalar(8);
  if (!DstTy.isScalar() || DstTy.getSizeInBits() < 8)
    return false;

  Register LHS;
  int64_t Mask;
  if (!mi_match(Dst, MRI, m_GAnd(m_Reg(LHS), m_ICst(Mask))) || Mask <= 0)
    return false;

  Register ShiftReg = LHS;
  if (DstTy == Byte && !mi_match(LHS, MRI, m_OneNonDBGUse(m_GTrunc(m_Reg(ShiftReg)))))
    return false;

  Register Src;
  int64_t Shift;
  auto RShr = m_any_of(m_GLShr(m_Reg(Src), m_ICst(Shift)), m_GAShr(m_Reg(Src), m_ICst(Shift)));
  if (!mi_match(ShiftReg, MRI, m_OneNonDBGUse(RShr)))
    return false;
  if (!isInlineByteLShr(Shift, STI) || Mask > (0xFF >> Shift))
    return false;

  MatchInfo = [=, &MI](MachineIRBuilder &B) {
    B.setInstrAndDebugLoc(MI);

    auto Res = B.buildLShr(Byte, B.buildTrunc(Byte, Src), B.buildConstant(Byte, Shift));
    if (Mask != (0xFF >> Shift))
      Res = B.buildAnd(Byte, Res, B.buildConstant(Byte, Mask));

    if (DstTy == Byte)
      B.buildCopy(Dst, Res);
    else
      B.buildZExt(Dst, Res);
  };
  return true;
}

static bool matchCombineTruncShift(MachineInstr &MI, MachineRegisterInfo &MRI,
                                   Register &SrcReg) {
  Register DstReg = MI.getOperand(0).getReg();
  LLT DstTy = MRI.getType(DstReg);
  if (DstTy != LLT::scalar(8))
    return false;
  int64_t ShiftAmt;
  if (!mi_match(DstReg, MRI,
                m_GTrunc(m_GLShr(m_Reg(SrcReg), m_ICst(ShiftAmt)))) ||
      ShiftAmt != 8)
    return false;
  LLT SrcTy = MRI.getType(SrcReg);
  return SrcTy.isScalar() && SrcTy.getSizeInBits() >= 16;
}

static void applyCombineTruncShift(MachineInstr &MI, MachineIRBuilder &Builder,
                                   GISelChangeObserver &Observer,
                                   Register SrcReg) {
  Builder.setInstrAndDebugLoc(MI);
  Builder.buildExtract(MI.getOperand(0), SrcReg, 8);

  Observer.erasingInstr(MI);
  MI.eraseFromParent();
}

static bool matchFlipSetCCCond(MachineInstr &MI, MachineRegisterInfo &MRI,
                               MachineInstr *&SetCCMI) {
  int64_t Imm;
  return mi_match(MI.getOperand(0).getReg(), MRI,
                  m_GXor(m_OneUse(m_MInstr(SetCCMI)), m_ICst(Imm))) &&
         SetCCMI->getOpcode() == Z80::SetCC && Imm;
}

static void applyFlipSetCCCond(MachineInstr &MI, MachineIRBuilder &Builder,
                               GISelChangeObserver &Observer,
                               MachineInstr &SetCCMI) {
  // Warning, SetCC has a physreg use, so don't create the SetCC at the G_XOR!
  Observer.changingInstr(SetCCMI);
  SetCCMI.getOperand(0).setReg(MI.getOperand(0).getReg());
  MachineOperand &Cond = SetCCMI.getOperand(1);
  Cond.setImm(Z80::GetOppositeBranchCondition(Z80::CondCode(Cond.getImm())));
  Observer.changedInstr(SetCCMI);

  Observer.erasingInstr(MI);
  MI.eraseFromParent();
}

#define GET_GICOMBINER_IMPL
#include "Z80GenPreLegalizeGICombiner.inc"
#undef GET_GICOMBINER_IMPL

Z80PreLegalizerCombinerImpl::Z80PreLegalizerCombinerImpl(
    MachineFunction &MF, CombinerInfo &CInfo, const TargetPassConfig *TPC,
    GISelValueTracking &VT, GISelCSEInfo *CSEInfo,
    const Z80PreLegalizerCombinerImplRuleConfig &RuleConfig,
    const Z80Subtarget &STI, MachineDominatorTree *MDT,
    const LegalizerInfo *LI)
    : Combiner(MF, CInfo, TPC, &VT, CSEInfo),
      Helper(Observer, B, /*IsPreLegalize*/ true, &VT, MDT, LI),
      RuleConfig(RuleConfig), STI(STI),
#define GET_GICOMBINER_CONSTRUCTOR_INITS
#include "Z80GenPreLegalizeGICombiner.inc"
#undef GET_GICOMBINER_CONSTRUCTOR_INITS
{
}

// Pass boilerplate
// ================

class Z80PreLegalizerCombiner : public MachineFunctionPass {
public:
  static char ID;

  Z80PreLegalizerCombiner(bool IsOptNone = false);

  StringRef getPassName() const override {
    return "Z80 Pre-Legalizer Combiner";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;

  void getAnalysisUsage(AnalysisUsage &AU) const override;
private:
  bool IsOptNone;
  Z80PreLegalizerCombinerImplRuleConfig RuleConfig;
};
} // end anonymous namespace

void Z80PreLegalizerCombiner::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.addRequired<TargetPassConfig>();
  AU.setPreservesCFG();
  getSelectionDAGFallbackAnalysisUsage(AU);
  AU.addRequired<GISelValueTrackingAnalysisLegacy>();
  AU.addPreserved<GISelValueTrackingAnalysisLegacy>();
  if (!IsOptNone) {
    AU.addRequired<MachineDominatorTreeWrapperPass>();
    AU.addPreserved<MachineDominatorTreeWrapperPass>();
  }
  AU.addRequired<GISelCSEAnalysisWrapperPass>();
  AU.addPreserved<GISelCSEAnalysisWrapperPass>();
  MachineFunctionPass::getAnalysisUsage(AU);
}

Z80PreLegalizerCombiner::Z80PreLegalizerCombiner(bool IsOptNone)
    : MachineFunctionPass(ID), IsOptNone(IsOptNone) {
  initializeZ80PreLegalizerCombinerPass(*PassRegistry::getPassRegistry());

  if (!RuleConfig.parseCommandLineOption())
    report_fatal_error("Invalid rule identifier");
}

bool Z80PreLegalizerCombiner::runOnMachineFunction(MachineFunction &MF) {
  if (MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::FailedISel))
    return false;
  auto &TPC = getAnalysis<TargetPassConfig>();
  const Z80Subtarget &ST = MF.getSubtarget<Z80Subtarget>();
  const auto *LI = ST.getLegalizerInfo();
  const Function &F = MF.getFunction();
  bool EnableOpt =
      MF.getTarget().getOptLevel() != CodeGenOptLevel::None &&
      !skipFunction(F);
  GISelValueTracking *VT =
      &getAnalysis<GISelValueTrackingAnalysisLegacy>().get(MF);
  GISelCSEAnalysisWrapper &Wrapper = getAnalysis<GISelCSEAnalysisWrapperPass>().getCSEWrapper();
  auto *CSEInfo = &Wrapper.get(TPC.getCSEConfig());
  MachineDominatorTree *MDT =
      IsOptNone ? nullptr
                : &getAnalysis<MachineDominatorTreeWrapperPass>().getDomTree();
  CombinerInfo CInfo(/*AllowIllegalOps*/ true, /*ShouldLegalizeIllegal*/ false,
                     /*LegalizerInfo*/ nullptr, EnableOpt, F.hasOptSize(),
                     F.hasMinSize());
  Z80PreLegalizerCombinerImpl Impl(MF, CInfo, &TPC, *VT, CSEInfo, RuleConfig,
                                   ST, MDT, LI);
  return Impl.combineMachineInstrs();
}

char Z80PreLegalizerCombiner::ID = 0;
INITIALIZE_PASS_BEGIN(Z80PreLegalizerCombiner, DEBUG_TYPE,
                      "Combine Z80 machine instrs before legalization", false,
                      false)
INITIALIZE_PASS_DEPENDENCY(TargetPassConfig)
INITIALIZE_PASS_DEPENDENCY(GISelValueTrackingAnalysisLegacy)
INITIALIZE_PASS_DEPENDENCY(GISelCSEAnalysisWrapperPass)
INITIALIZE_PASS_END(Z80PreLegalizerCombiner, DEBUG_TYPE,
                    "Combine Z80 machine instrs before legalization", false,
                    false)

FunctionPass *llvm::createZ80PreLegalizeCombiner(bool IsOptNone) {
  return new Z80PreLegalizerCombiner(IsOptNone);
}
