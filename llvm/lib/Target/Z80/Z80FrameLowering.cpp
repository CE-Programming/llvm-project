//===-- Z80FrameLowering.cpp - Z80 Frame Information ----------------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file contains the z80 implementation of TargetFrameLowering class.
//
//===----------------------------------------------------------------------===//

#include "Z80FrameLowering.h"
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80InstrInfo.h"
#include "Z80MachineFunctionInfo.h"
#include "Z80Subtarget.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/RegisterScavenging.h"
#include "llvm/MC/MCDwarf.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Target/TargetMachine.h"
#include <algorithm>
#include <cstdlib>
#include <limits>
using namespace llvm;

#define DEBUG_TYPE "z80-frame-lowering"

namespace {
enum class FramePointerBiasPolicy : uint8_t { Off, Fixed, Auto };

cl::opt<FramePointerBiasPolicy> Z80FramePointerBiasPolicy(
    "z80-frame-bias-policy", cl::Hidden, cl::init(FramePointerBiasPolicy::Auto),
    cl::desc("Per-function frame pointer bias policy for Z80"),
    cl::values(clEnumValN(FramePointerBiasPolicy::Off, "off",
                          "Disable frame pointer bias"),
               clEnumValN(FramePointerBiasPolicy::Fixed, "fixed",
                          "Use a fixed global frame pointer bias"),
               clEnumValN(FramePointerBiasPolicy::Auto, "auto",
                          "Choose a per-function bias subject to fixed-object "
                          "overflow cap")));

cl::opt<int> Z80FramePointerBiasValue(
    "z80-frame-bias", cl::Hidden, cl::init(0),
    cl::desc("Fixed Z80 frame pointer bias in bytes (policy=fixed)"));

cl::opt<int> Z80FramePointerBiasAutoMin(
    "z80-frame-bias-auto-min", cl::Hidden, cl::init(0),
    cl::desc("Minimum bias considered by auto frame bias policy"));

cl::opt<int> Z80FramePointerBiasAutoMax(
    "z80-frame-bias-auto-max", cl::Hidden, cl::init(127),
    cl::desc("Maximum bias considered by auto frame bias policy"));

cl::opt<unsigned> Z80FramePointerBiasAutoMaxFixedOverflow(
    "z80-frame-bias-auto-max-fixed-overflow", cl::Hidden, cl::init(0),
    cl::desc("Maximum out-of-range fixed-object references allowed in auto "
             "frame bias policy"));

struct FrameBiasCost {
  uint64_t LocalBadRefs = 0;
  uint64_t FixedBadRefs = 0;
};

static bool isSplitFrameOp(unsigned Opc) {
  switch (Opc) {
  default:
    return false;
  case Z80::LD88ro:
  case Z80::LD88or:
  case Z80::LD88rp:
  case Z80::LD88pr:
    return true;
  }
}

static bool isFrameOffsetReferenceLegal(const MachineInstr &MI,
                                        int64_t Offset) {
  if (!isInt<8>(Offset))
    return false;
  return !isSplitFrameOp(MI.getOpcode()) || isInt<8>(Offset + 1);
}

static int64_t getFrameObjectBaseOffset(const MachineFunction &MF, int FI,
                                        unsigned SlotSize) {
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  int64_t Offset = MFI.getObjectOffset(FI) + int64_t(SlotSize);
  if (FI < 0)
    Offset += MF.getInfo<Z80MachineFunctionInfo>()->getCalleeSavedFrameSize();
  return Offset;
}

static FrameBiasCost evaluateFrameBias(const MachineFunction &MF,
                                       unsigned SlotSize, int64_t Bias) {
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  FrameBiasCost Cost;
  for (const MachineBasicBlock &MBB : MF) {
    for (const MachineInstr &MI : MBB) {
      if (MI.isDebugInstr())
        continue;

      int FI = std::numeric_limits<int>::max();
      int64_t InstrOffset = 0;
      for (unsigned OpIdx = 0, E = MI.getNumOperands(); OpIdx != E; ++OpIdx) {
        const MachineOperand &MO = MI.getOperand(OpIdx);
        if (!MO.isFI())
          continue;
        FI = MO.getIndex();
        if (OpIdx + 1 < E && MI.getOperand(OpIdx + 1).isImm())
          InstrOffset = MI.getOperand(OpIdx + 1).getImm();
        break;
      }
      if (FI == std::numeric_limits<int>::max() || MFI.isDeadObjectIndex(FI))
        continue;

      int64_t BaseOffset = getFrameObjectBaseOffset(MF, FI, SlotSize);
      int64_t NewOffset = BaseOffset + InstrOffset + Bias;
      if (isFrameOffsetReferenceLegal(MI, NewOffset))
        continue;
      if (FI < 0)
        ++Cost.FixedBadRefs;
      else
        ++Cost.LocalBadRefs;
    }
  }
  return Cost;
}

static int64_t selectFramePointerBias(const MachineFunction &MF,
                                      unsigned SlotSize) {
  if (!MF.getSubtarget().getFrameLowering()->hasFP(MF))
    return 0;
  if (!MF.getSubtarget<Z80Subtarget>().hasEZ80Ops())
    return 0;
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  if (MF.getTarget().Options.DisableFramePointerElim(MF) ||
      MFI.isFrameAddressTaken())
    return 0;

  if (MF.needsFrameMoves()) {
    LLVM_DEBUG(dbgs() << "Z80FrameBias: disabling bias for " << MF.getName()
                      << " because frame moves are enabled\n");
    return 0;
  }

  switch (Z80FramePointerBiasPolicy) {
  case FramePointerBiasPolicy::Off:
    return 0;
  case FramePointerBiasPolicy::Fixed:
    return Z80FramePointerBiasValue;
  case FramePointerBiasPolicy::Auto:
    break;
  }

  int MinBias = Z80FramePointerBiasAutoMin;
  int MaxBias = Z80FramePointerBiasAutoMax;
  if (MinBias > MaxBias)
    std::swap(MinBias, MaxBias);

  FrameBiasCost BestCost = evaluateFrameBias(MF, SlotSize, 0);
  int64_t BestBias = 0;
  bool FoundFeasible =
      BestCost.FixedBadRefs <= Z80FramePointerBiasAutoMaxFixedOverflow;

  for (int Bias = MinBias; Bias <= MaxBias; ++Bias) {
    FrameBiasCost Cost = evaluateFrameBias(MF, SlotSize, Bias);
    if (Cost.FixedBadRefs > Z80FramePointerBiasAutoMaxFixedOverflow)
      continue;

    if (!FoundFeasible || Cost.LocalBadRefs < BestCost.LocalBadRefs ||
        (Cost.LocalBadRefs == BestCost.LocalBadRefs &&
         (Cost.FixedBadRefs < BestCost.FixedBadRefs ||
          (Cost.FixedBadRefs == BestCost.FixedBadRefs &&
           (std::abs(Bias) < std::abs(BestBias) ||
            (std::abs(Bias) == std::abs(BestBias) && Bias < BestBias)))))) {
      BestCost = Cost;
      BestBias = Bias;
      FoundFeasible = true;
    }
  }

  LLVM_DEBUG(dbgs() << "Z80FrameBias: " << MF.getName() << " chose bias="
                    << BestBias << " local_bad=" << BestCost.LocalBadRefs
                    << " fixed_bad=" << BestCost.FixedBadRefs << "\n");
  return FoundFeasible ? BestBias : 0;
}
} // namespace

