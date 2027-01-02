//===- llvm/lib/Target/Z80/Z80CallLowering.cpp - Call lowering ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
/// \file
/// This file implements the lowering of LLVM calls to machine code calls for
/// GlobalISel.
//
//===----------------------------------------------------------------------===//

#include "Z80CallLowering.h"
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80CallingConv.h"
#include "Z80ISelLowering.h"
#include "Z80MachineFunctionInfo.h"
#include "Z80RegisterInfo.h"
#include "Z80Subtarget.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/CodeGen/Analysis.h"
#include "llvm/CodeGen/GlobalISel/MIPatternMatch.h"
#include "llvm/CodeGen/GlobalISel/MachineIRBuilder.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/Support/Debug.h"
#include "llvm/Target/TargetMachine.h"
using namespace llvm;
using namespace MIPatternMatch;

cl::opt<bool> ReturnSRet("z80-return-sret", cl::desc("Return sret pointers"),
                         cl::init(true), cl::Hidden);

#define DEBUG_TYPE "z80-call-lowering"

Z80CallLowering::Z80CallLowering(const Z80TargetLowering &TLI)
    : CallLowering(&TLI) {}

namespace {

struct Z80OutgoingValueHandler : public CallLowering::OutgoingValueHandler {
  Z80OutgoingValueHandler(MachineIRBuilder &MIRBuilder,
                          MachineRegisterInfo &MRI, MachineInstrBuilder &MIB)
      : OutgoingValueHandler(MIRBuilder, MRI), MIB(MIB),
        DL(MIRBuilder.getMF().getDataLayout()),
        STI(MIRBuilder.getMF().getSubtarget<Z80Subtarget>()) {
    LLT PtrTy = LLT::pointer(0, DL.getPointerSizeInBits(0));
    Register SPReg = STI.getRegisterInfo()->getStackRegister();
    SPRegCopy = MIRBuilder.buildCopy(PtrTy, SPReg).getReg(0);
  }

  Register getStackAddress(uint64_t Size, int64_t Off, MachinePointerInfo &MPO,
                           ISD::ArgFlagsTy Flags) override {
    LLT PtrTy = LLT::pointer(0, DL.getPointerSizeInBits(0));
    LLT OffTy = LLT::scalar(DL.getIndexSizeInBits(0));
    MPO = MachinePointerInfo::getStack(MIRBuilder.getMF(), Off);
    auto OffI = MIRBuilder.buildConstant(OffTy, Off);
    return MIRBuilder.buildPtrAdd(PtrTy, SPRegCopy, OffI).getReg(0);
  }

  void assignValueToReg(Register ValVReg, Register PhysReg,
                        const CCValAssign &VA) override {
    MIB.addReg(PhysReg, RegState::Implicit);
    // Form the native-width value here, before the verifier sees the
    // physical COPY. For anyext arguments insert just the low byte or word,
    // as selectCopy would otherwise do during instruction selection.
    LLT Ty = MRI.getType(ValVReg);
    if (VA.getLocInfo() == CCValAssign::AExt &&
        (Ty == LLT::scalar(8) || Ty == LLT::scalar(16)) &&
        VA.getLocVT().getSizeInBits() > Ty.getSizeInBits()) {
      const auto *RC = STI.is24Bit() ? &Z80::R24RegClass : &Z80::R16RegClass;
      int64_t Sub = Ty == LLT::scalar(16) ? Z80::sub_short : Z80::sub_low;
      auto Undef = MIRBuilder.buildInstr(TargetOpcode::IMPLICIT_DEF, {RC}, {});
      auto Arg = MIRBuilder.buildInstr(TargetOpcode::INSERT_SUBREG, {RC},
                                       {Undef, ValVReg, Sub});
      MIRBuilder.buildCopy(PhysReg, Arg);
      return;
    }
    MIRBuilder.buildCopy(PhysReg, extendRegister(ValVReg, VA));
  }

  void assignValueToAddress(Register ValVReg, Register Addr, LLT MemTy,
                            const MachinePointerInfo &MPO,
                            const CCValAssign &VA) override {
    auto MMO = MIRBuilder.getMF().getMachineMemOperand(
        MPO, MachineMemOperand::MOStore, MemTy, Align());
    MIRBuilder.buildStore(ValVReg, Addr, *MMO);
  }

  void finish(CallingConv::ID CC) {
    if (CC == CallingConv::Z80_TIFlags) {
      bool Is24Bit = STI.is24Bit();
      MVT VT = Is24Bit ? MVT::i24 : MVT::i16;
      Register FlagsReg =
          MIRBuilder
              .buildConstant(LLT(VT), STI.hasEZ80Ops() ? 0xD00080 : 0x89F0)
              .getReg(0);
      CCValAssign VA = CCValAssign::getReg(~0, VT, Is24Bit ? Z80::UIY : Z80::IY,
                                           VT, CCValAssign::Full);
      assignValueToReg(FlagsReg, VA.getLocReg(), VA);
    }
    if (MRI.use_empty(SPRegCopy))
      MRI.getVRegDef(SPRegCopy)->eraseFromParent();
  }

protected:
  MachineInstrBuilder &MIB;
  const DataLayout &DL;
  const Z80Subtarget &STI;
  Register SPRegCopy;
};

struct TailCallArgHandler : public Z80OutgoingValueHandler {
  TailCallArgHandler(MachineIRBuilder &MIRBuilder, MachineRegisterInfo &MRI,
                     MachineInstrBuilder &MIB, int FPDiff)
      : Z80OutgoingValueHandler(MIRBuilder, MRI, MIB), FPDiff(FPDiff) {}

