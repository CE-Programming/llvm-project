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

struct ByteShiftInfo {
  Register Src;
  int64_t Shift;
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

// Consecutive factors appear in closed forms of counting loops. When N is
// a byte, N * (N - 1) fits in a word. Truncating the second factor is safe
// even when N is zero, because the product is zero either way.
static bool
matchConsecutiveProduct(MachineInstr &MI, MachineRegisterInfo &MRI,
                        const Z80Subtarget &STI, GISelValueTracking &VT,
                        std::function<void(MachineIRBuilder &)> &MatchInfo) {
  Register Dst = MI.getOperand(0).getReg();
  LLT Ty = MRI.getType(Dst), Word = LLT::scalar(16), Byte = LLT::scalar(8);
  if (!STI.has24BitEZ80Ops() || !z80UseWideByteMultiply() || !Ty.isScalar() ||
      Ty.getSizeInBits() <= 16 || Ty.getSizeInBits() > 24)
    return false;

  Register A = MI.getOperand(1).getReg(), B = MI.getOperand(2).getReg();
  Register X, Y;
  if (!mi_match(A, MRI, m_GZExt(m_Reg(X))) || MRI.getType(X) != Word ||
      !mi_match(B, MRI, m_GZExt(m_Reg(Y))) || MRI.getType(Y) != Word)
    return false;

  auto Split = [&](Register R) -> std::pair<Register, int64_t> {
    Register Base;
    int64_t K;
    if (mi_match(R, MRI, m_GAdd(m_Reg(Base), m_ICst(K))))
      return {Base, K};
    return {R, 0};
  };
  auto [BaseX, KX] = Split(X);
  auto [BaseY, KY] = Split(Y);
  if (BaseX != BaseY || std::abs(KX - KY) != 1 ||
      VT.getKnownBits(BaseX).countMaxActiveBits() > 8)
    return false;
  // A non-positive offset cannot increase the maximum. If it can cause
  // underflow, require the larger factor's extension to rule that out.
  int64_t K = std::max(KX, KY);
  if (K > 0 ||
      (K < 0 &&
       !MRI.getVRegDef(KX > KY ? A : B)->getFlag(MachineInstr::NonNeg)))
    return false;
  MatchInfo = [=, &MI](MachineIRBuilder &Builder) {
    Builder.setInstrAndDebugLoc(MI);
    auto L = Builder.buildZExt(Word, Builder.buildTrunc(Byte, X));
    auto R = Builder.buildZExt(Word, Builder.buildTrunc(Byte, Y));
    Builder.buildZExt(Dst, Builder.buildMul(Word, L, R));
  };
  return true;
}

static bool matchWordShift(MachineInstr &MI, MachineRegisterInfo &MRI,
                           const Z80Subtarget &STI, GISelValueTracking &VT,
                           std::function<void(MachineIRBuilder &)> &MatchInfo) {
  Register Dst = MI.getOperand(0).getReg();
  LLT Ty = MRI.getType(Dst);
  if (!STI.has24BitEZ80Ops() || Ty != LLT::scalar(16))
    return false;
  Register Wide = MI.getOperand(1).getReg();
  if (!MRI.hasOneNonDBGUse(Wide))
    return false;
  Register X, Amt;
  LLT WideTy = MRI.getType(Wide);
  if (!WideTy.isScalar() || WideTy.getSizeInBits() <= 16 ||
      WideTy.getSizeInBits() > 24)
    return false;
  int64_t K;
  if (WideTy != LLT::scalar(24) &&
      mi_match(Wide, MRI, m_GLShr(m_Reg(X), m_ICst(K))) &&
      MRI.getVRegDef(X)->getOpcode() == TargetOpcode::G_MUL) {
    // When only a word of the shifted product is needed, the upper bits
    // introduced by widening the multiply cannot reach the result.
    if (K < 1 || K > int64_t(WideTy.getSizeInBits()) - 16)
      return false;
    MatchInfo = [=, &MI](MachineIRBuilder &B) {
      B.setInstrAndDebugLoc(MI);
      LLT Native = LLT::scalar(24);
      auto Product = B.buildAnyExt(Native, X);
      auto Shift = B.buildConstant(LLT::scalar(8), K);
      B.buildTrunc(Dst, B.buildLShr(Native, Product, Shift));
    };
    return true;
  }
  // Undo integer promotion only when the shift is defined at word width
  // and the extension supplies the same fill bits as the narrow shift.
  unsigned Opc = MRI.getVRegDef(Wide)->getOpcode();
  if (!(mi_match(Wide, MRI, m_GLShr(m_GZExt(m_Reg(X)), m_Reg(Amt))) ||
        mi_match(Wide, MRI, m_GAShr(m_GSExt(m_Reg(X)), m_Reg(Amt))) ||
        mi_match(Wide, MRI, m_GShl(m_GZExt(m_Reg(X)), m_Reg(Amt)))) ||
      MRI.getType(X) != Ty || VT.getKnownBits(Amt).countMaxActiveBits() > 4)
    return false;
  MatchInfo = [=, &MI](MachineIRBuilder &B) {
    B.setInstrAndDebugLoc(MI);
    B.buildInstr(Opc, {Dst}, {X, Amt});
  };
  return true;
}

// Keep disjoint single-bit ORs available for SET instead of adding a
// constant held in another register pair.
static bool preferBitSet(MachineInstr &MI, MachineRegisterInfo &MRI,
                         const Z80Subtarget &STI) {
  if (!STI.has24BitEZ80Ops() || !z80UseConstantBitwise() ||
      MRI.getType(MI.getOperand(0).getReg()) != LLT::scalar(16))
    return false;
  for (unsigned Idx : {1, 2})
    if (auto K = getIConstantVRegVal(MI.getOperand(Idx).getReg(), MRI))
      return K->isPowerOf2();
  return false;
}

// Select between the original word and a single INC or SET. Materializing
// a boolean as a word and then shifting it can otherwise require two calls.
static bool
matchConditionalWordOp(MachineInstr &MI, MachineRegisterInfo &MRI,
                       const Z80Subtarget &STI,
                       std::function<void(MachineIRBuilder &)> &MatchInfo) {
  Register Dst = MI.getOperand(0).getReg();
  LLT Ty = MRI.getType(Dst);
  if (!STI.has24BitEZ80Ops() || Ty != LLT::scalar(16))
    return false;

  unsigned Opc = MI.getOpcode();
  Register Base, Cond;
  int64_t Bit = 0;
  auto Bool = m_OneNonDBGUse(m_GZExt(m_Reg(Cond)));
  if (Opc == TargetOpcode::G_ADD) {
    if (!z80UseNativeWordArithmetic() ||
        !mi_match(Dst, MRI, m_GAdd(m_Reg(Base), Bool)))
      return false;
  } else {
    auto Shift = m_OneNonDBGUse(m_GShl(Bool, m_ICst(Bit)));
    if (!z80UseConstantBitwise() ||
        !mi_match(Dst, MRI, m_GOr(m_Reg(Base), Shift)) || Bit < 1 || Bit >= 16)
      return false;
  }
  // A constant base folds the update into another constant. In particular,
  // select C, K+1, K becomes K + zext C again in the generic combiner.
  if (MRI.getType(Cond) != LLT::scalar(1) ||
      getIConstantVRegValWithLookThrough(Base, MRI))
    return false;

  MatchInfo = [=, &MI](MachineIRBuilder &B) {
    B.setInstrAndDebugLoc(MI);
    auto Mask = B.buildConstant(Ty, 1 << Bit);
    auto Updated = B.buildInstr(Opc, {Ty}, {Base, Mask});
    B.buildSelect(Dst, Cond, Updated, Base);
  };
  return true;
}

static bool matchByteShift(MachineInstr &MI, MachineRegisterInfo &MRI,
                           const Z80Subtarget &STI, ByteShiftInfo &Info) {
  if (!STI.has24BitEZ80Ops() || !z80UseByteShifts())
    return false;
  Register Dst = MI.getOperand(0).getReg();
  if (MI.getOpcode() == TargetOpcode::G_LSHR) {
    // CodeGenPrepare can promote a byte shift used as an address offset.
    return MRI.getType(Dst) == LLT::scalar(24) &&
           mi_match(Dst, MRI, m_GLShr(m_GZExt(m_Reg(Info.Src)),
                                     m_ICst(Info.Shift))) &&
           MRI.getType(Info.Src) == LLT::scalar(8) && Info.Shift > 0 &&
           Info.Shift < 8;
  }

  // trunc (X ^ ((X >> K) & (255 >> K))) needs only the low byte of X.
  // Share one truncation so narrow_op can also shrink the producer of X.
  if (MRI.getType(Dst) != LLT::scalar(8) ||
      MRI.getType(MI.getOperand(1).getReg()) != LLT::scalar(24))
    return false;
  int64_t Mask;
  auto Shift = m_GLShr(m_DeferredReg(Info.Src), m_ICst(Info.Shift));
  auto Masked = m_GAnd(m_OneNonDBGUse(Shift), m_ICst(Mask));
  auto Xor = m_GXor(m_Reg(Info.Src), m_OneNonDBGUse(Masked));
  return mi_match(Dst, MRI, m_GTrunc(m_OneNonDBGUse(Xor))) &&
         Info.Shift > 0 && Info.Shift < 8 && Mask == (255 >> Info.Shift);
}

static void applyByteShift(MachineInstr &MI, MachineIRBuilder &Builder,
                           GISelChangeObserver &Observer,
                           const ByteShiftInfo &Info) {
  Builder.setInstrAndDebugLoc(MI);
  LLT Byte = LLT::scalar(8);
  Register Src = Info.Src;
  if (MI.getOpcode() == TargetOpcode::G_TRUNC)
    Src = Builder.buildTrunc(Byte, Src).getReg(0);
  auto Amt = Builder.buildConstant(Byte, Info.Shift);
  auto Shifted = Builder.buildLShr(Byte, Src, Amt);
  if (MI.getOpcode() == TargetOpcode::G_TRUNC)
    Builder.buildXor(MI.getOperand(0), Shifted, Src);
  else
    Builder.buildZExt(MI.getOperand(0), Shifted);
  Observer.erasingInstr(MI);
  MI.eraseFromParent();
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
  MachineDominatorTree *MDT =
      IsOptNone ? nullptr
                : &getAnalysis<MachineDominatorTreeWrapperPass>().getDomTree();
  CombinerInfo CInfo(/*AllowIllegalOps*/ true, /*ShouldLegalizeIllegal*/ false,
                     /*LegalizerInfo*/ nullptr, EnableOpt, F.hasOptSize(),
                     F.hasMinSize());
  Z80PreLegalizerCombinerImpl Impl(MF, CInfo, &TPC, *VT, /*CSEInfo*/ nullptr,
                                   RuleConfig, ST, MDT, LI);
  return Impl.combineMachineInstrs();
}

char Z80PreLegalizerCombiner::ID = 0;
INITIALIZE_PASS_BEGIN(Z80PreLegalizerCombiner, DEBUG_TYPE,
                      "Combine Z80 machine instrs before legalization", false,
                      false)
INITIALIZE_PASS_DEPENDENCY(TargetPassConfig)
INITIALIZE_PASS_DEPENDENCY(GISelValueTrackingAnalysisLegacy)
INITIALIZE_PASS_END(Z80PreLegalizerCombiner, DEBUG_TYPE,
                    "Combine Z80 machine instrs before legalization", false,
                    false)

FunctionPass *llvm::createZ80PreLegalizeCombiner(bool IsOptNone) {
  return new Z80PreLegalizerCombiner(IsOptNone);
}