Z80FrameLowering::Z80FrameLowering(const Z80Subtarget &STI)
    : TargetFrameLowering(StackGrowsDown, Align(), STI.is24Bit() ? -3 : -2),
      STI(STI), TII(*STI.getInstrInfo()), TRI(STI.getRegisterInfo()),
      Is24Bit(STI.is24Bit()), SlotSize(Is24Bit ? 3 : 2) {}

StackOffset Z80FrameLowering::getFrameIndexReference(
    const MachineFunction &MF, int FI, Register &FrameReg) const {
  FrameReg = TRI->getFrameRegister(MF);
  // Use the same base and displacement as eliminateFrameIndex. The generic
  // implementation adds the stack size even when IX/IY is the frame base,
  // which describes a different address and shifts locals during calls.
  int64_t Offset = getFrameObjectBaseOffset(MF, FI, SlotSize);
  if (hasFP(MF))
    Offset += MF.getInfo<Z80MachineFunctionInfo>()->getFramePointerBias();
  else
    Offset += MF.getFrameInfo().getStackSize();
  return StackOffset::getFixed(Offset);
}

void Z80FrameLowering::orderFrameObjects(const MachineFunction &MF,
                                         SmallVectorImpl<int> &Objects) const {
  if (!Is24Bit)
    return;

  // Keep small objects and register spills within the signed 8-bit
  // displacement range of IX before allocating large local buffers.
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  std::stable_partition(Objects.begin(), Objects.end(), [&](int FI) {
    return MFI.getObjectSize(FI) <= 128;
  });
}

/// hasFP - Return true if the specified function should have a dedicated frame
/// pointer register.  This is true if the function has variable sized allocas
/// or if frame pointer elimination is disabled.
bool Z80FrameLowering::hasFPImpl(const MachineFunction &MF) const {
  return MF.getTarget().Options.DisableFramePointerElim(MF) ||
         MF.getFrameInfo().hasStackObjects();
}
int64_t Z80FrameLowering::ensureFramePointerBias(MachineFunction &MF) const {
  auto &FuncInfo = *MF.getInfo<Z80MachineFunctionInfo>();
  if (FuncInfo.isFramePointerBiasInitialized())
    return FuncInfo.getFramePointerBias();
  int64_t Bias = selectFramePointerBias(MF, SlotSize);
  FuncInfo.setFramePointerBias(Bias);
  return Bias;
}
bool Z80FrameLowering::isFPSaved(const MachineFunction &MF) const {
  return hasFP(MF) && MF.getInfo<Z80MachineFunctionInfo>()->getUsesAltFP() ==
                          Z80MachineFunctionInfo::AFPM_None;
}
bool Z80FrameLowering::hasReservedCallFrame(const MachineFunction &MF) const {
  return false; // call frames are not implemented yet
}
bool Z80FrameLowering::needsFrameIndexResolution(
    const MachineFunction &MF) const {
  return TargetFrameLowering::needsFrameIndexResolution(MF) ||
         !hasReservedCallFrame(MF);
}