  Register getStackAddress(uint64_t Size, int64_t Offset,
                           MachinePointerInfo &MPO,
                           ISD::ArgFlagsTy Flags) override {
    MachineFunction &MF = MIRBuilder.getMF();
    int FI = MF.getFrameInfo().CreateFixedObject(Size, FPDiff + Offset, true);
    MPO = MachinePointerInfo::getFixedStack(MF, FI);
    return MIRBuilder
        .buildFrameIndex(LLT::pointer(0, DL.getPointerSizeInBits(0)), FI)
        .getReg(0);
  }

private:
  int FPDiff;
};

struct CallArgHandler : public Z80OutgoingValueHandler {
  CallArgHandler(MachineIRBuilder &MIRBuilder, MachineRegisterInfo &MRI,
                 MachineInstrBuilder &MIB)
      : Z80OutgoingValueHandler(MIRBuilder, MRI, MIB),
        StackPushes(MIRBuilder.getInsertPt()), RegCopies(StackPushes) {}

  void assignValueToReg(Register ValVReg, Register PhysReg,
                        const CCValAssign &VA) override {
    auto SaveInsertPt = std::prev(MIRBuilder.getInsertPt());
    --StackPushes;
    MIRBuilder.setInsertPt(MIRBuilder.getMBB(), RegCopies);
    Z80OutgoingValueHandler::assignValueToReg(ValVReg, PhysReg, VA);
    ++StackPushes;
    MIRBuilder.setInsertPt(MIRBuilder.getMBB(), std::next(SaveInsertPt));
  }

  Register getStackAddress(uint64_t Size, int64_t Offset,
                           MachinePointerInfo &MPO,
                           ISD::ArgFlagsTy Flags) override {
    return Z80OutgoingValueHandler::getStackAddress(
        Size, Offset - SetupFrameAdjustment, MPO, Flags);
  }

  void assignValueToAddress(Register ValVReg, Register Addr, LLT MemTy,
                            const MachinePointerInfo &MPO,
                            const CCValAssign &VA) override {
    LLT SlotTy = LLT::scalar(DL.getIndexSizeInBits(0));
    if (VA.getLocVT().getStoreSize() != SlotTy.getSizeInBytes() ||
        !mi_match(Addr, MRI,
                  m_GPtrAdd(m_SpecificReg(SPRegCopy), m_ZeroInt()))) {
      Z80OutgoingValueHandler::assignValueToAddress(ValVReg, Addr, MemTy, MPO,
                                                    VA);
      return;
    }

    auto SaveInsertPt = std::prev(MIRBuilder.getInsertPt());
    MIRBuilder.setInsertPt(MIRBuilder.getMBB(), StackPushes);
    --StackPushes;
    if (MemTy.getSizeInBits() < SlotTy.getSizeInBits())
      ValVReg = extendRegister(ValVReg, VA);
    MachineInstr &PushI = *MIRBuilder.buildInstr(
        STI.is24Bit() ? Z80::PUSH24r : Z80::PUSH16r, {}, {ValVReg});
    constrainOperandRegClass(MIRBuilder.getMF(), *STI.getRegisterInfo(),
                             *MIRBuilder.getMRI(), *STI.getInstrInfo(),
                             *STI.getRegBankInfo(), PushI, PushI.getDesc(),
                             PushI.getOperand(0), 0);
    ++StackPushes;
    MIRBuilder.setInsertPt(MIRBuilder.getMBB(), std::next(SaveInsertPt));
    SetupFrameAdjustment += SlotTy.getSizeInBytes();
  }

  void finish(CallingConv::ID CC, uint64_t StackSz) {
    FrameSize = StackSz;
    Z80OutgoingValueHandler::finish(CC);
    MIRBuilder.setInsertPt(MIRBuilder.getMBB(), RegCopies);
  }

  unsigned getPreFrameAdjustment() const { return 0; }

  unsigned getFrameSize() const { return FrameSize; }

  unsigned getFrameTotalSize() const {
    return getPreFrameAdjustment() + getFrameSize();
  }

  unsigned getSetupFrameAdjustment() const { return SetupFrameAdjustment; }

  unsigned getDestroyFrameAdjustment() const { return 0; }

protected:
  MachineBasicBlock::iterator StackPushes, RegCopies;
  unsigned FrameSize, SetupFrameAdjustment = 0;
};

struct Z80IncomingValueHandler : public CallLowering::IncomingValueHandler {
  Z80IncomingValueHandler(MachineIRBuilder &MIRBuilder,
                          MachineRegisterInfo &MRI)
      : IncomingValueHandler(MIRBuilder, MRI),
        DL(MIRBuilder.getMF().getDataLayout()) {}

  Register getStackAddress(uint64_t Size, int64_t Offset,
                           MachinePointerInfo &MPO,
                           ISD::ArgFlagsTy Flags) override {
    auto &MFI = MIRBuilder.getMF().getFrameInfo();
    // A byval object is a writable copy owned by the callee. Marking it
    // immutable lets register allocation reload a pre-mutation value from
    // the modified argument slot instead of preserving the original load.
    int FI = MFI.CreateFixedObject(Size, Offset, !Flags.isByVal());
    MPO = MachinePointerInfo::getFixedStack(MIRBuilder.getMF(), FI);
    LLT p0 = LLT::pointer(0, DL.getPointerSizeInBits(0));
    return MIRBuilder.buildFrameIndex(p0, FI).getReg(0);
  }

  void assignValueToAddress(Register ValVReg, Register Addr, LLT MemTy,
                            const MachinePointerInfo &MPO,
                            const CCValAssign &VA) override {
    auto MMO = MIRBuilder.getMF().getMachineMemOperand(
        MPO, MachineMemOperand::MOLoad | MachineMemOperand::MOInvariant, MemTy,
        Align());
    LLT DstTy = MRI.getType(ValVReg);
    Register LoadReg = ValVReg;
    if (DstTy != MemTy)
      LoadReg = MRI.createGenericVirtualRegister(MemTy);
    MIRBuilder.buildLoad(LoadReg, Addr, *MMO);

    if (LoadReg == ValVReg)
      return;

    auto scalarizePtr = [&](Register Reg, LLT Ty) -> std::pair<Register, LLT> {
      if (!Ty.isPointer())
        return {Reg, Ty};
      LLT IntTy = LLT::scalar(Ty.getSizeInBits());
      Register IntReg = MIRBuilder.buildPtrToInt(IntTy, Reg).getReg(0);
      return {IntReg, IntTy};
    };

    if (DstTy.isPointer()) {
      LLT IntPtrTy = LLT::scalar(DstTy.getSizeInBits());
      auto [IntReg, SrcTy] = scalarizePtr(LoadReg, MemTy);
      if (TypeSize::isKnownLT(SrcTy.getSizeInBits(), IntPtrTy.getSizeInBits()))
        IntReg = MIRBuilder.buildAnyExt(IntPtrTy, IntReg).getReg(0);
      else if (TypeSize::isKnownGT(SrcTy.getSizeInBits(),
                                   IntPtrTy.getSizeInBits()))
        IntReg = MIRBuilder.buildTrunc(IntPtrTy, IntReg).getReg(0);
      MIRBuilder.buildIntToPtr(ValVReg, IntReg);
      return;
    }

    auto [CastSrcReg, CastSrcTy] = scalarizePtr(LoadReg, MemTy);
    if (TypeSize::isKnownGT(DstTy.getSizeInBits(), CastSrcTy.getSizeInBits())) {
      switch (VA.getLocInfo()) {
      case CCValAssign::SExt:
        MIRBuilder.buildSExt(ValVReg, CastSrcReg);
        break;
      case CCValAssign::ZExt:
        MIRBuilder.buildZExt(ValVReg, CastSrcReg);
        break;
      default:
        MIRBuilder.buildAnyExt(ValVReg, CastSrcReg);
        break;
      }
      return;
    }

    if (TypeSize::isKnownLT(DstTy.getSizeInBits(), CastSrcTy.getSizeInBits())) {
      MIRBuilder.buildTrunc(ValVReg, CastSrcReg);
      return;
    }

    MIRBuilder.buildCopy(ValVReg, CastSrcReg);
  }

  void assignValueToReg(Register ValVReg, Register PhysReg,
                        const CCValAssign &VA) override {
    markPhysRegUsed(PhysReg);
    LLT DstTy = MRI.getType(ValVReg);
    const auto &TRI =
        *MIRBuilder.getMF().getSubtarget<Z80Subtarget>().getRegisterInfo();
    TypeSize SrcSize = TRI.getRegSizeInBits(PhysReg, MRI);
    TypeSize DstSize = DstTy.getSizeInBits();

    if (SrcSize == DstSize) {
      MIRBuilder.buildCopy(ValVReg, PhysReg);
      return;
    }

    assert(!SrcSize.isScalable() && "physical register size should be fixed");
    Register SrcReg =
        MRI.createGenericVirtualRegister(LLT::scalar(SrcSize.getFixedValue()));
    MIRBuilder.buildCopy(SrcReg, PhysReg);

    if (DstTy.isPointer()) {
      LLT IntPtrTy = LLT::scalar(DstTy.getSizeInBits());
      Register IntReg = SrcReg;
      if (TypeSize::isKnownLT(SrcSize, IntPtrTy.getSizeInBits()))
        IntReg = MIRBuilder.buildAnyExt(IntPtrTy, SrcReg).getReg(0);
      else if (TypeSize::isKnownGT(SrcSize, IntPtrTy.getSizeInBits()))
        IntReg = MIRBuilder.buildTrunc(IntPtrTy, SrcReg).getReg(0);
      MIRBuilder.buildIntToPtr(ValVReg, IntReg);
      return;
    }

    if (TypeSize::isKnownLT(SrcSize, DstSize)) {
      switch (VA.getLocInfo()) {
      case CCValAssign::SExt:
        MIRBuilder.buildSExt(ValVReg, SrcReg);
        break;
      case CCValAssign::ZExt:
        MIRBuilder.buildZExt(ValVReg, SrcReg);
        break;
      default:
        MIRBuilder.buildAnyExt(ValVReg, SrcReg);
        break;
      }
      return;
    }

    MIRBuilder.buildTrunc(ValVReg, SrcReg);
  }

  /// How the physical register gets marked varies between formal
  /// parameters (it's a basic-block live-in), and a call instruction
  /// (it's an implicit-def of the BL).
  virtual void markPhysRegUsed(MCRegister PhysReg) = 0;

protected:
  const DataLayout &DL;
};

struct FormalArgHandler : public Z80IncomingValueHandler {
  FormalArgHandler(MachineIRBuilder &MIRBuilder, MachineRegisterInfo &MRI)
      : Z80IncomingValueHandler(MIRBuilder, MRI) {}