Z80FrameLowering::StackAdjustmentMethod
Z80FrameLowering::getOptimalStackAdjustmentMethod(MachineFunction &MF,
                                                  int Offset, int FPOffset,
                                                  bool ScratchIsIndex,
                                                  bool UnknownOffset) const {
  if (UnknownOffset) {
    // A dynamic allocation makes the current SP unrelated to the fixed
    // frame size. Restore from the saved frame base even with no fixed locals
    // or at -O0. The prologue biases FP by -Bias, so its restoration address
    // is FP + (Offset - FPOffset), not necessarily FP itself.
    assert(isFPSaved(MF) && "dynamic frames require a saved frame pointer");
    if (Offset == FPOffset)
      return SAM_All;
    assert(STI.hasEZ80Ops() && "frame pointer bias requires eZ80 ops");
    return SAM_Medium;
  }

  if (!Offset)
    return SAM_None;

  if (MF.getFunction().hasOptNone())
    return SAM_Large;

  bool OptSize = MF.getFunction().hasOptSize();
  bool HasEZ80Ops = STI.hasEZ80Ops();

  // Optimal for small offsets
  //   POP/PUSH <scratch> for every SlotSize bytes
  unsigned PopPushCount = std::abs(Offset) / SlotSize;
  unsigned PopPushCost = OptSize ? 1 : HasEZ80Ops ? 4 : Offset > 0 ? 10 : 11;
  if (ScratchIsIndex)
    PopPushCost += OptSize || HasEZ80Ops ? 1 : 4;
  //   INC/DEC SP for remaining bytes
  unsigned IncDecCount = std::abs(Offset) % SlotSize;
  unsigned IncDecCost = OptSize || HasEZ80Ops ? 1 : 6;

  StackAdjustmentMethod BestMethod = PopPushCount ? SAM_Small : SAM_Tiny;
  unsigned BestCost = PopPushCount * PopPushCost + IncDecCount * IncDecCost;

  if (isFPSaved(MF)) {
    if (FPOffset >= 0 && FPOffset == Offset) {
      // Optimal if we are trying to set SP = FP, except for tiny Offset
      unsigned AllCost = 0;
      //   LD SP, FP
      AllCost += OptSize || HasEZ80Ops ? 2 : 10;

      return AllCost <= BestCost ? SAM_All : BestMethod;
    }

    if (HasEZ80Ops && FPOffset >= 0 && isInt<8>(Offset - FPOffset)) {
      // Optimal for medium offsets
      unsigned MediumCost = 0;
      //   LEA <scratch>, FP - Offset - FPOffset
      MediumCost += 3;
      //   LD SP, <scratch>
      MediumCost += ScratchIsIndex ? 2 : 1;

      if (MediumCost < BestCost) {
        BestMethod = SAM_Medium;
        BestCost = MediumCost;
      }
    }
  }

  // Optimal for large offsets
  unsigned LargeCost = 0;
  //   LD <scratch>, Offset
  LargeCost += OptSize || HasEZ80Ops ? 1 + SlotSize : 10;
  //   ADD <scratch>, SP
  LargeCost += OptSize || HasEZ80Ops ? 1 : 11;
  //   LD SP, <scratch>
  LargeCost += OptSize || HasEZ80Ops ? 1 : 6;
  if (ScratchIsIndex)
    LargeCost += OptSize || HasEZ80Ops ? 3 : 12;

  return LargeCost < BestCost ? SAM_Large : BestMethod;
}