  void markPhysRegUsed(MCRegister PhysReg) override {
    MIRBuilder.getMRI()->addLiveIn(PhysReg);
    MIRBuilder.getMBB().addLiveIn(PhysReg);
  }
};

struct CallReturnHandler : public Z80IncomingValueHandler {
  CallReturnHandler(MachineIRBuilder &MIRBuilder, MachineRegisterInfo &MRI,
                    MachineInstrBuilder &MIB)
      : Z80IncomingValueHandler(MIRBuilder, MRI), MIB(MIB) {}

  void markPhysRegUsed(MCRegister PhysReg) override {
    MIB.addReg(PhysReg, RegState::ImplicitDefine);
  }

protected:
  MachineInstrBuilder &MIB;
};

} // end anonymous namespace

/// Return true if the calling convention is one that we can guarantee TCO for.
static bool canGuaranteeTCO(CallingConv::ID CC) {
  return CC == CallingConv::Fast;
}

/// Return true if we might ever do TCO for calls with this calling convention.
static bool mayTailCallThisCC(CallingConv::ID CC) {
  switch (CC) {
  case CallingConv::C:
  case CallingConv::Z80_Internal:
  case CallingConv::PreserveMost:
  case CallingConv::Z80_LibCall:
  case CallingConv::Z80_LibCall_AB:
  case CallingConv::Z80_LibCall_AC:
  case CallingConv::Z80_LibCall_BC:
  case CallingConv::Z80_LibCall_L:
  case CallingConv::Z80_LibCall_F:
  case CallingConv::Z80_LibCall_16:
  case CallingConv::Z80_TIFlags:
    return true;
  default:
    return canGuaranteeTCO(CC);
  }
}

bool Z80CallLowering::doCallerAndCalleePassArgsTheSameWay(
    CallLoweringInfo &Info, MachineFunction &MF,
    SmallVectorImpl<ArgInfo> &InArgs) const {
  const Function &CallerF = MF.getFunction();
  CallingConv::ID CalleeCC = Info.CallConv;
  CallingConv::ID CallerCC = CallerF.getCallingConv();

  // If the calling conventions match, then everything must be the same.
  if (CalleeCC == CallerCC)
    return true;

  IncomingValueAssigner CalleeAssigner(RetCC_Z80);
  IncomingValueAssigner CallerAssigner(RetCC_Z80);
  // Check if the caller and callee will handle arguments in the same way.
  if (!resultsCompatible(Info, MF, InArgs, CalleeAssigner, CallerAssigner))
    return false;

  // Make sure that the caller and callee preserve all of the same registers.
  const auto &TRI = *MF.getSubtarget<Z80Subtarget>().getRegisterInfo();
  const uint32_t *CallerPreserved = TRI.getCallPreservedMask(MF, CallerCC);
  const uint32_t *CalleePreserved = TRI.getCallPreservedMask(MF, CalleeCC);

  return TRI.regmaskSubsetEqual(CallerPreserved, CalleePreserved);
}

bool Z80CallLowering::areCalleeOutgoingArgsTailCallable(
    CallLoweringInfo &Info, MachineFunction &MF,
    SmallVectorImpl<ArgInfo> &OutArgs) const {
  // If there are no outgoing arguments, then we are done.
  if (OutArgs.empty())
    return true;

  const Function &CallerF = MF.getFunction();
  CallingConv::ID CalleeCC = Info.CallConv;
  CallingConv::ID CallerCC = CallerF.getCallingConv();

  // We have outgoing arguments. Make sure that we can tail call with them.
  SmallVector<CCValAssign, 16> OutLocs;
  CCState OutInfo(CalleeCC, false, MF, OutLocs, CallerF.getContext());

  OutgoingValueAssigner CalleeAssigner(CC_Z80);
  if (!determineAssignments(CalleeAssigner, OutArgs, OutInfo)) {
    LLVM_DEBUG(dbgs() << "... Could not analyze call operands.\n");
    return false;
  }

  // Make sure that they can fit on the caller's stack.
  const auto &FuncInfo = *MF.getInfo<Z80MachineFunctionInfo>();
  if (OutInfo.getStackSize() > FuncInfo.getArgFrameSize()) {
    LLVM_DEBUG(dbgs() << "... Cannot fit call operands on caller's stack.\n");
    return false;
  }

  // Verify that the parameters in callee-saved registers match.
  // TODO: Port this over to CallLowering as general code once swiftself is
  // supported.
  const auto &TRI = *MF.getSubtarget<Z80Subtarget>().getRegisterInfo();
  const uint32_t *CallerPreservedMask = TRI.getCallPreservedMask(MF, CallerCC);
  MachineRegisterInfo &MRI = MF.getRegInfo();

  for (unsigned i = 0; i < OutLocs.size(); ++i) {
    auto &ArgLoc = OutLocs[i];
    // If it's not a register, it's fine.
    if (!ArgLoc.isRegLoc()) {
      if (Info.IsVarArg) {
        // Be conservative and disallow variadic memory operands to match SDAG's
        // behaviour.
        // FIXME: If the caller's calling convention is C, then we can
        // potentially use its argument area. However, for cases like fastcc,
        // we can't do anything.
        LLVM_DEBUG(
            dbgs()
            << "... Cannot tail call vararg function with stack arguments\n");
        return false;
      }
      continue;
    }

    Register Reg = ArgLoc.getLocReg();

    // Only look at callee-saved registers.
    if (MachineOperand::clobbersPhysReg(CallerPreservedMask, Reg))
      continue;

    LLVM_DEBUG(
        dbgs()
        << "... Call has an argument passed in a callee-saved register.\n");

    // Check if it was copied from.
    ArgInfo &OutInfo = OutArgs[i];

    if (OutInfo.Regs.size() > 1) {
      LLVM_DEBUG(
          dbgs() << "... Cannot handle arguments in multiple registers.\n");
      return false;
    }

    // Check if we copy the register, walking through copies from virtual
    // registers. Note that getDefIgnoringCopies does not ignore copies from
    // physical registers.
    MachineInstr *RegDef = getDefIgnoringCopies(OutInfo.Regs[0], MRI);
    if (!RegDef || RegDef->getOpcode() != TargetOpcode::COPY) {
      LLVM_DEBUG(
          dbgs()
          << "... Parameter was not copied into a VReg, cannot tail call.\n");
      return false;
    }

    // Got a copy. Verify that it's the same as the register we want.
    Register CopyRHS = RegDef->getOperand(1).getReg();
    if (CopyRHS != Reg) {
      LLVM_DEBUG(dbgs() << "... Callee-saved register was not copied into "
                           "VReg, cannot tail call.\n");
      return false;
    }
  }

  return true;
}