void Z80FrameLowering::BuildStackAdjustment(
    MachineFunction &MF, MachineBasicBlock &MBB,
    MachineBasicBlock::iterator MBBI, const DebugLoc &DL, Register ScratchReg,
    int Offset, int FPOffset, MachineInstr::MIFlag Flag,
    bool UnknownOffset) const {
  Register FrameReg = TRI->getFrameRegister(MF), ResultReg;
  bool ScratchIsIndex = Z80::I24RegClass.contains(ScratchReg) ||
                        Z80::I16RegClass.contains(ScratchReg);
  switch (getOptimalStackAdjustmentMethod(MF, Offset, FPOffset, ScratchIsIndex,
                                          UnknownOffset)) {
  case SAM_None:
    // Nothing to do
    return;
  case SAM_Small:
    for (unsigned PopPushCount = std::abs(Offset) / SlotSize; PopPushCount;
         --PopPushCount)
      TII.applySPAdjust(
          *BuildMI(MBB, MBBI, DL,
                   TII.get(Offset >= 0
                               ? (Is24Bit ? Z80::POP24r : Z80::POP16r)
                               : (Is24Bit ? Z80::PUSH24r : Z80::PUSH16r)))
               .addReg(ScratchReg, getDefRegState(Offset >= 0) |
                                       getDeadRegState(Offset >= 0) |
                                       getUndefRegState(Offset < 0))
               .setMIFlag(Flag));
    LLVM_FALLTHROUGH;
  case SAM_Tiny:
    for (unsigned IncDecCount = std::abs(Offset) % SlotSize; IncDecCount;
         --IncDecCount)
      TII.applySPAdjust(
          *BuildMI(MBB, MBBI, DL,
                   TII.get(Offset >= 0 ? (Is24Bit ? Z80::INC24s : Z80::INC16s)
                                       : (Is24Bit ? Z80::DEC24s : Z80::DEC16s)))
               .setMIFlag(Flag));
    return;
  case SAM_All:
    // Just store FP to SP
    ResultReg = FrameReg;
    break;
  case SAM_Medium: {
    // Unknown-SP restoration may require a bias outside one LEA's range.
    // Compute the address without changing SP or writing stack memory; using
    // PUSH/POP here could overwrite the saved frame pointer/return address.
    int64_t Remaining = int64_t(Offset) - FPOffset;
    while (!isInt<8>(Remaining)) {
      assert(UnknownOffset && "known-SP medium adjustment must fit one LEA");
      // LEA's base must be IX/IY; the scratch register may instead be HL.
      // It is safe to move the saved frame base here: the epilogue restores
      // its original caller value immediately after setting SP.
      int64_t Step = std::clamp<int64_t>(Remaining, -128, 127);
      BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LEA24ro : Z80::LEA16ro),
              FrameReg)
          .addReg(FrameReg)
          .addImm(Step)
          .setMIFlag(Flag);
      Remaining -= Step;
    }
    BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LEA24ro : Z80::LEA16ro),
            ScratchReg)
        .addReg(FrameReg)
        .addImm(Remaining)
        .setMIFlag(Flag);
    ResultReg = ScratchReg;
    break;
  }
  case SAM_Large:
    BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LD24ri : Z80::LD16ri),
            ScratchReg)
        .addImm(Offset)
        .setMIFlag(Flag);
    BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::ADD24as : Z80::ADD16as),
            ScratchReg)
        .addReg(ScratchReg)
        .setMIFlag(Flag)
        ->addRegisterDead(Z80::F, TRI);
    ResultReg = ScratchReg;
    break;
  }

  BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LD24sa : Z80::LD16sa))
      .addReg(ResultReg, RegState::Kill)
      .setMIFlag(Flag);
  if (MF.needsFrameMoves() &&
      (!hasFP(MF) || (Flag == MachineInstr::FrameDestroy && !isFPSaved(MF))))
    BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(
            MCCFIInstruction::createAdjustCfaOffset(nullptr, -Offset)));
}