bool Z80CallLowering::isEligibleForTailCallOptimization(
    MachineIRBuilder &MIRBuilder, CallLoweringInfo &Info,
    SmallVectorImpl<ArgInfo> &InArgs, SmallVectorImpl<ArgInfo> &OutArgs) const {

  // Must pass all target-independent checks in order to tail call optimize.
  if (!Info.IsTailCall)
    return false;

  const Function *CalleeF = Info.CB ? Info.CB->getCalledFunction() : nullptr;
  CallingConv::ID CalleeCC = Info.CallConv;
  MachineFunction &CallerMF = MIRBuilder.getMF();
  const Function &CallerF = CallerMF.getFunction();

  LLVM_DEBUG(dbgs() << "Attempting to lower call as tail call\n");

  if (CalleeF && CalleeF->hasFnAttribute("interrupt")) {
    LLVM_DEBUG(dbgs() << "... Cannot tail call interrupt handlers.\n");
    return false;
  }

  if (Info.SwiftErrorVReg) {
    // TODO: We should handle this.
    // Note that this is also handled by the check for no outgoing arguments.
    // Proactively disabling this though, because the swifterror handling in
    // lowerCall inserts a COPY *after* the location of the call.
    LLVM_DEBUG(dbgs() << "... Cannot handle tail calls with swifterror yet.\n");
    return false;
  }

  if (!mayTailCallThisCC(CalleeCC)) {
    LLVM_DEBUG(dbgs() << "... Calling convention cannot be tail called.\n");
    return false;
  }

  // Byval parameters hand the function a pointer directly into the stack area
  // we want to reuse during a tail call. Working around this *is* possible (see
  // X86).
  //
  // FIXME: In Z80ISelLowering, this isn't worked around. Can/should we try it?
  //
  // FIXME: Check whether the callee also has an "inreg" argument.
  //
  // When the caller has a swifterror argument, we don't want to tail call
  // because would have to move into the swifterror register before the
  // tail call.
  if (any_of(CallerF.args(), [](const Argument &A) {
        return A.hasByValAttr() || A.hasInRegAttr() || A.hasSwiftErrorAttr();
      })) {
    LLVM_DEBUG(dbgs() << "... Cannot tail call from callers with byval, "
                         "inreg, or swifterror arguments\n");
    return false;
  }

  // If we have -tailcallopt, then we're done.
  if (CallerMF.getTarget().Options.GuaranteedTailCallOpt)
    return canGuaranteeTCO(CalleeCC) && CalleeCC == CallerF.getCallingConv();

  // We don't have -tailcallopt, so we're allowed to change the ABI (sibcall).
  // Try to find cases where we can do that.

  // I want anyone implementing a new calling convention to think long and hard
  // about this assert.
  assert((!Info.IsVarArg || CalleeCC == CallingConv::C) &&
         "Unexpected variadic calling convention");

  // Verify that the incoming and outgoing arguments from the callee are
  // safe to tail call.
  if (!doCallerAndCalleePassArgsTheSameWay(Info, CallerMF, InArgs)) {
    LLVM_DEBUG(
        dbgs()
        << "... Caller and callee have incompatible calling conventions.\n");
    return false;
  }

  if (!areCalleeOutgoingArgsTailCallable(Info, CallerMF, OutArgs))
    return false;

  LLVM_DEBUG(dbgs() << "... Call is eligible for tail call optimization.\n");
  return true;
}

bool Z80CallLowering::lowerTailCall(MachineIRBuilder &MIRBuilder,
                                    CallLoweringInfo &Info,
                                    SmallVectorImpl<ArgInfo> &OutArgs) const {
  MachineFunction &MF = MIRBuilder.getMF();
  const Function &F = MF.getFunction();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const auto &STI = MF.getSubtarget<Z80Subtarget>();
  const Z80InstrInfo &TII = *STI.getInstrInfo();
  const Z80RegisterInfo &TRI = *STI.getRegisterInfo();
  const auto &FuncInfo = *MF.getInfo<Z80MachineFunctionInfo>();

  // True when we're tail calling, but without -tailcallopt.
  bool IsSibCall = !MF.getTarget().Options.GuaranteedTailCallOpt;

  MachineInstrBuilder CallSeqStart;
  if (!IsSibCall)
    CallSeqStart = MIRBuilder.buildInstr(TII.getCallFrameSetupOpcode());

  bool Is24Bit = STI.is24Bit();
  unsigned TCRetOpc = Info.Callee.isReg()
                          ? Is24Bit ? Z80::TCRETURN24r : Z80::TCRETURN16r
                      : Is24Bit ? Z80::TCRETURN24
                                : Z80::TCRETURN16;
  auto MIB = MIRBuilder.buildInstrNoInsert(TCRetOpc)
                 .add(Info.Callee)
                 .addRegMask(TRI.getCallPreservedMask(MF, Info.CallConv));

  // FPDiff is the byte offset of the call's argument area from the callee's.
  // Stores to callee stack arguments will be placed in FixedStackSlots offset
  // by this amount for a tail call. In a sibling call it must be 0 because the
  // caller will deallocate the entire stack and the callee still expects its
  // arguments to begin at SP+0.
  int FPDiff = 0;

  // This will be 0 for sibcalls, potentially nonzero for tail calls produced
  // by -tailcallopt. For sibcalls, the memory operands for the call are
  // already available in the caller's incoming argument space.
  unsigned NumBytes = 0;
  OutgoingValueAssigner CalleeAssigner(CC_Z80);
  if (!IsSibCall) {
    // We aren't sibcalling, so we need to compute FPDiff. We need to do this
    // before handling assignments, because FPDiff must be known for memory
    // arguments.
    unsigned NumReusableBytes = FuncInfo.getArgFrameSize();
    SmallVector<CCValAssign, 16> OutLocs;
    CCState OutInfo(Info.CallConv, false, MF, OutLocs, F.getContext());

    if (!determineAssignments(CalleeAssigner, OutArgs, OutInfo))
      return false;

    // FPDiff will be negative if this tail call requires more space than we
    // would automatically have in our incoming argument space. Positive if we
    // actually shrink the stack.
    FPDiff = NumReusableBytes - NumBytes;
  }

  // Do the actual argument marshalling.
  TailCallArgHandler Handler(MIRBuilder, MRI, MIB, FPDiff);
  if (!determineAndHandleAssignments(Handler, CalleeAssigner, OutArgs,
                                     MIRBuilder, Info.CallConv, Info.IsVarArg))
    return false;
  Handler.finish(Info.CallConv);

  // If we have -tailcallopt, we need to adjust the stack. We'll do the call
  // sequence start and end here.
  if (!IsSibCall) {
    MIB->getOperand(1).setImm(FPDiff);
    CallSeqStart.addImm(NumBytes).addImm(0);
    // End the call sequence *before* emitting the call. Normally, we would
    // tidy the frame up after the call. However, here, we've laid out the
    // parameters so that when SP is reset, they will be in the correct
    // location.
    MIRBuilder.buildInstr(TII.getCallFrameDestroyOpcode())
        .addImm(NumBytes)
        .addImm(0);
  }

  // Now we can add the actual call instruction to the correct basic block.
  MIRBuilder.insertInstr(MIB);

  // If Callee is a reg, since it is used by a target specific instruction,
  // it must have a register class matching the constraint of that instruction.
  if (Info.Callee.isReg())
    constrainOperandRegClass(MF, TRI, MRI, TII,
                             *MF.getSubtarget().getRegBankInfo(), *MIB,
                             MIB->getDesc(), Info.Callee, 0);

  MF.getFrameInfo().setHasTailCall();
  Info.LoweredTailCall = true;
  return true;
}

bool Z80CallLowering::lowerCall(MachineIRBuilder &MIRBuilder,
                                CallLoweringInfo &Info) const {
  return lowerCallImpl(MIRBuilder, Info, Z80::COND_INVALID);
}

bool Z80CallLowering::lowerConditionalCall(MachineIRBuilder &MIRBuilder,
                                           CallLoweringInfo &Info,
                                           unsigned Cond) const {
  assert(Cond <= Z80::LAST_VALID_COND && "Invalid condition");
  return lowerCallImpl(MIRBuilder, Info, Cond);
}