/// emitPrologue - Push callee-saved registers onto the stack, which
/// automatically adjust the stack pointer. Adjust the stack pointer to allocate
/// space for local variables.
void Z80FrameLowering::emitPrologue(MachineFunction &MF,
                                    MachineBasicBlock &MBB) const {
  MachineBasicBlock::iterator MBBI = MBB.begin();

  // Debug location must be unknown since the first debug location is used
  // to determine the end of the prologue.
  DebugLoc DL;

  MachineFrameInfo &MFI = MF.getFrameInfo();
  int StackSize = -int(MFI.getStackSize());
  bool HasRegisterArgs =
      MF.getFunction().getCallingConv() == CallingConv::Z80_Internal;
  // All three general pairs can contain incoming arguments. IY is available
  // at entry and the private ABI uses IX for its frame, so allocate the frame
  // with IY rather than destroying HL/DE before their first body use.
  MCRegister ScratchReg = HasRegisterArgs
                              ? (Is24Bit ? Z80::UIY : Z80::IY)
                              : (Is24Bit ? Z80::UHL : Z80::HL);
  int64_t FrameBias = hasFP(MF) ? ensureFramePointerBias(MF) : 0;

  // GAS's default .cfi_startproc state does not describe a Z80 CALL. Emit
  // explicit entry rules so frameless functions and partial prologues work.
  if (MF.needsFrameMoves()) {
    BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(MCCFIInstruction::cfiDefCfa(
            nullptr, TRI->getDwarfRegNum(TRI->getStackRegister(), true),
            SlotSize)));
    BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(MCCFIInstruction::createOffset(
            nullptr, TRI->getDwarfRegNum(Z80::PC, true), -int(SlotSize))));
    BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(MCCFIInstruction::createSameValue(
            nullptr, TRI->getDwarfRegNum(Is24Bit ? Z80::UIX : Z80::IX, true))));
  }

  auto emitFrameRegAdjust = [&](Register FrameReg, int64_t Adj) {
    if (!Adj)
      return;
    assert(STI.hasEZ80Ops() && "frame pointer bias requires eZ80 ops");
    while (Adj) {
      int64_t Step =
          Adj < 0 ? std::max<int64_t>(Adj, -128) : std::min<int64_t>(Adj, 127);
      BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LEA24ro : Z80::LEA16ro),
              FrameReg)
          .addReg(FrameReg)
          .addImm(Step)
          .setMIFlag(MachineInstr::FrameSetup);
      Adj -= Step;
    }
  };

  // skip callee-saved saves
  while (MBBI != MBB.end() && MBBI->getFlag(MachineInstr::FrameSetup))
    ++MBBI;

  int FPOffset = -1;
  if (hasFP(MF)) {
    Register FrameReg = TRI->getFrameRegister(MF);
    // _frameset consumes HL and DE, and _frameset0 consumes HL. Neither is
    // compatible with the incoming registers of the private convention.
    if (MF.getFunction().hasOptSize() && !HasRegisterArgs) {
      if (StackSize) {
        BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LD24ri : Z80::LD16ri),
                ScratchReg)
            .addImm(StackSize)
            .setMIFlag(MachineInstr::FrameSetup);
        BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::CALL24 : Z80::CALL16))
            .addExternalSymbol("_frameset")
            .addReg(ScratchReg, RegState::ImplicitKill)
            .addRegMask(TRI->getNoPreservedMask())
            .setMIFlag(MachineInstr::FrameSetup);
      } else
        BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::CALL24 : Z80::CALL16))
            .addExternalSymbol("_frameset0")
            .addRegMask(TRI->getNoPreservedMask())
            .setMIFlag(MachineInstr::FrameSetup);
      if (MF.needsFrameMoves()) {
        BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
            .addCFIIndex(MF.addFrameInst(MCCFIInstruction::cfiDefCfa(
                nullptr, TRI->getDwarfRegNum(FrameReg, true), 2 * SlotSize)));
        BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
            .addCFIIndex(MF.addFrameInst(MCCFIInstruction::createOffset(
                nullptr, TRI->getDwarfRegNum(FrameReg, true),
                -2 * int64_t(SlotSize))));
      }
      emitFrameRegAdjust(FrameReg, -FrameBias);
    } else {
      if (isFPSaved(MF)) {
        BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
            .addReg(FrameReg)
            .setMIFlag(MachineInstr::FrameSetup);
        if (MF.needsFrameMoves()) {
          BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
              .addCFIIndex(MF.addFrameInst(
                  MCCFIInstruction::cfiDefCfaOffset(nullptr, 2 * SlotSize)));
          BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
              .addCFIIndex(MF.addFrameInst(MCCFIInstruction::createOffset(
                  nullptr, TRI->getDwarfRegNum(FrameReg, true),
                  -2 * int64_t(SlotSize))));
        }
      }

      BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LD24ri : Z80::LD16ri),
              FrameReg)
          .addImm(0)
          .setMIFlag(MachineInstr::FrameSetup);
      BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::ADD24as : Z80::ADD16as),
              FrameReg)
          .addReg(FrameReg)
          .setMIFlag(MachineInstr::FrameSetup)
          ->addRegisterDead(Z80::F, TRI);
      FPOffset = 0;
      if (MF.needsFrameMoves())
        BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
            .addCFIIndex(MF.addFrameInst(MCCFIInstruction::createDefCfaRegister(
                nullptr, TRI->getDwarfRegNum(FrameReg, true))));
    }

    if (MF.getFunction().hasOptSize() && !HasRegisterArgs)
      return;
  }

  BuildStackAdjustment(MF, MBB, MBBI, DL, ScratchReg, StackSize, FPOffset,
                       MachineInstr::FrameSetup);
  if (hasFP(MF))
    emitFrameRegAdjust(TRI->getFrameRegister(MF), -FrameBias);
}

void Z80FrameLowering::emitEpilogue(MachineFunction &MF,
                                    MachineBasicBlock &MBB) const {
  MachineBasicBlock::iterator MBBI = MBB.getFirstTerminator();

  DebugLoc DL = MBB.findDebugLoc(MBBI);

  MachineFrameInfo &MFI = MF.getFrameInfo();
  int StackSize = int(MFI.getStackSize());

  const TargetRegisterClass *ScratchRC =
      Is24Bit ? &Z80::A24RegClass : &Z80::A16RegClass;
  Register IXReg = Is24Bit ? Z80::UIX : Z80::IX;
  Register ScratchReg;
  for (MCPhysReg Reg : *ScratchRC) {
    if (Reg == IXReg && !isFPSaved(MF))
      continue;
    if (!MBBI->readsRegister(Reg, TRI)) {
      ScratchReg = Reg;
      break;
    }
  }
  bool HasFP = hasFP(MF);
  int64_t FrameBias = HasFP ? ensureFramePointerBias(MF) : 0;

  // skip callee-saved restores
  while (MBBI != MBB.begin())
    if (!(--MBBI)->getFlag(MachineInstr::FrameDestroy)) {
      ++MBBI;
      break;
    }

  // consume stack adjustment
  if (ScratchReg) {
    while (MBBI != MBB.begin()) {
      MachineBasicBlock::iterator PI = std::prev(MBBI);
      unsigned Opc = PI->getOpcode();
      if ((Opc == Z80::POP24r || Opc == Z80::POP16r) &&
          PI->getOperand(0).isDead()) {
        StackSize += SlotSize;
      } else if (Opc == Z80::LD24sa || Opc == Z80::LD16sa) {
        bool Is24Bit = Opc == Z80::LD24sa;
        unsigned Reg = PI->getOperand(0).getReg();
        if (PI == MBB.begin())
          break;
        MachineBasicBlock::iterator AI = std::prev(PI);
        Opc = AI->getOpcode();
        if (AI == MBB.begin() || Opc != (Is24Bit ? Z80::ADD24as : Z80::ADD16as) ||
            AI->getOperand(0).getReg() != Reg ||
            AI->getOperand(1).getReg() != Reg)
          break;
        MachineBasicBlock::iterator LI = std::prev(AI);
        Opc = LI->getOpcode();
        if (Opc != (Is24Bit ? Z80::LD24ri : Z80::LD16ri) ||
            LI->getOperand(0).getReg() != Reg)
          break;
        StackSize += LI->getOperand(1).getImm();
        LI->removeFromParent();
        AI->removeFromParent();
      } else
        break;
      PI->removeFromParent();
    }
  }

  // FrameReg is biased in prologue by -FrameBias. To restore SP from FrameReg
  // we therefore need +FrameBias, which corresponds to FPOffset=StackSize-Bias
  // in BuildStackAdjustment's medium path (SP = FP + (Offset - FPOffset)).
  int64_t RestoreFromFP = int64_t(StackSize) - FrameBias;
  assert((!HasFP || isInt<32>(RestoreFromFP)) &&
         "frame pointer bias too large");
  auto NextBlock = std::next(MBB.getIterator());
  bool RememberState = MF.needsFrameMoves() && NextBlock != MF.end();
  if (RememberState)
    BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(
            MCCFIInstruction::createRememberState(nullptr)));
  // IY is caller-clobbered and may be the deallocation scratch register.
  // Switch to SP before the first epilogue instruction can overwrite it;
  // unsaved IY frames never contain variable-sized objects.
  if (MF.needsFrameMoves() && HasFP && !isFPSaved(MF))
    BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(MCCFIInstruction::cfiDefCfa(
            nullptr, TRI->getDwarfRegNum(TRI->getStackRegister(), true),
            StackSize + SlotSize)));
  if (StackSize || MFI.hasVarSizedObjects()) {
    assert(ScratchReg && "Could not allocate a scratch register!");
    BuildStackAdjustment(MF, MBB, MBBI, DL, ScratchReg, StackSize,
                         HasFP ? int(RestoreFromFP) : -1,
                         MachineInstr::FrameDestroy, MFI.hasVarSizedObjects());
  }
  if (MF.needsFrameMoves())
    BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(MCCFIInstruction::cfiDefCfa(
            nullptr, TRI->getDwarfRegNum(TRI->getStackRegister(), true),
            SlotSize * (1 + isFPSaved(MF)))));

  if (isFPSaved(MF)) {
    Register FrameReg = TRI->getFrameRegister(MF);
    BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::POP24r : Z80::POP16r),
            FrameReg)
        .setMIFlags(MachineInstr::FrameDestroy);
    if (MF.needsFrameMoves()) {
      BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
          .addCFIIndex(MF.addFrameInst(MCCFIInstruction::cfiDefCfa(
              nullptr, TRI->getDwarfRegNum(TRI->getStackRegister(), true),
              SlotSize)));
      BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
          .addCFIIndex(MF.addFrameInst(MCCFIInstruction::createRestore(
              nullptr, TRI->getDwarfRegNum(FrameReg, true))));
    }
  }
  // Restore the body rules at the next block's entry: CFI instructions must
  // precede terminators, so they cannot be placed after this block's RET.
  if (RememberState)
    BuildMI(*NextBlock, NextBlock->begin(), DL,
            TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(
            MCCFIInstruction::createRestoreState(nullptr)));
}

// Only non-nested non-nmi interrupts can use shadow registers.
static bool shouldUseShadow(const MachineFunction &MF) {
  const Function &F = MF.getFunction();
  return F.getFnAttribute("interrupt").getValueAsString() == "Generic";
}

static MachineInstr& setImplicitUsesUndef(MachineInstr &MI) {
  for (MachineOperand &MO : MI.implicit_operands())
    if (MO.isReg() && MO.isUse())
      MO.setIsUndef();
  return MI;
}

void Z80FrameLowering::shadowCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI, const DebugLoc &DL,
    MachineInstr::MIFlag Flag, const std::vector<CalleeSavedInfo> &CSI) const {
  assert(shouldUseShadow(*MBB.getParent()) &&
         "Can't use shadow registers in this function.");
  bool SaveAF = false, SaveG = false;
  for (unsigned i = 0, e = CSI.size(); i != e; ++i) {
    unsigned Reg = CSI[i].getReg();
    if (Reg == Z80::AF)
      SaveAF = true;
    else if (Z80::G24RegClass.contains(Reg) || Z80::G16RegClass.contains(Reg))
      SaveG = true;
  }
  if (SaveG)
    setImplicitUsesUndef(
        *BuildMI(MBB, MI, DL, TII.get(Is24Bit ? Z80::EXX24 : Z80::EXX16))
             .setMIFlag(Flag));
  if (SaveAF)
    setImplicitUsesUndef(
        *BuildMI(MBB, MI, DL, TII.get(Z80::EXAF)).setMIFlag(Flag));
}