bool Z80CallLowering::lowerCallImpl(MachineIRBuilder &MIRBuilder,
                                    CallLoweringInfo &Info,
                                    unsigned Cond) const {
  MachineFunction &MF = MIRBuilder.getMF();
  const Function &F = MF.getFunction();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const DataLayout &DL = F.getParent()->getDataLayout();
  const auto &STI = MF.getSubtarget<Z80Subtarget>();
  const Z80InstrInfo &TII = *STI.getInstrInfo();
  const Z80FrameLowering &TFI = *STI.getFrameLowering();
  const Z80RegisterInfo &TRI = *STI.getRegisterInfo();

  // Look through bitcasts of the callee.
  while (Info.Callee.isReg()) {
    if (MachineInstr *MI = MRI.getVRegDef(Info.Callee.getReg())) {
      switch (MI->getOpcode()) {
      case TargetOpcode::COPY:
      case TargetOpcode::G_GLOBAL_VALUE:
      case TargetOpcode::G_INTTOPTR:
      case TargetOpcode::G_CONSTANT:
        const MachineOperand CalleeMO = MI->getOperand(1);
        // Don't look through to physical registers.
        if (!CalleeMO.isReg() ||
            Register::isVirtualRegister(CalleeMO.getReg())) {
          Info.Callee = CalleeMO;
          continue;
        }
      }
    }
    break;
  }

  SmallVector<ArgInfo, 8> OutArgs;
  for (const auto &OrigArg : Info.OrigArgs) {
    if (OrigArg.Regs.size() > 1)
      return false;
    splitToValueTypes(OrigArg, OutArgs, DL, Info.CallConv);
  }

  SmallVector<ArgInfo, 8> InArgs;
  if (!Info.OrigRet.Ty->isVoidTy())
    splitToValueTypes(Info.OrigRet, InArgs, DL, Info.CallConv);

  bool IsConditional = Cond != Z80::COND_INVALID;
  bool CanTailCallOpt =
      !IsConditional &&
      isEligibleForTailCallOptimization(MIRBuilder, Info, InArgs, OutArgs);

  // We must emit a tail call if we have musttail.
  if (Info.IsMustTailCall && !CanTailCallOpt) {
    // There are types of incoming/outgoing arguments we can't handle yet, so
    // it doesn't make sense to actually die here like in ISelLowering. Instead,
    // fall back to SelectionDAG and let it try to handle this.
    LLVM_DEBUG(dbgs() << "Failed to lower musttail call as tail call\n");
    return false;
  }

  if (CanTailCallOpt)
    return lowerTailCall(MIRBuilder, Info, OutArgs);

  auto CallSeqStart = MIRBuilder.buildInstr(TII.getCallFrameSetupOpcode());

  // Create a temporarily-floating call instruction so we can add the implicit
  // uses of arg registers.
  bool Is24Bit = STI.is24Bit();
  assert((!IsConditional || !Info.Callee.isReg()) &&
         "Conditional indirect calls are unsupported");
  unsigned CallOpc = Info.Callee.isReg() ? Is24Bit ? Z80::CALL24r : Z80::CALL16r
                     : IsConditional ? Is24Bit ? Z80::CALL24CC : Z80::CALL16CC
                     : Is24Bit       ? Z80::CALL24
                                     : Z80::CALL16;

  auto MIB = MIRBuilder.buildInstrNoInsert(CallOpc).add(Info.Callee);
  if (IsConditional)
    MIB.addImm(Cond);
  MIB.addRegMask(TRI.getCallPreservedMask(MF, Info.CallConv));

  OutgoingValueAssigner Assigner(CC_Z80);
  // Do the actual argument marshalling.
  CallArgHandler Handler(MIRBuilder, MRI, MIB);
  if (!determineAndHandleAssignments(Handler, Assigner, OutArgs, MIRBuilder,
                                     Info.CallConv, Info.IsVarArg))
    return false;
  Handler.finish(Info.CallConv, Assigner.StackSize);

  // Now we can add the actual call instruction to the correct basic block.
  MIRBuilder.insertInstr(MIB);

  // If Callee is a reg, since it is used by a target specific
  // instruction, it must have a register class matching the
  // constraint of that instruction.
  if (Info.Callee.isReg())
    constrainOperandRegClass(MF, TRI, MRI, TII,
                             *MF.getSubtarget().getRegBankInfo(), *MIB,
                             MIB->getDesc(), Info.Callee, 0);

  // Finally we can copy the returned value back into its virtual-register. In
  // symmetry with the arguments, the physical register must be an
  // implicit-define of the call instruction.

  if (!InArgs.empty()) {
    OutgoingValueAssigner Assigner(RetCC_Z80);
    CallReturnHandler Handler(MIRBuilder, MRI, MIB);
    if (!determineAndHandleAssignments(Handler, Assigner, InArgs, MIRBuilder,
                                       Info.CallConv, Info.IsVarArg))
      return false;
  }

  CallSeqStart.addImm(Handler.getFrameSize())
      .addImm(Handler.getPreFrameAdjustment())
      .addImm(Handler.getSetupFrameAdjustment());

  auto CallSeqEnd = MIRBuilder.buildInstr(TII.getCallFrameDestroyOpcode())
                        .addImm(Handler.getFrameTotalSize())
                        .addImm(Handler.getDestroyFrameAdjustment());

  // It is too early to know exactly which method will be used, however
  // sometimes a better method can be guaranteed and we can adjust the operands
  // accordingly.
  for (auto CallSeq : {CallSeqStart, CallSeqEnd}) {
    const TargetRegisterClass *ScratchRC = nullptr;
    switch (TFI.getOptimalStackAdjustmentMethod(
        MF, TII.getFrameAdjustment(*CallSeq))) {
    case Z80FrameLowering::SAM_None:
    case Z80FrameLowering::SAM_Tiny:
    case Z80FrameLowering::SAM_All:
      // These methods do not need anything.
      break;
    case Z80FrameLowering::SAM_Small:
      // This method clobbers an R register.
      ScratchRC = Is24Bit ? &Z80::R24RegClass : &Z80::R16RegClass;
      break;
    case Z80FrameLowering::SAM_Large:
      // This method also clobbers flags.
      CallSeq.addReg(Z80::F, RegState::ImplicitDefine | RegState::Dead);
      LLVM_FALLTHROUGH;
    case Z80FrameLowering::SAM_Medium:
      // These methods clobber an A register.
      ScratchRC = Is24Bit ? &Z80::A24RegClass : &Z80::A16RegClass;
      break;
    }
    if (ScratchRC)
      CallSeq.addReg(MRI.createVirtualRegister(ScratchRC),
                     RegState::ImplicitDefine | RegState::Dead);
  }

  return true;
}