static Z80MachineFunctionInfo::AltFPMode
shouldUseAltFP(MachineFunction &MF, MCRegister AltFPReg,
               const TargetRegisterInfo *TRI) {
  if (MF.getFunction().getCallingConv() == CallingConv::Z80_Internal ||
      MF.getFunction().hasOptSize() || MF.getFrameInfo().hasVarSizedObjects() ||
      MF.getTarget().Options.DisableFramePointerElim(MF))
    return Z80MachineFunctionInfo::AFPM_None;
  // Debug locations and CFA rules keep referring to the frame base for the
  // whole function. The partial-IY optimization may clobber it after the last
  // machine frame-index access, so it is unsuitable when frame moves exist.
  if (MF.getFunction().getSubprogram() ||
      (MF.needsFrameMoves() &&
       MF.getTarget().getMCAsmInfo()->usesCFIWithoutEH())) {
    if (MF.getRegInfo().isPhysRegUsed(AltFPReg))
      return Z80MachineFunctionInfo::AFPM_None;
    for (const MachineBasicBlock &MBB : MF)
      for (const MachineInstr &MI : MBB)
        if (MI.modifiesRegister(AltFPReg, TRI))
          return Z80MachineFunctionInfo::AFPM_None;
    return Z80MachineFunctionInfo::AFPM_Full;
  }
  if (!MF.getRegInfo().isPhysRegUsed(Z80::UIY))
    return Z80MachineFunctionInfo::AFPM_Full;
  MCRegister HLReg = AltFPReg == Z80::UIY ? Z80::UHL : Z80::HL;
  // Epilogue stack cleanup needs a free register in A24/A16; if a return reads
  // both HL and IY, IX must be saved as the frame pointer.
  bool NeedsEpilogueScratch =
      MF.getFrameInfo().estimateStackSize(MF) != 0 ||
      MF.getInfo<Z80MachineFunctionInfo>()->getHasIllegalLEA();
  bool AltFPModified = false;
  for (const MachineBasicBlock &MBB : MF) {
    for (const MachineInstr &MI : MBB) {
      if (NeedsEpilogueScratch && MI.isReturn() &&
          MI.readsRegister(HLReg, TRI) && MI.readsRegister(AltFPReg, TRI))
        return Z80MachineFunctionInfo::AFPM_None;
      if (AltFPModified) {
        for (const MachineOperand &MO : MI.operands())
          if (MO.isFI() || (MO.isRegMask() && MO.clobbersPhysReg(AltFPReg)))
            return Z80MachineFunctionInfo::AFPM_None;
      } else if (MI.modifiesRegister(AltFPReg, TRI))
        AltFPModified = true;
    }
    AltFPModified = true;
  }
  return Z80MachineFunctionInfo::AFPM_Partial;
}

bool Z80FrameLowering::assignCalleeSavedSpillSlots(
    MachineFunction &MF, const TargetRegisterInfo *TRI,
    std::vector<CalleeSavedInfo> &CSI) const {
  auto &FuncInfo = *MF.getInfo<Z80MachineFunctionInfo>();
  FuncInfo.setUsesAltFP(shouldUseAltFP(MF, Is24Bit ? Z80::UIY : Z80::IY, TRI));

  MF.getRegInfo().freezeReservedRegs();

  bool UseShadow = shouldUseShadow(MF);
  unsigned CalleeSavedFrameSize = isFPSaved(MF) ? SlotSize : 0;
  for (unsigned i = CSI.size(); i != 0; --i) {
    unsigned Reg = CSI[i - 1].getReg();

    // Non-index registers can be spilled to shadow registers.
    if (UseShadow && !Z80::I24RegClass.contains(Reg) &&
        !Z80::I16RegClass.contains(Reg))
      continue;

    CalleeSavedFrameSize += SlotSize;
  }
  FuncInfo.setCalleeSavedFrameSize(CalleeSavedFrameSize);

  return true;
}

bool Z80FrameLowering::spillCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
    ArrayRef<CalleeSavedInfo> CSI, const TargetRegisterInfo *TRI) const {
  const MachineFunction &MF = *MBB.getParent();
  const MachineRegisterInfo &MRI = MF.getRegInfo();
  bool UseShadow = shouldUseShadow(MF);
  DebugLoc DL = MBB.findDebugLoc(MI);
  if (UseShadow)
    shadowCalleeSavedRegisters(MBB, MI, DL, MachineInstr::FrameSetup, CSI);

  // When using -Oz with __frameset, it already saves IX, so skip spilling
  // the frame register here to avoid double-push stack corruption.
  Register FrameReg = TRI->getFrameRegister(MF);
  bool SkipFrameReg = hasFP(MF) && MF.getFunction().hasOptSize();

  for (unsigned i = CSI.size(); i != 0; --i) {
    unsigned Reg = CSI[i - 1].getReg();

    // Non-index registers can be spilled to shadow registers.
    if (UseShadow && !Z80::I24RegClass.contains(Reg) &&
        !Z80::I16RegClass.contains(Reg))
      continue;

    // Skip frame register when using __frameset (it saves IX already).
    if (SkipFrameReg && TRI->regsOverlap(Reg, FrameReg))
      continue;

    bool isLiveIn = MRI.isLiveIn(Reg);
    if (!isLiveIn)
      MBB.addLiveIn(Reg);

    // Decide whether we can add a kill flag to the use.
    bool CanKill = !isLiveIn;
    // Check if any subregister is live-in
    if (CanKill) {
      for (MCRegAliasIterator AReg(Reg, TRI, false); AReg.isValid(); ++AReg) {
        if (MRI.isLiveIn(*AReg)) {
          CanKill = false;
          break;
        }
      }
    }

    // Do not set a kill flag on values that are also marked as live-in. This
    // happens with the @llvm.returnaddress intrinsic and with arguments
    // passed in callee saved registers.
    // Omitting the kill flags is conservatively correct even if the live-in
    // is not used after all.
    if (Reg == Z80::AF)
      BuildMI(MBB, MI, DL, TII.get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF))
          .setMIFlag(MachineInstr::FrameSetup);
    else
      BuildMI(MBB, MI, DL, TII.get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
          .addReg(Reg, getKillRegState(CanKill))
          .setMIFlag(MachineInstr::FrameSetup);
  }
  return true;
}
bool Z80FrameLowering::restoreCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
    MutableArrayRef<CalleeSavedInfo> CSI, const TargetRegisterInfo *TRI) const {
  const MachineFunction &MF = *MBB.getParent();
  bool UseShadow = shouldUseShadow(MF);
  DebugLoc DL = MBB.findDebugLoc(MI);

  // When using -Oz with __frameset, it restores IX, so skip restoring
  // the frame register here to match the spill skip.
  Register FrameReg = TRI->getFrameRegister(MF);
  bool SkipFrameReg = hasFP(MF) && MF.getFunction().hasOptSize();

  for (unsigned i = 0, e = CSI.size(); i != e; ++i) {
    unsigned Reg = CSI[i].getReg();

    // Non-index registers can be spilled to shadow registers.
    if (UseShadow && !Z80::I24RegClass.contains(Reg) &&
        !Z80::I16RegClass.contains(Reg))
      continue;

    // Skip frame register when using __frameset (epilogue handles it).
    if (SkipFrameReg && TRI->regsOverlap(Reg, FrameReg))
      continue;

    if (Reg == Z80::AF)
      BuildMI(MBB, MI, DL, TII.get(Is24Bit ? Z80::POP24AF : Z80::POP16AF))
          .setMIFlag(MachineInstr::FrameDestroy);
    else
      BuildMI(MBB, MI, DL, TII.get(Is24Bit ? Z80::POP24r : Z80::POP16r), Reg)
          .setMIFlag(MachineInstr::FrameDestroy);
  }
  if (UseShadow)
    shadowCalleeSavedRegisters(MBB, MI, DL, MachineInstr::FrameDestroy, CSI);
  return true;
}

void Z80FrameLowering::processFunctionBeforeFrameFinalized(
    MachineFunction &MF, RegScavenger *RS) const {
  auto &FuncInfo = *MF.getInfo<Z80MachineFunctionInfo>();
  FuncInfo.resetFramePointerBias();

  MachineFrameInfo &MFI = MF.getFrameInfo();
  // A virtual base for just one local has no relative offsets to other
  // objects to preserve. Let PEI place spills before that local.
  if (Is24Bit && MF.getTarget().Options.StackSymbolOrdering &&
      MF.getTarget().getOptLevel() != CodeGenOptLevel::None &&
      MFI.getUseLocalStackAllocationBlock() &&
      MFI.getLocalFrameObjectCount() == 1 && MFI.getLocalFrameSize() > 128 &&
      !MFI.hasStackProtectorIndex())
    MFI.setUseLocalStackAllocationBlock(false);
  MFI.setMaxCallFrameSize(0); // call frames are not implemented yet
  if (FuncInfo.getHasIllegalLEA() ||
      MFI.estimateStackSize(MF) > 0x80 - 2) {
    int64_t MinFixedObjOffset = -int64_t(SlotSize);
    for (int I = MFI.getObjectIndexBegin(); I < 0; ++I)
      MinFixedObjOffset = std::min(MinFixedObjOffset, MFI.getObjectOffset(I));
    int FI = MFI.CreateFixedSpillStackObject(
        SlotSize, MinFixedObjOffset - SlotSize * (1 + isFPSaved(MF)));
    RS->addScavengingFrameIndex(FI);
  }

  // Emit extra CFI_INSTRUCTION as necessary.
  if (!MF.needsFrameMoves() || hasFP(MF))
    return;
  for (auto &MBB : MF)
    for (auto &MI : MBB)
      TII.applySPAdjust(MI);
}

MachineBasicBlock::iterator Z80FrameLowering::eliminateCallFramePseudoInstr(
    MachineFunction &MF, MachineBasicBlock &MBB,
    MachineBasicBlock::iterator I) const {
  if (!hasReservedCallFrame(MF)) {
    if (int Amount = TII.getFrameAdjustment(*I)) {
      Register ScratchReg = I->getOperand(I->getNumOperands() - 1).getReg();
      assert(ScratchReg.isPhysical() &&
             "Reg alloc should have already happened.");
      BuildStackAdjustment(MF, MBB, I, I->getDebugLoc(), ScratchReg, Amount);
    }
  }

  return MBB.erase(I);
}