bool Z80CallLowering::lowerFormalArguments(MachineIRBuilder &MIRBuilder,
                                           const Function &F,
                                           ArrayRef<ArrayRef<Register>> VRegs,
                                           FunctionLoweringInfo &FLI) const {
  MachineFunction &MF = MIRBuilder.getMF();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const DataLayout &DL = MF.getDataLayout();
  auto &FuncInfo = *MF.getInfo<Z80MachineFunctionInfo>();

  SmallVector<ArgInfo, 8> SplitArgs;
  unsigned Idx = 0;
  for (auto &Arg : F.args()) {
    if (!DL.getTypeStoreSize(Arg.getType()))
      continue;

    // TODO: handle not simple cases.
    if (Arg.hasAttribute(Attribute::InReg) ||
        Arg.hasAttribute(Attribute::SwiftSelf) ||
        Arg.hasAttribute(Attribute::SwiftError) ||
        Arg.hasAttribute(Attribute::Nest) || VRegs[Idx].size() > 1)
      return false;

    if (Arg.hasAttribute(Attribute::StructRet) && ReturnSRet)
      FuncInfo.setSRetReturnReg(VRegs[Idx][0]);

    ArgInfo OrigArg(VRegs[Idx], Arg.getType(), Idx);
    setArgFlags(OrigArg, Idx + AttributeList::FirstArgIndex, DL, F);
    splitToValueTypes(OrigArg, SplitArgs, DL, F.getCallingConv());
    Idx++;
  }

  MachineBasicBlock &MBB = MIRBuilder.getMBB();
  if (!MBB.empty())
    MIRBuilder.setInstr(*MBB.begin());

  IncomingValueAssigner Assigner(CC_Z80);
  FormalArgHandler Handler(MIRBuilder, MRI);
  if (!determineAndHandleAssignments(Handler, Assigner, SplitArgs, MIRBuilder,
                                     F.getCallingConv(), F.isVarArg()))
    return false;

  FuncInfo.setArgFrameSize(Assigner.StackSize);
  if (F.isVarArg()) {
    int FrameIdx =
        MF.getFrameInfo().CreateFixedObject(1, Assigner.StackSize, true);
    FuncInfo.setVarArgsFrameIndex(FrameIdx);
  }

  // Move back to the end of the basic block.
  MIRBuilder.setMBB(MBB);

  return true;
}

bool Z80CallLowering::lowerReturn(MachineIRBuilder &MIRBuilder,
                                  const Value *Val, ArrayRef<Register> VRegs,
                                  FunctionLoweringInfo &FLI) const {
  assert(!Val == VRegs.empty() && "Return value without a vreg");
  MachineFunction &MF = MIRBuilder.getMF();
  const Function &F = MF.getFunction();
  LLVMContext &Ctx = MF.getFunction().getContext();
  auto &FuncInfo = *MF.getInfo<Z80MachineFunctionInfo>();
  const auto &STI = MF.getSubtarget<Z80Subtarget>();

  bool Is24Bit = STI.is24Bit();
  auto MIB = MIRBuilder.buildInstrNoInsert(
      StringSwitch<unsigned>(F.getFnAttribute("interrupt").getValueAsString())
          .Cases({"Generic", "Nested"}, Z80::EI_RETI)
          .Case("NMI", Is24Bit ? Z80::RETN24 : Z80::RETN16)
          .Default(Is24Bit ? Z80::RET24 : Z80::RET16));

  Register SRetReturnReg = FuncInfo.getSRetReturnReg();
  assert((!SRetReturnReg || VRegs.empty()) &&
         "Struct ret should have void return");
  Type *RetTy = nullptr;
  if (SRetReturnReg) {
    VRegs = SRetReturnReg;
    RetTy = PointerType::getUnqual(Ctx);
  } else if (!VRegs.empty())
    RetTy = Val->getType();

  if (!VRegs.empty()) {
    const Function &F = MF.getFunction();
    MachineRegisterInfo &MRI = MF.getRegInfo();
    const DataLayout &DL = MF.getDataLayout();
    const auto &TLI = *getTLI<Z80TargetLowering>();

    SmallVector<EVT, 4> SplitEVTs;
    ComputeValueVTs(TLI, DL, RetTy, SplitEVTs);
    assert(VRegs.size() == SplitEVTs.size() &&
           "For each split Type there should be exactly one VReg.");

    SmallVector<ArgInfo, 8> SplitArgs;
    for (unsigned I = 0; I < SplitEVTs.size(); ++I) {
      ArgInfo CurArgInfo =
          ArgInfo{VRegs[I], SplitEVTs[I].getTypeForEVT(Ctx), 0};
      setArgFlags(CurArgInfo, AttributeList::ReturnIndex, DL, F);
      splitToValueTypes(CurArgInfo, SplitArgs, DL, F.getCallingConv());
    }

    OutgoingValueAssigner Assigner(RetCC_Z80);
    Z80OutgoingValueHandler Handler(MIRBuilder, MRI, MIB);
    if (!determineAndHandleAssignments(Handler, Assigner, SplitArgs, MIRBuilder,
                                       F.getCallingConv(), F.isVarArg()))
      return false;
    Handler.finish(F.getCallingConv());
  }

  MIRBuilder.insertInstr(MIB);
  return true;
}

MachineInstrBuilder
Z80CallLowering::buildSCMP(MachineIRBuilder &MIRBuilder) const {
  MachineFunction &MF = MIRBuilder.getMF();
  const auto &STI = MF.getSubtarget<Z80Subtarget>();
  const auto &TLI = *getTLI<Z80TargetLowering>();
  const Z80RegisterInfo &TRI = *STI.getRegisterInfo();
  bool Is24Bit = STI.is24Bit();
  return MIRBuilder.buildInstr(Is24Bit ? Z80::CALL24CC : Z80::CALL16CC)
      .addExternalSymbol(TLI.getLibcallName(RTLIB::SCMP))
      .addImm(Z80::COND_PE)
      .addReg(Z80::F, RegState::ImplicitDefine)
      .addReg(Z80::F, RegState::ImplicitKill)
      .addRegMask(
          TRI.getCallPreservedMask(MF, TLI.getLibcallCallingConv(RTLIB::SCMP)));
}
