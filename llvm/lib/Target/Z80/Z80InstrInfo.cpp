//===-- Z80InstrInfo.cpp - Z80 Instruction Information --------------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file contains the Z80 implementation of the TargetInstrInfo class.
//
//===----------------------------------------------------------------------===//

#include "Z80InstrInfo.h"
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80Subtarget.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineOutliner.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/RegisterScavenging.h"
#include "llvm/IR/Function.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/MC/MCDwarf.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"
#include <iterator>
using namespace llvm;

#define DEBUG_TYPE "z80-instr-info"

#define GET_INSTRINFO_CTOR_DTOR
#include "Z80GenInstrInfo.inc"

namespace llvm::Z80 {
struct Z80FrameAddrMappingInfo {
  unsigned OffsetOpcode;
  unsigned PointerOpcode;
};

#define GET_Z80FrameAddrMappingTable_DECL
#define GET_Z80FrameAddrMappingTable_IMPL
#include "Z80GenSearchableTables.inc"
} // namespace llvm::Z80

static cl::opt<bool> Z80TraceFrameIndices(
    "z80-trace-frame-indices", cl::Hidden, cl::init(false),
    cl::desc("Emit per-frame-index rewrite trace lines for Z80 analysis"));

// Pin the vtable to this file.
void Z80InstrInfo::anchor() {}

Z80InstrInfo::Z80InstrInfo(Z80Subtarget &STI)
    : Z80GenInstrInfo(STI, RI,
                      (STI.is24Bit() ? Z80::ADJCALLSTACKDOWN24
                                     : Z80::ADJCALLSTACKDOWN16),
                      (STI.is24Bit() ? Z80::ADJCALLSTACKUP24
                                     : Z80::ADJCALLSTACKUP16)),
      Subtarget(STI), RI(STI.getTargetTriple()) {
}

void Z80InstrInfo::addCarryMask8Operands(const MachineInstrBuilder &MIB) {
  assert(MIB->getOpcode() == Z80::SBC8ar && "expected SBC8ar");
  // The old value of A cancels out. The explicit source must stay fixed to A
  // so register allocation cannot turn SBC A, A into SBC A, r.
  MIB->findRegisterUseOperand(Z80::A, nullptr)->setIsUndef();
  MIB.addReg(Z80::A, RegState::Undef);
}

int Z80InstrInfo::getSPAdjust(const MachineInstr &MI) const {
  switch (MI.getOpcode()) {
  case Z80::INC16s:
    return Subtarget.is24Bit() ? 0 : 1;
  case Z80::INC24s:
    return Subtarget.is24Bit() ? 1 : 0;
  case Z80::DEC16s:
    return Subtarget.is24Bit() ? 0 : -1;
  case Z80::DEC24s:
    return Subtarget.is24Bit() ? -1 : 0;
  case Z80::POP16r:
  case Z80::POP16AF:
    return 2;
  case Z80::POP24r:
  case Z80::POP24AF:
    return 3;
  case Z80::PUSH16r:
  case Z80::PUSH16AF:
  case Z80::PEA16o:
    return -2;
  case Z80::PUSH24r:
  case Z80::PUSH24AF:
  case Z80::PEA24o:
    return -3;
  }
  return TargetInstrInfo::getSPAdjust(MI);
}

MachineInstr &Z80InstrInfo::applySPAdjust(MachineInstr &MI) const {
  MachineBasicBlock &MBB = *MI.getParent();
  auto MBBI = std::next(MachineBasicBlock::iterator(MI));
  MachineFunction &MF = *MBB.getParent();
  int Adjust = getSPAdjust(MI);
  // Track real SP changes, including IY teardown after switching to SP.
  // Call-frame pseudos are replaced by instructions with their own CFI.
  if ((MBBI == MBB.end() || !MBBI->isCFIInstruction()) && !isFrameInstr(MI) &&
      Adjust && MF.needsFrameMoves() &&
      (!Subtarget.getFrameLowering()->hasFP(MF) ||
       (MI.getFlag(MachineInstr::FrameDestroy) &&
        !Subtarget.getFrameLowering()->isFPSaved(MF))))
    BuildMI(MBB, std::next(MachineBasicBlock::iterator(MI)),
            MBB.findDebugLoc(MI), get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(
            MCCFIInstruction::createAdjustCfaOffset(nullptr, -Adjust)));
  return MI;
}

static bool isIndex(const MachineOperand &MO, const MCRegisterInfo &RI) {
  if (MO.isFI())
    return true;
  if (MO.isReg())
    if (Z80::I8RegClass.contains(MO.getReg()) ||
        Z80::I16RegClass.contains(MO.getReg()) ||
        Z80::I24RegClass.contains(MO.getReg()))
      return true;
  return false;
}

unsigned Z80InstrInfo::getInstSizeInBytes(const MachineInstr &MI) const {
  if (MI.isMetaInstruction())
    return 0;
  unsigned Size = 0;
  auto TSFlags = MI.getDesc().TSFlags;

  // compute the prefix and offset
  bool IdxPre = false;
  bool CBPre = TSFlags & Z80II::CBPre;
  bool EDPre = TSFlags & Z80II::EDPre;
  bool HasOff = TSFlags & Z80II::HasOff;
  assert(!(CBPre && EDPre));
  for (unsigned OpIdx = 0; OpIdx != 2; ++OpIdx) {
    if (!(TSFlags & Z80II::Idx0Pre << OpIdx) ||
        !isIndex(MI.getOperand(OpIdx), getRegisterInfo()))
      continue;
    IdxPre = true;
    // index prefix cannot be combined with ED prefix
    EDPre = false;
    // (ix) gains an offset
    if (MI.getDesc().operands()[OpIdx].OperandType == MCOI::OPERAND_MEMORY)
      HasOff = true;
  }

  // suffix byte
  switch (TSFlags & Z80II::ModeMask) {
  case Z80II::AnyMode:
  case Z80II::CurMode:
    break;
  case Z80II::Z80Mode:
    Size += !Subtarget.is16Bit();
    break;
  case Z80II::EZ80Mode:
    Size += !Subtarget.is24Bit();
    break;
  }

  // prefix byte(s)
  Size += IdxPre + CBPre + EDPre;

  // opcode byte
  Size += 1;

  // immediate byte(s)
  if (TSFlags & Z80II::HasImm)
    switch (TSFlags & Z80II::ModeMask) {
    case Z80II::AnyMode:
      Size += 1;
      break;
    case Z80II::CurMode:
      Size += 2 + Subtarget.is24Bit();;
      break;
    case Z80II::Z80Mode:
      Size += 2;
      break;
    case Z80II::EZ80Mode:
      Size += 3;
      break;
    }

  // offset byte
  Size += HasOff;

  return Size;
}

Z80::CondCode Z80::GetBranchConditionForPredicate(CmpInst::Predicate Pred,
                                                  bool &IsSigned,
                                                  bool &IsSwapped,
                                                  bool &IsConst) {
  IsSigned = CmpInst::isSigned(Pred);
  IsSwapped = IsConst = false;
  switch (Pred) {
  case CmpInst::FCMP_FALSE:
    IsConst = true;
    return Z80::COND_C;
  case CmpInst::FCMP_TRUE:
    IsConst = true;
    return Z80::COND_NC;
  case CmpInst::FCMP_OEQ:
  case CmpInst::FCMP_UEQ:
  case CmpInst::ICMP_EQ:
    return Z80::COND_Z;
  case CmpInst::FCMP_ONE:
  case CmpInst::FCMP_UNE:
  case CmpInst::ICMP_NE:
    return Z80::COND_NZ;
  case CmpInst::ICMP_UGT:
    IsSwapped = true;
    LLVM_FALLTHROUGH;
  case CmpInst::ICMP_ULT:
    return Z80::COND_C;
  case CmpInst::ICMP_ULE:
    IsSwapped = true;
    LLVM_FALLTHROUGH;
  case CmpInst::ICMP_UGE:
    return Z80::COND_NC;
  case CmpInst::FCMP_OGT:
  case CmpInst::FCMP_UGT:
  case CmpInst::ICMP_SGT:
    IsSwapped = true;
    LLVM_FALLTHROUGH;
  case CmpInst::FCMP_OLT:
  case CmpInst::FCMP_ULT:
  case CmpInst::ICMP_SLT:
    return Z80::COND_M;
  case CmpInst::FCMP_OLE:
  case CmpInst::FCMP_ULE:
  case CmpInst::ICMP_SLE:
    IsSwapped = true;
    LLVM_FALLTHROUGH;
  case CmpInst::FCMP_OGE:
  case CmpInst::FCMP_UGE:
  case CmpInst::ICMP_SGE:
    return Z80::COND_P;
  default:
    llvm_unreachable("Unknown predicate");
  }
}

/// Return the inverse of the specified condition,
/// e.g. turning COND_E to COND_NE.
Z80::CondCode Z80::GetOppositeBranchCondition(Z80::CondCode CC) {
  return CC == Z80::COND_INVALID ? CC : Z80::CondCode(CC ^ 1);
}

Z80::CondCode Z80::parseConstraintCode(StringRef Constraint) {
  return StringSwitch<Z80::CondCode>(Constraint)
      .Case("{@ccnz}", Z80::COND_NZ)
      .Case("{@ccz}", Z80::COND_Z)
      .Case("{@ccnc}", Z80::COND_NC)
      .Case("{@ccc}", Z80::COND_C)
      .Case("{@ccpo}", Z80::COND_PO)
      .Case("{@ccpe}", Z80::COND_PE)
      .Case("{@ccp}", Z80::COND_P)
      .Case("{@ccm}", Z80::COND_M)
      .Default(Z80::COND_INVALID);
}

bool Z80InstrInfo::analyzeBranch(MachineBasicBlock &MBB,
                                 MachineBasicBlock *&TBB,
                                 MachineBasicBlock *&FBB,
                                 SmallVectorImpl<MachineOperand> &Cond,
                                 bool AllowModify) const {
  // Start from the bottom of the block and work up, examining the
  // terminator instructions.
  MachineBasicBlock::iterator I = MBB.end(), UnCondBrIter = I;
  while (I != MBB.begin()) {
    --I;
    if (I->isDebugValue())
      continue;

    // Working from the bottom, when we see a non-terminator instruction, we're
    // done.
    if (!isUnpredicatedTerminator(*I))
      break;

    // A terminator that isn't a branch can't easily be handled by this
    // analysis.
    if (!I->isBranch())
      return true;

    // Cannot handle branches that don't branch to a block.
    if (!I->getOperand(0).isMBB())
      return true;

    // Handle unconditional branches.
    if (I->getNumExplicitOperands() == 1 && I->getOpcode() != Z80::DJNZ) {
      UnCondBrIter = I;

      if (!AllowModify) {
        TBB = I->getOperand(0).getMBB();
        continue;
      }

      // If the block has any instructions after a JMP, delete them.
      while (std::next(I) != MBB.end())
        std::next(I)->eraseFromParent();
      Cond.clear();
      FBB = nullptr;

      // Delete the JMP if it's equivalent to a fall-through.
      if (MBB.isLayoutSuccessor(I->getOperand(0).getMBB())) {
        TBB = nullptr;
        I->eraseFromParent();
        I = MBB.end();
        UnCondBrIter = I;
        continue;
      }

      // TBB is used to indicate the unconditional destination.
      TBB = I->getOperand(0).getMBB();
      continue;
    }

    // Handle conditional branches.
    assert(I->getNumExplicitOperands() ==
               (I->getOpcode() == Z80::DJNZ ? 1 : 2) &&
           "Invalid conditional branch");
    Z80::CondCode CC = I->getNumExplicitOperands() < 2
                           ? Z80::COND_INVALID
                           : Z80::CondCode(I->getOperand(1).getImm());

    // Working from the bottom, handle the first conditional branch.
    if (Cond.empty()) {
      MachineBasicBlock *TargetBB = I->getOperand(0).getMBB();
      if (CC != Z80::COND_INVALID && AllowModify && UnCondBrIter != MBB.end() &&
          MBB.isLayoutSuccessor(TargetBB)) {
        // If we can modify the code and it ends in something like:
        //
        //     jCC L1
        //     jmp L2
        //   L1:
        //     ...
        //   L2:
        //
        // Then we can change this to:
        //
        //     jnCC L2
        //   L1:
        //     ...
        //   L2:
        //
        // Which is a bit more efficient.
        // We conditionally jump to the fall-through block.
        CC = GetOppositeBranchCondition(CC);
        MachineBasicBlock::iterator OldInst = I;

        BuildMI(MBB, UnCondBrIter, MBB.findDebugLoc(I), get(Z80::JQCC))
          .addMBB(UnCondBrIter->getOperand(0).getMBB()).addImm(CC);
        BuildMI(MBB, UnCondBrIter, MBB.findDebugLoc(I), get(Z80::JQ))
          .addMBB(TargetBB);

        OldInst->eraseFromParent();
        UnCondBrIter->eraseFromParent();

        // Restart the analysis.
        UnCondBrIter = MBB.end();
        I = MBB.end();
        continue;
      }

      FBB = TBB;
      TBB = I->getOperand(0).getMBB();
      Cond.push_back(MachineOperand::CreateImm(CC));
      continue;
    }

    return true;
  }

  return false;
}

unsigned Z80InstrInfo::removeBranch(MachineBasicBlock &MBB,
                                    int *BytesRemoved) const {
  MachineBasicBlock::iterator I = MBB.end();
  int Bytes = 0;
  unsigned Count = 0;

  while (I != MBB.begin()) {
    --I;
    if (I->isDebugValue())
      continue;
    if (!I->isBranch())
      break;
    // Remove the branch.
    Bytes += getInstSizeInBytes(*I);
    I->eraseFromParent();
    I = MBB.end();
    ++Count;
  }

  if (BytesRemoved)
    *BytesRemoved = Bytes;
  return Count;
}

unsigned Z80InstrInfo::insertBranch(MachineBasicBlock &MBB,
                                    MachineBasicBlock *TBB,
                                    MachineBasicBlock *FBB,
                                    ArrayRef<MachineOperand> Cond,
                                    const DebugLoc &DL,
                                    int *BytesAdded) const {
  // Shouldn't be a fall through.
  assert(TBB && "InsertBranch must not be told to insert a fallthrough");
  assert(Cond.size() <= 1 && "Z80 branch conditions have one component!");
  int Bytes = 0;
  unsigned Count = 0;

  if (Cond.empty()) {
    // Unconditional branch?
    assert(!FBB && "Unconditional branch with multiple successors!");
    Bytes += getInstSizeInBytes(*BuildMI(&MBB, DL, get(Z80::JQ)).addMBB(TBB));
    ++Count;
  } else {
    // Conditional branch.
    Bytes += getInstSizeInBytes(
        *BuildMI(&MBB, DL, get(Z80::JQCC)).addMBB(TBB).add(Cond[0]));
    ++Count;

    // If FBB is null, it is implied to be a fall-through block.
    if (FBB) {
      // Two-way Conditional branch. Insert the second branch.
      Bytes += getInstSizeInBytes(*BuildMI(&MBB, DL, get(Z80::JQ)).addMBB(FBB));
      ++Count;
    }
  }

  if (BytesAdded)
    *BytesAdded = Bytes;
  return Count;
}

bool Z80InstrInfo::
reverseBranchCondition(SmallVectorImpl<MachineOperand> &Cond) const {
  assert(Cond.size() == 1 && "Invalid Z80 branch condition!");
  auto CC = Z80::CondCode(Cond[0].getImm());
  if (CC == Z80::COND_INVALID)
    return true;
  Cond[0].setImm(GetOppositeBranchCondition(CC));
  return false;
}

bool Z80::writesAllFlags(const MachineInstr &MI) {
  switch (MI.getOpcode()) {
  default:
    return false;
  case Z80::LD8r0:
    return MI.getOperand(0).getReg() == Z80::A;
  case Z80::LD24r0:
  case Z80::LD24r_1:
    return MI.getOperand(0).getReg() == Z80::UHL;
  case Z80::ADD8ar: case Z80::ADD8ai: case Z80::ADD8ap: case Z80::ADD8ao:
  case Z80::ADC8ar: case Z80::ADC8ai: case Z80::ADC8ap: case Z80::ADC8ao:
  case Z80::SUB8ar: case Z80::SUB8ai: case Z80::SUB8ap: case Z80::SUB8ao:
  case Z80::SBC8ar: case Z80::SBC8ai: case Z80::SBC8ap: case Z80::SBC8ao:
  case Z80::AND8ar: case Z80::AND8ai: case Z80::AND8ap: case Z80::AND8ao:
  case Z80::XOR8ar: case Z80::XOR8ai: case Z80::XOR8ap: case Z80::XOR8ao:
  case Z80::OR8ar:  case Z80::OR8ai:  case Z80::OR8ap:  case Z80::OR8ao:
  case Z80::CP8ar:  case Z80::CP8ai:  case Z80::CP8ap:  case Z80::CP8ao:
  case Z80::ADD8_gisel: case Z80::ADD8_gisel_p: case Z80::ADD8_gisel_o:
  case Z80::SUB8_gisel: case Z80::SUB8_gisel_p: case Z80::SUB8_gisel_o:
  case Z80::AND8_gisel: case Z80::AND8_gisel_p: case Z80::AND8_gisel_o:
  case Z80::OR8_gisel:  case Z80::OR8_gisel_p:  case Z80::OR8_gisel_o:
  case Z80::XOR8_gisel: case Z80::XOR8_gisel_p: case Z80::XOR8_gisel_o:
  case Z80::TST8ag: case Z80::TST8ai: case Z80::TST8ap: case Z80::TST8mi:
  case Z80::NEG:
  case Z80::RCF:
  case Z80::ADC16aa: case Z80::ADC16ao: case Z80::ADC16as:
  case Z80::ADC24aa: case Z80::ADC24ao: case Z80::ADC24as:
  case Z80::SBC16aa: case Z80::SBC16ao: case Z80::SBC16as:
  case Z80::SBC24aa: case Z80::SBC24ao: case Z80::SBC24as:
  case Z80::Cmp16ao: case Z80::Cmp24ao:
  case Z80::Sub16ao: case Z80::Sub24ao:
  case Z80::RLC8g: case Z80::RLC8go: case Z80::RLC8o: case Z80::RLC8p:
  case Z80::RRC8g: case Z80::RRC8go: case Z80::RRC8o: case Z80::RRC8p:
  case Z80::RL8g:  case Z80::RL8go:  case Z80::RL8o:  case Z80::RL8p:
  case Z80::RR8g:  case Z80::RR8go:  case Z80::RR8o:  case Z80::RR8p:
  case Z80::SLA8g: case Z80::SLA8go: case Z80::SLA8o: case Z80::SLA8p:
  case Z80::SRA8g: case Z80::SRA8go: case Z80::SRA8o: case Z80::SRA8p:
  case Z80::SRL8g: case Z80::SRL8go: case Z80::SRL8o: case Z80::SRL8p:
    return true;
  }
}

namespace {
enum : uint8_t {
  CarryFlagBit = 1 << 0,
  SubtractFlagBit = 1 << 1,
  ParityOverflowFlagBit = 1 << 2,
  HalfCarryFlagBit = 1 << 4,
  ZeroFlagBit = 1 << 6,
  SignFlagBit = 1 << 7,
  AllFlagBits = CarryFlagBit | SubtractFlagBit | ParityOverflowFlagBit |
                HalfCarryFlagBit | ZeroFlagBit | SignFlagBit,
};
} // namespace

// The flags MI sets without depending on their previous values. An unknown
// instruction that defines F conservatively sets none.
static uint8_t getWrittenFlags(const MachineInstr &MI,
                               const TargetRegisterInfo &TRI) {
  if (Z80::writesAllFlags(MI))
    return AllFlagBits;
  switch (MI.getOpcode()) {
  case Z80::Cmp8a0:
    return SignFlagBit | ZeroFlagBit;
  case Z80::INC8r: case Z80::INC8p: case Z80::INC8o:
  case Z80::DEC8r: case Z80::DEC8p: case Z80::DEC8o:
  case Z80::BIT8gb: case Z80::BIT8pb: case Z80::BIT8ob:
  case Z80::LD8ai: case Z80::LD8ar:
    return AllFlagBits & ~CarryFlagBit;
  case Z80::ADD16aa: case Z80::ADD16ao: case Z80::ADD16as:
  case Z80::ADD24aa: case Z80::ADD24ao: case Z80::ADD24as:
  case Z80::SCF: case Z80::CCF:
  case Z80::RLCA: case Z80::RRCA: case Z80::RLA: case Z80::RRA:
    return HalfCarryFlagBit | SubtractFlagBit | CarryFlagBit;
  case Z80::CPL:
    return HalfCarryFlagBit | SubtractFlagBit;
  }
  // A call that clobbers F leaves no flag value a later reader may assume.
  if (MI.isCall() && MI.modifiesRegister(Z80::F, &TRI))
    return AllFlagBits;
  return 0;
}

// The flags MI reads. An unknown reader of F conservatively reads all.
static uint8_t getReadFlags(const MachineInstr &MI,
                            const TargetRegisterInfo &TRI) {
  if (!MI.readsRegister(Z80::F, &TRI))
    return 0;
  switch (MI.getOpcode()) {
  case Z80::JQCC:
  case Z80::JRCC:
    switch (MI.getOperand(1).getImm()) {
    case Z80::COND_NZ: case Z80::COND_Z:
      return ZeroFlagBit;
    case Z80::COND_NC: case Z80::COND_C:
      return CarryFlagBit;
    case Z80::COND_PO: case Z80::COND_PE:
      return ParityOverflowFlagBit;
    case Z80::COND_P: case Z80::COND_M:
      return SignFlagBit;
    }
    return AllFlagBits;
  case Z80::ADC8ar: case Z80::ADC8ai: case Z80::ADC8ap: case Z80::ADC8ao:
  case Z80::SBC8ar: case Z80::SBC8ai: case Z80::SBC8ap: case Z80::SBC8ao:
  case Z80::ADC16aa: case Z80::ADC16ao: case Z80::ADC16as:
  case Z80::ADC24aa: case Z80::ADC24ao: case Z80::ADC24as:
  case Z80::SBC16aa: case Z80::SBC16ao: case Z80::SBC16as:
  case Z80::SBC24aa: case Z80::SBC24ao: case Z80::SBC24as:
  case Z80::RL8g: case Z80::RL8go: case Z80::RL8o: case Z80::RL8p:
  case Z80::RR8g: case Z80::RR8go: case Z80::RR8o: case Z80::RR8p:
  case Z80::RLA: case Z80::RRA: case Z80::CCF:
    return CarryFlagBit;
  }
  return AllFlagBits;
}

bool Z80::areFlagsDeadFrom(const MachineBasicBlock &MBB,
                           MachineBasicBlock::const_iterator I,
                           const TargetRegisterInfo &TRI,
                           bool IgnoreSignAndZero) {
  // Track which of the flags present at I may still hold their value. Each
  // block is rescanned only for flags not yet followed into it. MBB itself
  // is not marked, so a back edge to it rescans the instructions before I.
  struct Item {
    const MachineBasicBlock *MBB;
    MachineBasicBlock::const_iterator I;
    uint8_t Flags;
  };
  const uint8_t Flags =
      IgnoreSignAndZero ? AllFlagBits & ~(SignFlagBit | ZeroFlagBit)
                        : AllFlagBits;
  SmallVector<Item, 8> Work{{&MBB, I, Flags}};
  SmallDenseMap<const MachineBasicBlock *, uint8_t, 8> Followed;
  unsigned Budget = 256;
  while (!Work.empty()) {
    Item W = Work.pop_back_val();
    for (; W.Flags && W.I != W.MBB->end(); ++W.I) {
      const MachineInstr &MI = *W.I;
      if (MI.isDebugInstr())
        continue;
      if (!--Budget || (getReadFlags(MI, TRI) & W.Flags))
        return false;
      W.Flags &= ~getWrittenFlags(MI, TRI);
    }
    if (!W.Flags)
      continue;
    for (const MachineBasicBlock *Succ : W.MBB->successors()) {
      uint8_t &Done = Followed[Succ];
      uint8_t New = W.Flags & ~Done;
      if (!New)
        continue;
      Done |= New;
      Work.push_back({Succ, Succ->begin(), New});
    }
  }
  return true;
}

bool Z80::splitReg(
    unsigned ByteSize, unsigned Opc8, unsigned Opc16, unsigned Opc24,
    unsigned &RC, unsigned &LoOpc, unsigned &LoIdx, unsigned &HiOpc,
    unsigned &HiIdx, unsigned &HiOff, bool Has16BitEZ80Ops) {
  switch (ByteSize) {
  default: llvm_unreachable("Unexpected Size!");
  case 1:
    RC = Z80::R8RegClassID;
    LoOpc = HiOpc = Opc8;
    LoIdx = HiIdx = Z80::NoSubRegister;
    HiOff = 0;
    return false;
  case 2:
    if (Has16BitEZ80Ops) {
      RC = Z80::R16RegClassID;
      LoOpc = HiOpc = Opc16;
      LoIdx = HiIdx = Z80::NoSubRegister;
      HiOff = 0;
      return false;
    }
    RC = Z80::R16RegClassID;
    LoOpc = HiOpc = Opc8;
    LoIdx = Z80::sub_low;
    HiIdx = Z80::sub_high;
    HiOff = 1;
    return true;
  case 3:
    // Legalization should have taken care of this if we don't have eZ80 ops
    //assert(Is24Bit && HasEZ80Ops && "Need eZ80 24-bit load/store");
    RC = Z80::R24RegClassID;
    LoOpc = HiOpc = Opc24;
    LoIdx = HiIdx = Z80::NoSubRegister;
    HiOff = 0;
    return false;
  }
}

bool Z80InstrInfo::canExchange(MCRegister RegA, MCRegister RegB) const {
  // The only regs that can be directly exchanged are DE and HL, in any order.
  bool DE = false, HL = false;
  for (MCRegister Reg : {RegA, RegB}) {
    if (RI.isSubRegisterEq(Z80::UDE, Reg))
      DE = true;
    else if (RI.isSubRegisterEq(Z80::UHL, Reg))
      HL = true;
  }
  return DE && HL;
}

void Z80InstrInfo::copyRegister(MachineBasicBlock &MBB,
                                MachineBasicBlock::iterator MI,
                                const DebugLoc &DL, Register DstReg,
                                Register SrcReg, bool KillSrc) const {
  if (DstReg.isPhysical() && DstReg.isPhysical()) {
    copyPhysReg(MBB, MI, DL, DstReg, SrcReg, KillSrc);
    return;
  }
  // Identity copy.
  if (DstReg == SrcReg)
    return;
  BuildMI(MBB, MI, DL, get(TargetOpcode::COPY), DstReg)
      .addReg(SrcReg, getKillRegState(KillSrc));
}

void Z80InstrInfo::copyPhysReg(MachineBasicBlock &MBB,
                               MachineBasicBlock::iterator MI,
                               const DebugLoc &DL, Register DstReg,
                               Register SrcReg, bool KillSrc,
                               bool RenamableDest, bool RenamableSrc) const {
  assert(MCRegister::isPhysicalRegister(DstReg) &&
         MCRegister::isPhysicalRegister(SrcReg) &&
         "Expected physical registers");
  LLVM_DEBUG(dbgs() << RI.getName(DstReg) << " = " << RI.getName(SrcReg)
                    << '\n');
  /*for (auto Regs : {std::make_pair(DstReg, &SrcReg),
                    std::make_pair(SrcReg, &DstReg)}) {
    if (Z80::R8RegClass.contains(Regs.first) &&
        (Z80::R16RegClass.contains(*Regs.second) ||
         Z80::R24RegClass.contains(*Regs.second)))
      *Regs.second = RI.getSubReg(*Regs.second, Z80::sub_low);
  }*/
  // Identity copy.
  if (DstReg == SrcReg)
    return;
  // Copying from a super-register to one of its sub-registers is a no-op at
  // this stage (e.g. UBC -> BC); the sub-register already aliases the value.
  if (RI.isSubRegisterEq(SrcReg, DstReg))
    return;
  bool Is24Bit = Subtarget.is24Bit();
  if (Z80::R8RegClass.contains(DstReg, SrcReg)) {
    // Byte copy.
    if (Z80::G8RegClass.contains(DstReg, SrcReg)) {
      // Neither are index registers.
      BuildMI(MBB, MI, DL, get(Z80::LD8gg), DstReg)
        .addReg(SrcReg, getKillRegState(KillSrc));
    } else if (Z80::I8RegClass.contains(DstReg, SrcReg)) {
      assert(Subtarget.hasIndexHalfRegs() && "Need  index half registers");
      // Both are index registers.
      if (Z80::X8RegClass.contains(DstReg, SrcReg)) {
        BuildMI(MBB, MI, DL, get(Z80::LD8xx), DstReg)
          .addReg(SrcReg, getKillRegState(KillSrc));
      } else if (Z80::Y8RegClass.contains(DstReg, SrcReg)) {
        BuildMI(MBB, MI, DL, get(Z80::LD8yy), DstReg)
          .addReg(SrcReg, getKillRegState(KillSrc));
      } else {
        // We are copying between different index registers, so we need to use
        // an intermediate register.
        applySPAdjust(
            *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF)));
        BuildMI(MBB, MI, DL, get(Z80::X8RegClass.contains(SrcReg) ? Z80::LD8xx
                                                                  : Z80::LD8yy),
                Z80::A).addReg(SrcReg, getKillRegState(KillSrc));
        BuildMI(MBB, MI, DL, get(Z80::X8RegClass.contains(DstReg) ? Z80::LD8xx
                                                                  : Z80::LD8yy),
                DstReg).addReg(Z80::A);
        applySPAdjust(
            *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
      }
    } else {
      assert(Subtarget.hasIndexHalfRegs() && "Need  index half registers");
      // Only one is an index register, which isn't directly possible if one of
      // them is from HL.  If so, surround with EX DE,HL and use DE instead.
      bool NeedEX = false;
      for (Register *Reg : {&DstReg, &SrcReg}) {
        switch (*Reg) {
        case Z80::H: *Reg = Z80::D; NeedEX = true; break;
        case Z80::L: *Reg = Z80::E; NeedEX = true; break;
        }
      }
      unsigned ExOpc = Is24Bit ? Z80::EX24DE : Z80::EX16DE;
      LiveRegUnits Live(RI);
      if (NeedEX) {
        Live.addLiveOuts(MBB);
        for (auto I = MBB.end(); I != MI;)
          Live.stepBackward(*--I);
      }
      if (NeedEX) {
        // If the prev instr was an EX DE,HL, just kill it.
        if (MI == MBB.begin() || std::prev(MI)->getOpcode() != ExOpc) {
          auto Ex = BuildMI(MBB, MI, DL, get(ExOpc));
          // The exchange carries the original HL source into DE, and may
          // preserve live DE across the byte copy. Only dead inputs are undef.
          for (MCRegister Reg : {Is24Bit ? Z80::UDE : Z80::DE,
                                 Is24Bit ? Z80::UHL : Z80::HL})
            if (Live.available(Reg))
              Ex->findRegisterUseOperand(Reg, &RI)->setIsUndef();
        } else
          std::prev(MI)->eraseFromParent();
      }
      BuildMI(MBB, MI, DL,
              get(Z80::X8RegClass.contains(DstReg, SrcReg) ? Z80::LD8xx
                                                           : Z80::LD8yy),
              DstReg).addReg(SrcReg, getKillRegState(KillSrc));
      if (NeedEX) {
        auto Ex = BuildMI(MBB, MI, DL, get(ExOpc));
        MCRegister HL = Is24Bit ? Z80::UHL : Z80::HL;
        if (Live.available(Is24Bit ? Z80::UDE : Z80::DE))
          Ex->findRegisterUseOperand(HL, &RI)->setIsUndef();

        // A partial write to HL can carry an implicit read of the old
        // super-register. The opening exchange already moved that value
        // into DE (or cancelled a preceding exchange). Don't transfer the
        // read to the closing exchange, where HL holds the old DE instead.
        if (MI != MBB.end() && MI->isCopy() &&
            RI.isSubRegisterEq(HL, MI->getOperand(0).getReg()) &&
            RI.isSubRegisterEq(MI->getOperand(1).getReg(), SrcReg)) {
          int Idx = MI->findRegisterUseOperandIdx(HL, nullptr);
          if (Idx >= 2)
            MI->removeOperand(Idx);
        }
      }
    }
    return;
  }
  // Specialized byte copy.
  if (DstReg == Z80::F) {
    // Copies to F.
    bool NeedEX = false;
    switch (SrcReg) {
    case Z80::H: SrcReg = Z80::D; NeedEX = true; break;
    case Z80::L: SrcReg = Z80::E; NeedEX = true; break;
    }
    Register TempReg = Is24Bit ? Z80::UHL : Z80::HL;
    if (NeedEX)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(Is24Bit ? Z80::UDE : Z80::DE, RegState::ImplicitDefine)
          .addReg(TempReg, RegState::ImplicitDefine);
    applySPAdjust(
        *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
             .addReg(TempReg, RegState::Undef));
    copyPhysReg(MBB, MI, DL, Z80::L, SrcReg, KillSrc);
    BuildMI(MBB, MI, DL, get(TargetOpcode::COPY), Z80::H)
        .addReg(Z80::A, RegState::Undef); // Preserve A
    BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa), TempReg)
        .addReg(TempReg, RegState::Undef);
    applySPAdjust(
        *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    if (NeedEX)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(Is24Bit ? Z80::UDE : Z80::DE, RegState::ImplicitDefine)
          .addReg(TempReg, RegState::ImplicitDefine);
    return;
  }
  if (SrcReg == Z80::F) {
    // Copies from F.
    bool NeedEX = false;
    switch (DstReg) {
    case Z80::H: DstReg = Z80::D; NeedEX = true; break;
    case Z80::L: DstReg = Z80::E; NeedEX = true; break;
    }
    Register TempReg = Is24Bit ? Z80::UHL : Z80::HL;
    if (NeedEX)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(Is24Bit ? Z80::UDE : Z80::DE, RegState::ImplicitDefine)
          .addReg(TempReg, RegState::ImplicitDefine);
    applySPAdjust(
        *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF)));
    BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa), TempReg)
        .addReg(TempReg, RegState::Undef);
    copyPhysReg(MBB, MI, DL, DstReg, Z80::L, KillSrc);
    applySPAdjust(*BuildMI(MBB, MI, DL,
                           get(Is24Bit ? Z80::POP24r : Z80::POP16r), TempReg));
    if (NeedEX)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(Is24Bit ? Z80::UDE : Z80::DE, RegState::ImplicitDefine)
          .addReg(TempReg, RegState::ImplicitDefine);
    return;
  }
  // Specialized word copy.
  if (DstReg == Z80::SPS || DstReg == Z80::SPL) {
    // Copies to SP.
    assert((Z80::A16RegClass.contains(SrcReg) || SrcReg == Z80::DE ||
            Z80::A24RegClass.contains(SrcReg) || SrcReg == Z80::UDE) &&
           "Unimplemented");
    Is24Bit |= DstReg == Z80::SPL;
    MCRegister ExReg;
    if (SrcReg == Z80::DE || SrcReg == Z80::UDE) {
      ExReg = SrcReg;
      SrcReg = SrcReg == Z80::DE ? Z80::HL : Z80::UHL;
    }
    if (ExReg)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(ExReg, RegState::ImplicitDefine)
          .addReg(SrcReg, RegState::ImplicitKill);
    BuildMI(MBB, MI, DL, get(DstReg == Z80::SPL ? Z80::LD24sa : Z80::LD16sa))
        .addReg(SrcReg, getKillRegState(KillSrc));
    if (ExReg)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(ExReg, RegState::ImplicitDefine)
          .addReg(SrcReg, RegState::ImplicitDefine);
    return;
  }
  if (SrcReg == Z80::SPL || SrcReg == Z80::SPS) {
    // Copies from SP need ADD, which must not clobber a live condition.
    Is24Bit |= SrcReg == Z80::SPL;
    LiveRegUnits Live(RI);
    Live.addLiveOuts(MBB);
    for (auto I = MBB.end(); I != MI;)
      Live.stepBackward(*--I);
    bool SaveFlags = !Live.available(Z80::F);
    unsigned SlotSize = Is24Bit ? 3 : 2;
    if (SaveFlags) {
      auto SaveAF = BuildMI(MBB, MI, DL,
                            get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF));
      if (Live.available(Z80::A)) {
        SaveAF->findRegisterUseOperand(Z80::AF, &RI)->setIsUndef();
        SaveAF.addReg(Z80::F, RegState::Implicit);
      }
      applySPAdjust(*SaveAF);
    }
    MCRegister PopReg, CopyReg, ExReg;
    if (DstReg == Z80::UBC || DstReg == Z80::BC) {
      // Only save HL and exchange it back if its old value is live.
      // Otherwise compute SP in HL and copy the result directly to BC.
      MCRegister HL = Is24Bit ? Z80::UHL : Z80::HL;
      if (MBB.getParent()->getRegInfo().tracksLiveness() &&
          Live.available(HL)) {
        CopyReg = DstReg;
      } else {
        PopReg = DstReg;
        applySPAdjust(
            *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
                 .addReg(HL));
      }
      DstReg = HL;
    } else if (DstReg == Z80::UDE || DstReg == Z80::DE) {
      ExReg = DstReg;
      DstReg = Is24Bit ? Z80::UHL : Z80::HL;
      auto Ex = BuildMI(MBB, MI, DL,
                        get(Is24Bit ? Z80::EX24DE : Z80::EX16DE));
      // The old DE value is overwritten. Only retain old HL when the final
      // exchange needs to restore it for a later use.
      Ex->findRegisterUseOperand(ExReg, &RI)->setIsUndef();
      Ex->findRegisterDefOperand(DstReg, &RI)->setIsDead();
      if (Live.available(DstReg)) {
        Ex->findRegisterUseOperand(DstReg, &RI)->setIsUndef();
        Ex->findRegisterDefOperand(ExReg, &RI)->setIsDead();
      }
    }
    BuildMI(MBB, MI, DL, get(Subtarget.is24Bit() ? Z80::LD24ri : Z80::LD16ri),
            DstReg).addImm((PopReg ? SlotSize : 0) +
                           (SaveFlags ? SlotSize : 0));
    BuildMI(MBB, MI, DL, get(SrcReg == Z80::SPL ? Z80::ADD24as : Z80::ADD16as),
            DstReg).addReg(DstReg)->addRegisterDead(Z80::F, &getRegisterInfo());
    if (CopyReg) {
      copyPhysReg(MBB, MI, DL, CopyReg, DstReg, /*KillSrc=*/true);
    } else if (PopReg) {
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa), DstReg)
          .addReg(DstReg);
      applySPAdjust(*BuildMI(MBB, MI, DL,
                             get(Is24Bit ? Z80::POP24r : Z80::POP16r), PopReg));
    } else if (ExReg) {
      auto Ex = BuildMI(MBB, MI, DL,
                        get(Is24Bit ? Z80::EX24DE : Z80::EX16DE));
      Ex->findRegisterUseOperand(DstReg, &RI)->setIsKill();
      if (Live.available(DstReg)) {
        Ex->findRegisterUseOperand(ExReg, &RI)->setIsUndef();
        Ex->findRegisterDefOperand(DstReg, &RI)->setIsDead();
      }
    }
    if (SaveFlags)
      applySPAdjust(
          *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    return;
  }
  // ADL word copies involving an index register can otherwise require two
  // prefixed byte moves and two exchanges. Use the full register when the
  // copy also defines its upper byte, or that byte is dead.
  if (Subtarget.has24BitEZ80Ops() &&
      Z80::R16RegClass.contains(DstReg, SrcReg) &&
      (Z80::I16RegClass.contains(SrcReg) ||
       (Z80::I16RegClass.contains(DstReg) && MBB.getParent()->getFunction().hasOptSize())) &&
      (MI == MBB.end() || !MI->isBundled()) &&
      MBB.getParent()->getRegInfo().tracksLiveness()) {
    MCRegister Dst = RI.getMatchingSuperReg(DstReg, Z80::sub_short, &Z80::R24RegClass);
    MCRegister Src = RI.getMatchingSuperReg(SrcReg, Z80::sub_short, &Z80::R24RegClass);

    LiveRegUnits Live(RI);
    Live.addLiveOuts(MBB);
    for (auto I = MBB.end(); I != MI;)
      Live.stepBackward(*--I);

    if (Live.available(RI.getSubReg(Dst, Z80::sub_upper))) {
      // Only the low word is required to be defined on entry. Keep that
      // dependency explicit even when the full register is unavailable.
      unsigned Flags = RegState::Implicit | getKillRegState(KillSrc);
      if (Z80::I16RegClass.contains(SrcReg)) {
        BuildMI(MBB, MI, DL, get(Z80::LEA24ro), Dst).addReg(Src, RegState::Undef).addImm(0).addReg(SrcReg, Flags);
      } else {
        applySPAdjust(*BuildMI(MBB, MI, DL, get(Z80::PUSH24r)).addReg(Src, RegState::Undef).addReg(SrcReg, Flags));
        applySPAdjust(*BuildMI(MBB, MI, DL, get(Z80::POP24r), Dst));
      }
      return;
    }
  }
  Is24Bit = Z80::R24RegClass.contains(DstReg, SrcReg);
  if (Is24Bit == Subtarget.is24Bit()) {
    // Special case DE/HL = HL/DE<kill> as EX DE,HL.
    if (KillSrc && canExchange(DstReg, SrcReg)) {
      unsigned ExOpc = Is24Bit ? Z80::EX24DE : Z80::EX16DE;
      // If the prev instr was also EX DE,HL, they cancel out
      // Delete the previous one and skip emitting this one
      if (MI != MBB.begin() && std::prev(MI)->getOpcode() == ExOpc) {
        std::prev(MI)->eraseFromParent();
        return;
      }
      MachineInstrBuilder MIB = BuildMI(MBB, MI, DL, get(ExOpc));
      MIB->findRegisterUseOperand(SrcReg, nullptr)->setIsKill();
      MIB->findRegisterDefOperand(SrcReg, /*TRI=*/nullptr, /*isDead=*/false,
                                  /*Overlap=*/false)
          ->setIsDead();
      MIB->findRegisterUseOperand(DstReg, nullptr)->setIsUndef();
      return;
    }
    bool IsSrcIndexReg = Z80::I16RegClass.contains(SrcReg) ||
                         Z80::I24RegClass.contains(SrcReg);

    LLVM_DEBUG(dbgs() << "copyPhysReg: Is24Bit=" << Is24Bit
                      << " hasEZ80Ops=" << Subtarget.hasEZ80Ops()
                      << " IsSrcIndexReg=" << IsSrcIndexReg
                      << " Src=" << RI.getName(SrcReg) << "\n");

    // Special case copies from index registers when we have eZ80 ops.
    if (Subtarget.hasEZ80Ops() && IsSrcIndexReg) {
      LLVM_DEBUG(dbgs() << "  Emitting LEA copy\n");
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::LEA24ro : Z80::LEA16ro), DstReg)
        .addReg(SrcReg, getKillRegState(KillSrc)).addImm(0);
      return;
    }

    // If both are 24-bit then the upper byte needs to be preserved.
    // Otherwise copies of index registers may need to use this method if:
    // - We are optimizing for size and exactly one reg is an index reg because
    //     PUSH SrcReg \ POP DstReg is (2 + NumIndexRegs) bytes but slower
    //     LD DstRegLo,SrcRegLo \ LD DstRegHi,SrcRegHi is 4 bytes but faster
    // - We don't have undocumented half index copies
    bool IsDstIndexReg = Z80::I16RegClass.contains(DstReg) ||
                         Z80::I24RegClass.contains(DstReg);
    unsigned NumIndexRegs = IsSrcIndexReg + IsDstIndexReg;
    bool OptSize = MBB.getParent()->getFunction().hasOptSize();
    if (Is24Bit || (NumIndexRegs == 1 && OptSize) ||
        (NumIndexRegs && !Subtarget.hasIndexHalfRegs())) {
      applySPAdjust(
          *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
               .addReg(SrcReg, getKillRegState(KillSrc)));
      applySPAdjust(*BuildMI(MBB, MI, DL,
                             get(Is24Bit ? Z80::POP24r : Z80::POP16r), DstReg));
      return;
    }
  }
  // Otherwise, implement as two copies. A 16-bit copy should copy high and low
  // 8 bits separately.
  auto CopyTuple = [&](ArrayRef<unsigned> SubRegIndices) {
    for (unsigned I = 0, E = SubRegIndices.size(); I != E; ++I) {
      bool KillThis = KillSrc && (I + 1 == E);
      copyPhysReg(MBB, MI, DL, RI.getSubReg(DstReg, SubRegIndices[I]),
                  RI.getSubReg(SrcReg, SubRegIndices[I]), KillThis);
    }
    --MI;
    MI->addRegisterDefined(DstReg, &RI);
  };

  if (Z80::R32_16RegClass.contains(DstReg, SrcReg)) {
    CopyTuple({Z80::sub_short, Z80::sub_word1});
    return;
  }
  if (Z80::R32_24RegClass.contains(DstReg, SrcReg)) {
    CopyTuple({Z80::sub_low24, Z80::sub_high8});
    return;
  }
  if (Z80::R48_24RegClass.contains(DstReg, SrcReg)) {
    CopyTuple({Z80::sub_low24, Z80::sub_mid24});
    return;
  }
  if (Z80::R64_16RegClass.contains(DstReg, SrcReg)) {
    CopyTuple({Z80::sub_short, Z80::sub_word1, Z80::sub_word2, Z80::sub_word3});
    return;
  }
  if (Z80::R64_24RegClass.contains(DstReg, SrcReg)) {
    CopyTuple({Z80::sub_low24, Z80::sub_mid24, Z80::sub_word3});
    return;
  }

  // Allow narrowing copies by selecting the low sub-register first.
  // This is needed for patterns like A <- UHL after regalloc.
  if (Z80::R8RegClass.contains(DstReg) &&
      (Z80::R16RegClass.contains(SrcReg) || Z80::R24RegClass.contains(SrcReg))) {
    copyPhysReg(MBB, MI, DL, DstReg, RI.getSubReg(SrcReg, Z80::sub_low),
                KillSrc);
    return;
  }
  if (Z80::R16RegClass.contains(DstReg) && Z80::R24RegClass.contains(SrcReg)) {
    copyPhysReg(MBB, MI, DL, DstReg, RI.getSubReg(SrcReg, Z80::sub_short),
                KillSrc);
    return;
  }

  assert(Z80::R16RegClass.contains(DstReg, SrcReg) && "Unknown copy width");
  unsigned SubLo = Z80::sub_low;
  unsigned SubHi = Z80::sub_high;
  MCRegister DstLoReg = RI.getSubReg(DstReg, SubLo);
  MCRegister SrcLoReg = RI.getSubReg(SrcReg, SubLo);
  MCRegister DstHiReg = RI.getSubReg(DstReg, SubHi);
  MCRegister SrcHiReg = RI.getSubReg(SrcReg, SubHi);
/*bool DstLoSrcHiOverlap = RI.regsOverlap(DstLoReg, SrcHiReg);
  bool SrcLoDstHiOverlap = RI.regsOverlap(SrcLoReg, DstHiReg);
  if (DstLoSrcHiOverlap && SrcLoDstHiOverlap) {
    assert(KillSrc &&
           "Both parts of SrcReg and DstReg overlap but not killing source!");
    // e.g. EUHL = LUDE so just swap the operands
    MCRegister OtherReg;
    if (canExchange(DstLoReg, SrcLoReg)) {
      BuildMI(MBB, MI, DL, get(Subtarget.is24Bit() ? Z80::EX24DE : Z80::EX16DE))
          .addReg(DstReg, RegState::ImplicitDefine)
          .addReg(SrcReg, RegState::ImplicitKill);
    } else if ((OtherReg = DstLoReg, RI.isSubRegisterEq(Z80::UHL, SrcLoReg)) ||
               (OtherReg = SrcLoReg, RI.isSubRegisterEq(Z80::UHL, DstLoReg))) {
      applySPAdjust(
          BuildMI(MBB, MI, DL,
                  get(Subtarget.is24Bit() ? Z80::PUSH24r : Z80::PUSH16r))
              .addReg(OtherReg, RegState::Kill));
      BuildMI(MBB, MI, DL,
              get(Subtarget.is24Bit() ? Z80::EX24sa : Z80::EX16sa));
      applySPAdjust(BuildMI(
          MBB, MI, DL, get(Subtarget.is24Bit() ? Z80::POP24r : Z80::POP16r),
          OtherReg));
    } else {
      applySPAdjust(
          BuildMI(MBB, MI, DL,
                  get(Subtarget.is24Bit() ? Z80::PUSH24r : Z80::PUSH16r))
              .addReg(SrcLoReg, RegState::Kill));
      applySPAdjust(
          BuildMI(MBB, MI, DL,
                  get(Subtarget.is24Bit() ? Z80::PUSH24r : Z80::PUSH16r))
              .addReg(DstLoReg, RegState::Kill));
      applySPAdjust(BuildMI(
          MBB, MI, DL, get(Subtarget.is24Bit() ? Z80::POP24r : Z80::POP16r),
          SrcLoReg));
      applySPAdjust(BuildMI(
          MBB, MI, DL, get(Subtarget.is24Bit() ? Z80::POP24r : Z80::POP16r),
          DstLoReg));
    }
    // Check if top needs to be moved (e.g. EUHL = HUDE).
    unsigned DstHiIdx = RI.getSubRegIndex(SrcLoReg, DstHiReg);
    unsigned SrcHiIdx = RI.getSubRegIndex(DstLoReg, SrcHiReg);
    if (DstHiIdx != SrcHiIdx)
      copyPhysReg(MBB, MI, DL, DstHiReg,
                  RI.getSubReg(DstLoReg, SrcHiIdx), KillSrc);
  } else if (DstLoSrcHiOverlap) {
    // Copy out SrcHi before SrcLo overwrites it.
    copyPhysReg(MBB, MI, DL, DstHiReg, SrcHiReg, KillSrc);
    copyPhysReg(MBB, MI, DL, DstLoReg, SrcLoReg, KillSrc);
  } else*/ {
    // If SrcLoDstHiOverlap then copy out SrcLo before SrcHi overwrites it,
    // otherwise the order doesn't matter.
    copyPhysReg(MBB, MI, DL, DstLoReg, SrcLoReg, KillSrc);
    copyPhysReg(MBB, MI, DL, DstHiReg, SrcHiReg, KillSrc);
  }
  --MI;
  MI->addRegisterDefined(DstReg, &RI);
  if (KillSrc)
    MI->addRegisterKilled(SrcReg, &RI, true);
}

void Z80InstrInfo::storeRegToStackSlot(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI, Register SrcReg,
    bool IsKill, int FI, const TargetRegisterClass *TRC, Register VReg,
    MachineInstr::MIFlag Flags) const {
  const DebugLoc &DL = MBB.findDebugLoc(MI);
  bool Is24Bit = Subtarget.is24Bit();

  // Special cases
  switch (SrcReg) {
  case Z80::F: {
    Register TempReg = Is24Bit ? Z80::UHL : Z80::HL;
    applySPAdjust(
        *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF)));
    BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa), TempReg)
        .addReg(TempReg, RegState::Undef);
    storeRegToStackSlot(MBB, MI, Z80::L, true, FI, &Z80::R8RegClass, VReg);
    applySPAdjust(*BuildMI(MBB, MI, DL,
                           get(Is24Bit ? Z80::POP24r : Z80::POP16r), TempReg));
    return;
  }
  }

  unsigned Opc;
  switch (RI.getSpillSize(*TRC)) {
  default:
    llvm_unreachable("Unexpected regclass size");
  case 1:
    Opc = Z80::LD8or;
    break;
  case 2:
    Opc = Subtarget.has16BitEZ80Ops() ? Z80::LD16or : Z80::LD88or;
    break;
  case 3:
    assert(Is24Bit && "Only 24-bit should have 3 byte stack slots");
    Opc = Z80::LD24or;
    break;
  case 4: {
    if (Is24Bit) {
      // s32 (24+8) store low24, then high8
      BuildMI(MBB, MI, DL, get(Z80::LD24or))
          .addFrameIndex(FI)
          .addImm(0)
          .addReg(SrcReg, 0, Z80::sub_low24);
      BuildMI(MBB, MI, DL, get(Z80::LD8or))
          .addFrameIndex(FI)
          .addImm(3)
          .addReg(SrcReg, getKillRegState(IsKill), Z80::sub_high8);
      return;
    }

    // s32 (16+16) store word0, then word1
    unsigned Store16 = Subtarget.has16BitEZ80Ops() ? Z80::LD16or : Z80::LD88or;
    BuildMI(MBB, MI, DL, get(Store16))
        .addFrameIndex(FI)
        .addImm(0)
        .addReg(SrcReg, 0, Z80::sub_short);
    BuildMI(MBB, MI, DL, get(Store16))
        .addFrameIndex(FI)
        .addImm(2)
        .addReg(SrcReg, getKillRegState(IsKill), Z80::sub_word1);
    return;
  }
  case 6: {
    assert(Is24Bit && "Only 24-bit should have 6 byte stack slots");
    // s48 (24+24) store low24, then high24
    BuildMI(MBB, MI, DL, get(Z80::LD24or))
        .addFrameIndex(FI)
        .addImm(0)
        .addReg(SrcReg, 0, Z80::sub_low24);
    BuildMI(MBB, MI, DL, get(Z80::LD24or))
        .addFrameIndex(FI)
        .addImm(3)
        .addReg(SrcReg, getKillRegState(IsKill), Z80::sub_mid24);
    return;
  }
  case 8: {
    if (Is24Bit) {
      // s64 (24+24+16) store low24, mid24, then high16
      unsigned Store16 =
          Subtarget.has16BitEZ80Ops() ? Z80::LD16or : Z80::LD88or;
      BuildMI(MBB, MI, DL, get(Z80::LD24or))
          .addFrameIndex(FI)
          .addImm(0)
          .addReg(SrcReg, 0, Z80::sub_low24);
      BuildMI(MBB, MI, DL, get(Z80::LD24or))
          .addFrameIndex(FI)
          .addImm(3)
          .addReg(SrcReg, 0, Z80::sub_mid24);
      BuildMI(MBB, MI, DL, get(Store16))
          .addFrameIndex(FI)
          .addImm(6)
          .addReg(SrcReg, getKillRegState(IsKill), Z80::sub_word3);
      return;
    }

    // s64 (16+16+16+16) store word0..word3
    unsigned Store16 = Subtarget.has16BitEZ80Ops() ? Z80::LD16or : Z80::LD88or;
    BuildMI(MBB, MI, DL, get(Store16))
        .addFrameIndex(FI)
        .addImm(0)
        .addReg(SrcReg, 0, Z80::sub_short);
    BuildMI(MBB, MI, DL, get(Store16))
        .addFrameIndex(FI)
        .addImm(2)
        .addReg(SrcReg, 0, Z80::sub_word1);
    BuildMI(MBB, MI, DL, get(Store16))
        .addFrameIndex(FI)
        .addImm(4)
        .addReg(SrcReg, 0, Z80::sub_word2);
    BuildMI(MBB, MI, DL, get(Store16))
        .addFrameIndex(FI)
        .addImm(6)
        .addReg(SrcReg, getKillRegState(IsKill), Z80::sub_word3);
    return;
  }
  }

  if (Is24Bit && Opc == Z80::LD24or && SrcReg.isPhysical())
    if (auto SuperReg = RI.getMatchingSuperReg(
            SrcReg, Z80::sub_short, &Z80::R24RegClass))
      SrcReg = SuperReg;

  BuildMI(MBB, MI, DL, get(Opc))
      .addFrameIndex(FI).addImm(0).addReg(SrcReg, getKillRegState(IsKill));
}

void Z80InstrInfo::loadRegFromStackSlot(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI, Register DstReg,
    int FI, const TargetRegisterClass *TRC, Register VReg, unsigned SubReg,
    MachineInstr::MIFlag Flags) const {
  const DebugLoc &DL = MBB.findDebugLoc(MI);
  bool Is24Bit = Subtarget.is24Bit();

  // Special cases
  switch (DstReg) {
  case Z80::F: {
    Register TempReg = Is24Bit ? Z80::UHL : Z80::HL;
    applySPAdjust(
        *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
             .addReg(TempReg, RegState::Undef));
    loadRegFromStackSlot(MBB, MI, Z80::L, FI, &Z80::R8RegClass, VReg);
    BuildMI(MBB, MI, DL, get(TargetOpcode::COPY), Z80::H)
        .addReg(Z80::A, RegState::Undef); // Preserve A
    BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa), TempReg)
        .addReg(TempReg, RegState::Undef);
    applySPAdjust(
        *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    return;
  }
  }

  unsigned Opc;
  switch (RI.getSpillSize(*TRC)) {
  default:
    llvm_unreachable("Unexpected regclass size");
  case 1:
    Opc = Z80::LD8ro;
    break;
  case 2:
    Opc = Subtarget.has16BitEZ80Ops() ? Z80::LD16ro : Z80::LD88ro;
    break;
  case 3:
    assert(Is24Bit && "Only 24-bit should have 3 byte stack slots");
    Opc = Z80::LD24ro;
    if (DstReg.isPhysical())
      if (auto SuperReg = RI.getMatchingSuperReg(DstReg, Z80::sub_short,
                                                &Z80::R24RegClass))
        DstReg = SuperReg;
    break;
  case 4: {
    MachineRegisterInfo &MRI = MBB.getParent()->getRegInfo();
    if (Is24Bit) {
      Register Lo24 = MRI.createVirtualRegister(&Z80::R24RegClass);
      Register Hi8 = MRI.createVirtualRegister(&Z80::R8RegClass);
      BuildMI(MBB, MI, DL, get(Z80::LD24ro), Lo24).addFrameIndex(FI).addImm(0);
      BuildMI(MBB, MI, DL, get(Z80::LD8ro), Hi8).addFrameIndex(FI).addImm(3);
      BuildMI(MBB, MI, DL, get(TargetOpcode::REG_SEQUENCE), DstReg)
          .addReg(Lo24)
          .addImm(Z80::sub_low24)
          .addReg(Hi8)
          .addImm(Z80::sub_high8);
      return;
    }

    unsigned Load16 = Subtarget.has16BitEZ80Ops() ? Z80::LD16ro : Z80::LD88ro;
    Register W0 = MRI.createVirtualRegister(&Z80::R16RegClass);
    Register W1 = MRI.createVirtualRegister(&Z80::R16RegClass);
    BuildMI(MBB, MI, DL, get(Load16), W0).addFrameIndex(FI).addImm(0);
    BuildMI(MBB, MI, DL, get(Load16), W1).addFrameIndex(FI).addImm(2);
    BuildMI(MBB, MI, DL, get(TargetOpcode::REG_SEQUENCE), DstReg)
        .addReg(W0)
        .addImm(Z80::sub_short)
        .addReg(W1)
        .addImm(Z80::sub_word1);
    return;
  }
  case 6: {
    assert(Is24Bit && "Only 24-bit should have 6 byte stack slots");
    MachineRegisterInfo &MRI = MBB.getParent()->getRegInfo();
    Register Lo24 = MRI.createVirtualRegister(&Z80::R24RegClass);
    Register Hi24 = MRI.createVirtualRegister(&Z80::R24RegClass);
    BuildMI(MBB, MI, DL, get(Z80::LD24ro), Lo24).addFrameIndex(FI).addImm(0);
    BuildMI(MBB, MI, DL, get(Z80::LD24ro), Hi24).addFrameIndex(FI).addImm(3);
    BuildMI(MBB, MI, DL, get(TargetOpcode::REG_SEQUENCE), DstReg)
        .addReg(Lo24)
        .addImm(Z80::sub_low24)
        .addReg(Hi24)
        .addImm(Z80::sub_mid24);
    return;
  }
  case 8: {
    MachineRegisterInfo &MRI = MBB.getParent()->getRegInfo();
    if (Is24Bit) {
      unsigned Load16 =
          Subtarget.has16BitEZ80Ops() ? Z80::LD16ro : Z80::LD88ro;
      Register Lo24 = MRI.createVirtualRegister(&Z80::R24RegClass);
      Register Mid24 = MRI.createVirtualRegister(&Z80::R24RegClass);
      Register Hi16 = MRI.createVirtualRegister(&Z80::R16RegClass);
      BuildMI(MBB, MI, DL, get(Z80::LD24ro), Lo24).addFrameIndex(FI).addImm(0);
      BuildMI(MBB, MI, DL, get(Z80::LD24ro), Mid24).addFrameIndex(FI).addImm(3);
      BuildMI(MBB, MI, DL, get(Load16), Hi16).addFrameIndex(FI).addImm(6);
      BuildMI(MBB, MI, DL, get(TargetOpcode::REG_SEQUENCE), DstReg)
          .addReg(Lo24)
          .addImm(Z80::sub_low24)
          .addReg(Mid24)
          .addImm(Z80::sub_mid24)
          .addReg(Hi16)
          .addImm(Z80::sub_word3);
      return;
    }

    unsigned Load16 = Subtarget.has16BitEZ80Ops() ? Z80::LD16ro : Z80::LD88ro;
    Register W0 = MRI.createVirtualRegister(&Z80::R16RegClass);
    Register W1 = MRI.createVirtualRegister(&Z80::R16RegClass);
    Register W2 = MRI.createVirtualRegister(&Z80::R16RegClass);
    Register W3 = MRI.createVirtualRegister(&Z80::R16RegClass);
    BuildMI(MBB, MI, DL, get(Load16), W0).addFrameIndex(FI).addImm(0);
    BuildMI(MBB, MI, DL, get(Load16), W1).addFrameIndex(FI).addImm(2);
    BuildMI(MBB, MI, DL, get(Load16), W2).addFrameIndex(FI).addImm(4);
    BuildMI(MBB, MI, DL, get(Load16), W3).addFrameIndex(FI).addImm(6);
    BuildMI(MBB, MI, DL, get(TargetOpcode::REG_SEQUENCE), DstReg)
        .addReg(W0)
        .addImm(Z80::sub_short)
        .addReg(W1)
        .addImm(Z80::sub_word1)
        .addReg(W2)
        .addImm(Z80::sub_word2)
        .addReg(W3)
        .addImm(Z80::sub_word3);
    return;
  }
  }
  BuildMI(MBB, MI, DL, get(Opc), DstReg).addFrameIndex(FI).addImm(0);
}

/// Return true and the FrameIndex if the specified
/// operand and follow operands form a reference to the stack frame.
bool Z80InstrInfo::isFrameOperand(const MachineInstr &MI, unsigned int Op,
                                  int &FrameIndex) const {
  if (MI.getOperand(Op).isFI() &&
      MI.getOperand(Op + 1).isImm() && MI.getOperand(Op + 1).getImm() == 0) {
    FrameIndex = MI.getOperand(Op).getIndex();
    return true;
  }
  return false;
}

static bool isFrameLoadOpcode(int Opcode) {
  switch (Opcode) {
  default:
    return false;
  case Z80::LD8ro:
  case Z80::LD8go:
  case Z80::LD16ro:
  case Z80::LD88ro:
  case Z80::LD24ro:
    return true;
  }
}
Register Z80InstrInfo::isLoadFromStackSlot(const MachineInstr &MI,
                                           int &FrameIndex) const {
  if (isFrameLoadOpcode(MI.getOpcode()) && !MI.getOperand(0).getSubReg() &&
      isFrameOperand(MI, 1, FrameIndex))
    return MI.getOperand(0).getReg();
  return 0;
}


static Register findUnusedOrCreateRegister(const TargetRegisterClass *RC,
                                           MachineRegisterInfo &MRI,
                                           RegScavenger *RS = nullptr) {
  return RS ? RS->FindUnusedReg(RC) : MRI.createVirtualRegister(RC);
}
static Register createIfVirtual(Register Reg, MachineRegisterInfo &MRI) {
  return Reg.isPhysical() ? Reg
                          : MRI.createVirtualRegister(MRI.getRegClass(Reg));
}

static void canonicalizePhysRegsTo24Bit(MachineInstr &MI,
                                        const TargetRegisterInfo &TRI) {
  switch (MI.getOpcode()) {
  default:
    return;
  case Z80::LD24ri:
  case Z80::LD24rm:
  case Z80::LD24ro:
  case Z80::LD24rp:
  case Z80::LD24or:
  case Z80::LD24pr:
  case Z80::LEA24ro:
  case Z80::ADD24ao:
  case Z80::Sub24ao:
  case Z80::Cmp24ao:
    break;
  }

  for (MachineOperand &MO : MI.operands()) {
    if (!MO.isReg() || !MO.getReg().isPhysical() || MO.getSubReg())
      continue;
    Register Reg = MO.getReg();
    if (Z80::R24RegClass.contains(Reg))
      continue;
    if (MCRegister Super =
            TRI.getMatchingSuperReg(Reg, Z80::sub_short, &Z80::R24RegClass))
      MO.setReg(Super);
  }
}
bool Z80InstrInfo::rewriteFrameIndex(MachineInstr &MI, unsigned FIOperandNum,
                                     Register BaseReg, int64_t Offset,
                                     RegScavenger *RS, int SPAdj) const {
  MachineBasicBlock::iterator II(MI);
  MachineBasicBlock &MBB = *MI.getParent();
  MachineFunction &MF = *MBB.getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const Z80RegisterInfo &TRI = getRegisterInfo();
  DebugLoc DL = MI.getDebugLoc();
  bool Is24Bit = Subtarget.is24Bit();
  int FrameIndex = MI.getOperand(FIOperandNum).isFI()
                       ? MI.getOperand(FIOperandNum).getIndex()
                       : 0;
  int64_t InstrOffset = TRI.getFrameIndexInstrOffset(&MI, FIOperandNum);
  int64_t NewOffset = Offset + InstrOffset;

  unsigned Opc = MI.getOpcode();
  bool IllegalLEA = Opc == Z80::LEA16ro && !Subtarget.hasEZ80Ops();
  bool IsOffsetLegal =
      TRI.isFrameOffsetLegal(&MI, BaseReg, Offset) && !IllegalLEA;

  if (Z80TraceFrameIndices) {
    errs() << "Z80FI fn=" << MF.getName() << " fi=" << FrameIndex << " base=";
    if (!BaseReg)
      errs() << "noreg";
    else if (BaseReg.isPhysical() && BaseReg.id() < TRI.getNumRegs())
      errs() << TRI.getName(BaseReg);
    else if (BaseReg.isPhysical())
      errs() << "preg" << BaseReg.id();
    else
      errs() << "vreg" << BaseReg.id();
    errs() << " off=" << Offset << " instr_off=" << InstrOffset
           << " new_off=" << NewOffset << " legal=" << (IsOffsetLegal ? 1 : 0)
           << " opc=" << getName(Opc) << "\n";
  }

  if (IsOffsetLegal) {
    MI.getOperand(FIOperandNum).ChangeToRegister(BaseReg, false);
    if (!NewOffset && (Opc == Z80::PEA24o || Opc == Z80::PEA16o)) {
      MI.setDesc(get(Opc == Z80::PEA24o ? Z80::PUSH24r : Z80::PUSH16r));
      MI.removeOperand(FIOperandNum + 1);
      return true;
    }
    MI.getOperand(FIOperandNum + 1).ChangeToImmediate(NewOffset);
    if (Is24Bit)
      canonicalizePhysRegsTo24Bit(MI, TRI);
    return false;
  }
  LLVM_DEBUG(dbgs() << "Z80FrameIndex: Offset " << NewOffset
                    << " not legal for " << TRI.getName(BaseReg)
                    << ", RS=" << (RS ? "yes" : "no") << "\n");

  // determine if we need to preserve flags (Z80::F) around flag clobbering
  // instructions like ADD. the RegScavenger's isRegUsed() is unreliable during
  // backward scavenging because its LiveUnits can become stale after skipTo()
  // in pei::replaceFrameIndicesBackward. we work around this by forward scanning
  // from the current instruction to find if flags are actually used.
  // see: https://github.com/llvm/llvm-project/issues/174251
  auto isFlagLiveForward = [&]() -> bool {
    if (MI.readsRegister(Z80::F, &TRI))
      return true;
    if (RS && RS->isRegUsed(Z80::F))
      return true;

    MachineBasicBlock::iterator ScanStart = II;
    ++ScanStart;
    for (MachineBasicBlock::iterator I = ScanStart; I != MBB.end(); ++I) {
      if (I->definesRegister(Z80::F, &TRI))
        return false;
      if (I->readsRegister(Z80::F, &TRI))
        return true;
    }

    for (MachineBasicBlock *Succ : MBB.successors())
      if (Succ->isLiveIn(Z80::F))
        return true;

    return false;
  };

  bool SaveFlags = RS && isFlagLiveForward();
  const TargetRegisterClass *OffsetRC =
      Is24Bit ? &Z80::O24RegClass : &Z80::O16RegClass;
  LLVM_DEBUG({
    if (RS) {
      dbgs() << "  Live O24/O16 regs: ";
      bool First = true;
      for (MCPhysReg Reg : *OffsetRC) {
        if (RS->isRegUsed(Reg)) {
          if (!First)
            dbgs() << ", ";
          dbgs() << TRI.getName(Reg);
          First = false;
        }
      }
      dbgs() << "\n";
    }
  });
  const TargetRegisterClass *AddrScratchRC =
      Is24Bit ? &Z80::A24RegClass : &Z80::A16RegClass;
  bool HasLEA = Is24Bit || Subtarget.hasEZ80Ops();

  auto emitChunkedLEAAdjust = [&](Register Reg, int64_t Adj) {
    if (!Adj)
      return;
    assert(HasLEA && "LEA adjustment requires eZ80 ops");
    if (isInt<8>(Adj)) {
      BuildMI(MBB, II, DL, get(Is24Bit ? Z80::LEA24ro : Z80::LEA16ro), Reg)
          .addReg(Reg)
          .addImm(Adj);
      return;
    }

    int64_t Remaining = Adj;
    while (Remaining) {
      int64_t Step = Remaining < 0 ? std::max<int64_t>(Remaining, -128)
                                   : std::min<int64_t>(Remaining, 127);
      assert(isInt<8>(Step) && Step != 0);
      BuildMI(MBB, II, DL, get(Is24Bit ? Z80::LEA24ro : Z80::LEA16ro), Reg)
          .addReg(Reg)
          .addImm(Step);
      Remaining -= Step;
    }
  };

  bool IsSplitFrameAccess =
      MI.getDesc().TSFlags & Z80II::IsSplitFrameAccess;
  auto countLEAChunks = [&](int64_t Adj) -> unsigned {
    if (Adj > 0)
      return static_cast<unsigned>((Adj + 126) / 127);

    return static_cast<unsigned>((-Adj + 127) / 128);
  };

  auto chooseFinalDisp = [&](int64_t TotalOff, int64_t &FinalDisp) {
    FinalDisp = 0;
    if (Opc == Z80::PEA24o || Opc == Z80::PEA16o)
      return false;

    unsigned FullChunks = countLEAChunks(TotalOff);
    if (FullChunks == 0)
      return false;

    int64_t MaxDisp = IsSplitFrameAccess ? 126 : 127;
    int64_t BestDisp =
        std::min<int64_t>(std::max<int64_t>(TotalOff, -128), MaxDisp);
    if (BestDisp == 0)
      return false;

    unsigned BestChunks = countLEAChunks(TotalOff - BestDisp);
    if (BestChunks >= FullChunks)
      return false;

    FinalDisp = BestDisp;
    return true;
  };

  unsigned ManualSpillAddCost = 2 + 1 + (Is24Bit ? 3 : 2) + 1;
  if (SaveFlags)
    ManualSpillAddCost += 2;

  auto regOverlapsMI = [&](Register Cand) -> bool {
    if (!Cand)
      return false;
    for (const MachineOperand &MO : MI.operands()) {
      if (!MO.isReg() || !MO.getReg())
        continue;
      if (TRI.regsOverlap(MO.getReg(), Cand))
        return true;
    }
    return false;
  };

  auto selectUnusedNoOverlap = [&](const TargetRegisterClass *RC,
                                   Register Exclude0, Register Exclude1,
                                   bool IncludeReserved = true) -> Register {
    for (MCPhysReg Reg : *RC) {
      if (Reg == Exclude0 || Reg == Exclude1)
        continue;
      if (RS->isRegUsed(Reg, IncludeReserved))
        continue;
      if (regOverlapsMI(Reg))
        continue;
      return Reg;
    }
    return Register();
  };

  auto selectAnyNoOverlap = [&](const TargetRegisterClass *RC,
                                Register Exclude0,
                                Register Exclude1) -> Register {
    for (MCPhysReg Reg : *RC) {
      if (Reg == Exclude0 || Reg == Exclude1)
        continue;
      return Reg;
    }
    return Register();
  };

  auto selectSpillableNoOverlap = [&](const TargetRegisterClass *RC,
                                      Register Exclude0,
                                      Register Exclude1) -> Register {
    for (MCPhysReg Reg : *RC) {
      if (Reg == Exclude0 || Reg == Exclude1)
        continue;
      if (MRI.isReserved(Reg))
        continue;
      if (regOverlapsMI(Reg))
        continue;
      return Reg;
    }
    return Register();
  };

  auto selectOffsetTemp = [&](Register Exclude0,
                              Register Exclude1) -> std::pair<Register, bool> {
    if (!RS)
      return {MRI.createVirtualRegister(OffsetRC), false};

    if (Register Unused = selectUnusedNoOverlap(OffsetRC, Exclude0, Exclude1))
      return {Unused, false};

    Register Reg = selectAnyNoOverlap(OffsetRC, Exclude0, Exclude1);
    if (!Reg)
      return {MRI.createVirtualRegister(OffsetRC), false};

    return {Reg, true};
  };

  auto pushPhys = [&](Register Reg) {
    assert(RS && Reg.isPhysical() && "expected a physical scavenger spill");
    // A spill of one live byte must not make the other bytes live at
    // earlier frame accesses as the scavenger walks backwards.
    SmallVector<MCPhysReg, 3> LiveBytes;
    for (MCPhysReg Sub : TRI.subregs(Reg))
      if (TRI.subregs(Sub).empty() && RS->isRegUsed(Sub))
        LiveBytes.push_back(Sub);
    bool Partial = LiveBytes.size() != (Is24Bit ? 3u : 2u);
    auto Push = BuildMI(MBB, II, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
                    .addReg(Reg, getUndefRegState(Partial));
    if (Partial)
      for (MCPhysReg Sub : LiveBytes)
        Push.addReg(Sub, RegState::Implicit);
    applySPAdjust(*Push);
  };
  auto popPhysBeforeMI = [&](Register Reg) {
    assert(Reg.isPhysical());
    applySPAdjust(
        *BuildMI(MBB, II, DL, get(Is24Bit ? Z80::POP24r : Z80::POP16r), Reg));
  };
  auto emitOffsetAdd = [&](Register DstReg, Register OffsetReg, int64_t Adj,
                           bool SpillOffsetReg = false) {
    if (SpillOffsetReg) {
      assert(OffsetReg.isPhysical());
      assert(!regOverlapsMI(OffsetReg) &&
             "manual spill temp must not overlap rewritten MI");
      pushPhys(OffsetReg);
    }
    BuildMI(MBB, II, DL, get(Is24Bit ? Z80::LD24ri : Z80::LD16ri), OffsetReg)
        .addImm(Adj);
    if (SaveFlags)
      applySPAdjust(
          *BuildMI(MBB, II, DL, get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF)))
          .findRegisterUseOperand(Z80::AF, nullptr)
          ->setIsUndef();
    BuildMI(MBB, II, DL, get(Is24Bit ? Z80::ADD24ao : Z80::ADD16ao), DstReg)
        .addReg(DstReg)
        .addReg(OffsetReg, RegState::Kill)
        ->addRegisterDead(Z80::F, &TRI);
    if (SaveFlags)
      applySPAdjust(
          *BuildMI(MBB, II, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    if (SpillOffsetReg)
      popPhysBeforeMI(OffsetReg);
  };
  auto miDefinesPhys = [&](Register Reg) -> bool {
    if (!Reg.isPhysical())
      return false;
    for (const MachineOperand &MO : MI.operands()) {
      if (!MO.isReg() || !MO.isDef() || !MO.getReg())
        continue;
      if (TRI.regsOverlap(MO.getReg(), Reg))
        return true;
    }
    return false;
  };

  if ((Opc == Z80::LEA24ro &&
       Z80::A24RegClass.contains(MI.getOperand(0).getReg())) ||
      (Opc == Z80::LEA16ro &&
       Z80::A16RegClass.contains(MI.getOperand(0).getReg()))) {
    Register Op0Reg = MI.getOperand(0).getReg();
    auto [OffsetReg, SpillOffsetReg] = selectOffsetTemp(/*Exclude0=*/Op0Reg,
                                                        /*Exclude1=*/BaseReg);
    if (SpillOffsetReg && !miDefinesPhys(OffsetReg))
      pushPhys(OffsetReg);
    copyRegister(MBB, II, DL, Op0Reg, BaseReg);
    emitOffsetAdd(Op0Reg, OffsetReg, NewOffset);
    if (SpillOffsetReg && !miDefinesPhys(OffsetReg))
      popPhysBeforeMI(OffsetReg);
    MI.eraseFromParent();
    return true;
  }
  // for illegal frame offsets, prefer rewriting the instruction to use a
  // scratch base register only when we can do so cheaply. when PEI cant find
  // a truly unused offset temp, fallback to LEA chunks unless the remaining
  // chain is large enough that a controlled manual spill plus LDri+ADD is
  // better. when no scratch reg exists, using BaseReg (push/adjust/pop)
  // should need fewer temporaries and avoid cascading push/pop sequences inserted
  // by scavengeFrameVirtualRegs
  //
  // keep the pre RA behavior (no scavenger) by allowing vreg temporaries so that
  // the register allocator can schedule/allocate
  Register ScratchReg;
  Register OffsetReg;
  bool SpillOffsetReg = false;
  if (!RS) {
    ScratchReg = findUnusedOrCreateRegister(AddrScratchRC, MRI, /*RS=*/nullptr);
  } else if (BaseReg.isPhysical()) {
    // prefer an unused index register (IY/IX) for scratch if available. that
    // keeps the original opcode (indexed addressing with 0 offset)
    ScratchReg = selectUnusedNoOverlap(AddrScratchRC, /*Exclude0=*/BaseReg,
                                       /*Exclude1=*/Register());
  }

  LLVM_DEBUG(dbgs() << "  ScratchReg candidate: "
                    << (ScratchReg ? TRI.getName(ScratchReg) : "none") << "\n");

  if (ScratchReg) {
    if (!RS) {
      std::tie(OffsetReg, SpillOffsetReg) =
          selectOffsetTemp(/*Exclude0=*/ScratchReg, /*Exclude1=*/BaseReg);
    } else {
      OffsetReg = selectUnusedNoOverlap(OffsetRC, /*Exclude0=*/ScratchReg,
                                        /*Exclude1=*/BaseReg);
      LLVM_DEBUG(dbgs() << "  OffsetReg from selectUnusedNoOverlap: "
                        << (OffsetReg ? TRI.getName(OffsetReg) : "none")
                        << "\n");
      if (!OffsetReg && HasLEA &&
          (Is24Bit ? Z80::I24RegClass : Z80::I16RegClass)
              .contains(ScratchReg)) {

        LLVM_DEBUG(dbgs() << "  Has unused index scratch but no offset reg, "
                             "trying scavenge\n");
        if (!isInt<8>(NewOffset)) {
          OffsetReg = RS->scavengeRegisterBackwards(
              *OffsetRC, II, /*RestoreAfter=*/false, SPAdj,
              /*AllowSpill=*/false);
          LLVM_DEBUG(dbgs()
                     << "  scavengeRegisterBackwards returned: "
                     << (OffsetReg ? TRI.getName(OffsetReg) : "none") << "\n");
          if (OffsetReg) {
            RS->setRegUsed(OffsetReg);
          }
        }

        if (!OffsetReg) {
          int64_t FinalDisp = 0;
          bool KeepFinalDisp = chooseFinalDisp(NewOffset, FinalDisp);
          int64_t LEAAdjust = KeepFinalDisp ? NewOffset - FinalDisp : NewOffset;
          Register SpillableOffset =
              ManualSpillAddCost < countLEAChunks(LEAAdjust) * 3
                  ? selectSpillableNoOverlap(OffsetRC, /*Exclude0=*/ScratchReg,
                                             /*Exclude1=*/BaseReg)
                  : Register();
          if (SpillableOffset) {
            LLVM_DEBUG(dbgs() << "  Using manual spill/add with ScratchReg="
                              << TRI.getName(ScratchReg) << ", SpillOffsetReg="
                              << TRI.getName(SpillableOffset) << "\n");
            OffsetReg = SpillableOffset;
            SpillOffsetReg = true;
          } else {
            LLVM_DEBUG(dbgs() << "  Using LEA chains with ScratchReg="
                              << TRI.getName(ScratchReg) << "\n");
            copyRegister(MBB, II, DL, ScratchReg, BaseReg);
            emitChunkedLEAAdjust(ScratchReg, LEAAdjust);

            if (IllegalLEA) {
              copyRegister(MBB, II, DL, MI.getOperand(0).getReg(), ScratchReg);
              MI.eraseFromParent();
              return true;
            }

            MI.getOperand(FIOperandNum).ChangeToRegister(ScratchReg, false);
            MI.getOperand(FIOperandNum + 1)
                .ChangeToImmediate(KeepFinalDisp ? FinalDisp : 0);
            if (Is24Bit)
              canonicalizePhysRegsTo24Bit(MI, TRI);
            return false;
          }
        }
      }

      if (!OffsetReg) {
        LLVM_DEBUG(
            dbgs() << "  No offset reg available, clearing ScratchReg\n");
        ScratchReg = Register();
      }
    }
  }

  if (ScratchReg) {
    LLVM_DEBUG(dbgs() << "  Using scratch reg path: ScratchReg="
                      << TRI.getName(ScratchReg)
                      << ", OffsetReg=" << TRI.getName(OffsetReg) << "\n");
    copyRegister(MBB, II, DL, ScratchReg, BaseReg);
    Register TempReg = createIfVirtual(ScratchReg, MRI);
    emitOffsetAdd(TempReg, OffsetReg, NewOffset, SpillOffsetReg);
    if (IllegalLEA) {
      copyRegister(MBB, II, DL, MI.getOperand(0).getReg(), TempReg);
      MI.eraseFromParent();
      return true;
    }
    MI.getOperand(FIOperandNum).ChangeToRegister(TempReg, false);
    if ((Is24Bit ? Z80::I24RegClass : Z80::I16RegClass).contains(TempReg)) {
      MI.getOperand(FIOperandNum + 1).ChangeToImmediate(0);
      if (Is24Bit)
        canonicalizePhysRegsTo24Bit(MI, TRI);
      return false;
    }
    if (const auto *Mapping = Z80::getZ80FrameAddrMapping(Opc)) {
      Opc = Mapping->PointerOpcode;
    } else if (Opc == Z80::LEA24ro || Opc == Z80::LEA16ro) {
      copyRegister(MBB, ++II, DL, MI.getOperand(0).getReg(),
                   MI.getOperand(FIOperandNum).getReg());
      MI.eraseFromParent();
      return true;
    } else {
      llvm_unreachable("unsupported frame opcode");
    }
    MI.setDesc(get(Opc));
    MI.removeOperand(FIOperandNum + 1);
    if (Is24Bit)
      canonicalizePhysRegsTo24Bit(MI, TRI);
    return true;
  }

  LLVM_DEBUG(dbgs() << "  Fallback: push/adjust/pop BaseReg path\n");
  int64_t FinalDisp = 0;
  bool KeepFinalDisp = false;
  applySPAdjust(
      *BuildMI(MBB, II, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
           .addReg(BaseReg));

  // for the base reg push/adjust/pop fallback, keep the current order of
  // preference. first try an unused offset temp, then a no spill
  // scavenged temp, and only then choose between LEA chunks and a controlled
  // manual spill based on the predicted local code size
  if (HasLEA) {
    if (!isInt<8>(NewOffset) && RS) {
      Register UnusedOffset =
          selectUnusedNoOverlap(OffsetRC, /*Exclude0=*/BaseReg,
                                /*Exclude1=*/Register());
      LLVM_DEBUG(
          dbgs() << "  UnusedOffset from fallback selectUnusedNoOverlap: "
                 << (UnusedOffset ? TRI.getName(UnusedOffset) : "none")
                 << "\n");
      if (UnusedOffset) {
        emitOffsetAdd(BaseReg, UnusedOffset, NewOffset);
      } else {
        LLVM_DEBUG(dbgs() << "Z80FrameIndex: No unused offset reg, trying "
                             "scavengeRegisterBackwards\n");
        Register ScavengedReg = RS->scavengeRegisterBackwards(
            *OffsetRC, II, /*RestoreAfter=*/false, SPAdj, /*AllowSpill=*/false);
        LLVM_DEBUG(
            dbgs() << "Z80FrameIndex: scavengeRegisterBackwards returned: ";
            if (ScavengedReg) dbgs() << printReg(ScavengedReg, &TRI);
            else dbgs() << "null"; dbgs() << "\n");
        if (ScavengedReg) {
          RS->setRegUsed(ScavengedReg);
          emitOffsetAdd(BaseReg, ScavengedReg, NewOffset);
        } else {
          KeepFinalDisp = chooseFinalDisp(NewOffset, FinalDisp);
          int64_t LEAAdjust = KeepFinalDisp ? NewOffset - FinalDisp : NewOffset;
          Register SpillableOffset =
              ManualSpillAddCost < countLEAChunks(LEAAdjust) * 3
                  ? selectSpillableNoOverlap(OffsetRC, /*Exclude0=*/BaseReg,
                                             /*Exclude1=*/Register())
                  : Register();
          if (SpillableOffset) {
            LLVM_DEBUG(dbgs() << "Z80FrameIndex: Using manual spill/add with "
                              << printReg(SpillableOffset, &TRI) << "\n");
            emitOffsetAdd(BaseReg, SpillableOffset, LEAAdjust,
                          /*SpillOffsetReg=*/true);
          } else {
            LLVM_DEBUG(dbgs() << "Z80FrameIndex: Scavenging failed, falling "
                                 "back to LEA chunks for offset "
                              << NewOffset << "\n");
            emitChunkedLEAAdjust(BaseReg, LEAAdjust);
          }
        }
      }
    } else {
      if (isInt<8>(NewOffset))
        emitChunkedLEAAdjust(BaseReg, NewOffset);
      else if (!RS) {
        OffsetReg = MRI.createVirtualRegister(OffsetRC);
        emitOffsetAdd(BaseReg, OffsetReg, NewOffset);
      } else {
        Register ScavengedReg = RS->scavengeRegisterBackwards(
            *OffsetRC, II, /*RestoreAfter=*/false, SPAdj, /*AllowSpill=*/false);
        if (ScavengedReg) {
          RS->setRegUsed(ScavengedReg);
          emitOffsetAdd(BaseReg, ScavengedReg, NewOffset);
        } else {
          emitChunkedLEAAdjust(BaseReg, NewOffset);
        }
      }
    }
  } else {
    std::tie(OffsetReg, SpillOffsetReg) =
        selectOffsetTemp(/*Exclude0=*/BaseReg, /*Exclude1=*/Register());
    if (SpillOffsetReg && !miDefinesPhys(OffsetReg))
      pushPhys(OffsetReg);
    emitOffsetAdd(BaseReg, OffsetReg, NewOffset);
    if (SpillOffsetReg && !miDefinesPhys(OffsetReg))
      popPhysBeforeMI(OffsetReg);
  }
  if (Opc == Z80::PEA24o || Opc == Z80::PEA16o) {
    MI.setDesc(get(Opc == Z80::PEA24o ? Z80::EX24sa : Z80::EX16sa));
    MI.getOperand(FIOperandNum).ChangeToRegister(BaseReg, true);
    MI.getOperand(FIOperandNum + 1).ChangeToRegister(BaseReg, false);
    MI.tieOperands(0, 1);
    return false;
  }
  ++II;
  if (IllegalLEA) {
    copyRegister(MBB, II, DL, MI.getOperand(0).getReg(), BaseReg);
    MI.eraseFromParent();
    applySPAdjust(*BuildMI(MBB, II, DL,
                           get(Is24Bit ? Z80::POP24r : Z80::POP16r), BaseReg));
    return true;
  } else {
    MI.getOperand(FIOperandNum).ChangeToRegister(BaseReg, false);
    MI.getOperand(FIOperandNum + 1)
        .ChangeToImmediate(KeepFinalDisp ? FinalDisp : 0);
    if (Is24Bit)
      canonicalizePhysRegsTo24Bit(MI, TRI);
    applySPAdjust(*BuildMI(MBB, II, DL,
                           get(Is24Bit ? Z80::POP24r : Z80::POP16r), BaseReg));
    return false;
  }
}

static bool isFrameStoreOpcode(int Opcode) {
  switch (Opcode) {
  default:
    return false;
  case Z80::LD8or:
  case Z80::LD8og:
  case Z80::LD16or:
  case Z80::LD88or:
  case Z80::LD24or:
    return true;
  }
}
Register Z80InstrInfo::isStoreToStackSlot(const MachineInstr &MI,
                                          int &FrameIndex) const {
  if (isFrameStoreOpcode(MI.getOpcode()) && !MI.getOperand(2).getSubReg() &&
      isFrameOperand(MI, 0, FrameIndex))
    return MI.getOperand(2).getReg();
  return 0;
}

bool Z80InstrInfo::isReMaterializableImpl(const MachineInstr &MI) const {
  switch (MI.getOpcode()) {

  case Z80::LD8r0:
  case Z80::LD24r0:
  case Z80::LD24r_1:
    return true;

  case Z80::LD8ri:
  case Z80::LD16ri:
  case Z80::LD24ri:
    return true;

  case Z80::LEA16ro:
  case Z80::LEA24ro: {
    const MachineOperand &Base = MI.getOperand(1);
    const MachineOperand &Offset = MI.getOperand(2);
    if (Base.isReg() && Offset.isImm())
      return true;
    return false;
  }
  }
  // v18 folded the generic remat logic into this hook. Preserve the pre-v18
  // behavior by deferring to the generic target-independent checks.
  return TargetInstrInfo::isReMaterializableImpl(MI);
}

// A virtual F8 register will be allocated to F, but physical liveness cannot
// see it, and LiveIntervals is not available here. Work out whether one may be
// live before I. Registers defined in one block and used in that block or its
// only successor (as conditional call folding makes) are checked exactly; any
// other F8 register is assumed live everywhere.
static bool mayF8VirtRegBeLiveAt(const MachineBasicBlock &MBB,
                                 MachineBasicBlock::const_iterator I) {
  const MachineRegisterInfo &MRI = MBB.getParent()->getRegInfo();
  for (unsigned Idx = 0, E = MRI.getNumVirtRegs(); Idx != E; ++Idx) {
    Register Reg = Register::index2VirtReg(Idx);
    const TargetRegisterClass *RC = MRI.getRegClassOrNull(Reg);
    if (!RC || !Z80::F8RegClass.hasSubClassEq(RC) || MRI.reg_nodbg_empty(Reg))
      continue;
    const MachineBasicBlock *DefMBB = nullptr, *UseMBB = nullptr;
    for (const MachineOperand &MO : MRI.reg_nodbg_operands(Reg)) {
      const MachineBasicBlock *&Seen = MO.isDef() ? DefMBB : UseMBB;
      const MachineBasicBlock *Parent = MO.getParent()->getParent();
      if (Seen && Seen != Parent)
        return true;
      Seen = Parent;
    }
    if (!DefMBB || !UseMBB)
      return true;
    if (DefMBB == UseMBB) {
      // A use before the first def would make it live around a loop.
      for (const MachineInstr &MI : *DefMBB) {
        if (MI.readsVirtualRegister(Reg))
          return true;
        if (MI.definesRegister(Reg, /*TRI=*/nullptr))
          break;
      }
    } else if (UseMBB->pred_size() != 1 || *UseMBB->pred_begin() != DefMBB) {
      return true;
    }
    if (&MBB != DefMBB && &MBB != UseMBB)
      continue;
    // Step backward from the end of MBB to I; live out only to UseMBB.
    bool Live = &MBB == DefMBB && DefMBB != UseMBB;
    for (auto J = MBB.end(); J != I;) {
      --J;
      if (J->definesRegister(Reg, /*TRI=*/nullptr))
        Live = false;
      if (J->readsVirtualRegister(Reg))
        Live = true;
    }
    if (Live)
      return true;
  }
  return false;
}

void Z80InstrInfo::reMaterialize(MachineBasicBlock &MBB,
                                 MachineBasicBlock::iterator I, Register DstReg,
                                 unsigned SubIdx,
                                 const MachineInstr &Orig) const {
  if (!Orig.modifiesRegister(Z80::F, &RI) ||
      (MBB.computeRegisterLiveness(&RI, Z80::F, I) ==
           MachineBasicBlock::LQR_Dead &&
       !mayF8VirtRegBeLiveAt(MBB, I)))
    return TargetInstrInfo::reMaterialize(MBB, I, DstReg, SubIdx, Orig);
  // The instruction clobbers F. Re-materialize as LDri to avoid side effects.
  unsigned Opc;
  int Value;
  switch (Orig.getOpcode()) {
  default: llvm_unreachable("Unexpected instruction!");
  case Z80::LD8r0:   Opc = Z80::LD8ri;  Value =  0; break;
  case Z80::LD24r0:  Opc = Z80::LD24ri; Value =  0; break;
  case Z80::LD24r_1: Opc = Z80::LD24ri; Value = -1; break;
  }
  const MachineOperand &OrigReg = Orig.getOperand(0);
  MachineInstr &NewMI =
      *BuildMI(MBB, I, Orig.getDebugLoc(), get(Opc)).add(OrigReg).addImm(Value);
  NewMI.substituteRegister(OrigReg.getReg(), DstReg, SubIdx, RI);
}

void Z80InstrInfo::
expandLoadStoreWord(const TargetRegisterClass *ARC, unsigned AOpc,
                    const TargetRegisterClass *ORC, unsigned OOpc,
                    MachineInstr &MI, unsigned RegIdx) const {
  MCRegister Reg = MI.getOperand(RegIdx).getReg();
  assert(ARC->contains(Reg) != ORC->contains(Reg) &&
         "RegClasses should be covering and disjoint");
  MI.setDesc(get(ARC->contains(Reg) ? AOpc : OOpc));
  (void)ORC;
}

bool Z80InstrInfo::expandPostRAPseudo(MachineInstr &MI) const {
  DebugLoc DL = MI.getDebugLoc();
  MachineBasicBlock &MBB = *MI.getParent();
  MachineFunction &MF = *MBB.getParent();
  auto Next = ++MachineBasicBlock::iterator(MI);
  MachineInstrBuilder MIB(MF, MI);
  const TargetRegisterInfo &TRI = getRegisterInfo();
  bool Is24Bit = Subtarget.is24Bit();
  bool UseLEA = Is24Bit && !MF.getFunction().hasOptSize();

  // Saving AF for a temporary accumulator use only reads its live components.
  auto addLiveAFUses = [&](MachineInstrBuilder &SaveAF) {
    LiveRegUnits Live(TRI);
    Live.addLiveOuts(MBB);
    for (auto I = MBB.end(); I != Next;)
      Live.stepBackward(*--I);
    bool LiveA = !Live.available(Z80::A);
    bool LiveF = !Live.available(Z80::F);
    if (!LiveA || !LiveF) {
      SaveAF->findRegisterUseOperand(Z80::AF, &TRI)->setIsUndef();
      if (LiveA)
        SaveAF.addReg(Z80::A, RegState::Implicit);
      if (LiveF)
        SaveAF.addReg(Z80::F, RegState::Implicit);
    }
  };

  switch (unsigned Opc = MI.getOpcode()) {
  default:
    return false;

  // --- Z80 GlobalISel 8-bit Pseudo Expansion ---
  // Expand 8-bit ALU Pseudos into physical accumulator sequence:
  //   COPY src1 → A, ALU op, COPY A → dst
  case Z80::ADD8_gisel:
  case Z80::ADD8_gisel_p:
  case Z80::ADD8_gisel_o:
  case Z80::SUB8_gisel:
  case Z80::SUB8_gisel_p:
  case Z80::SUB8_gisel_o:
  case Z80::AND8_gisel:
  case Z80::AND8_gisel_p:
  case Z80::AND8_gisel_o:
  case Z80::OR8_gisel:
  case Z80::OR8_gisel_p:
  case Z80::OR8_gisel_o:
  case Z80::XOR8_gisel:
  case Z80::XOR8_gisel_p:
  case Z80::XOR8_gisel_o: {
    unsigned RealOpc;
    switch (Opc) {
    default: llvm_unreachable("Unknown gisel opcode");
    case Z80::ADD8_gisel:   RealOpc = Z80::ADD8ar; break;
    case Z80::ADD8_gisel_p: RealOpc = Z80::ADD8ap; break;
    case Z80::ADD8_gisel_o: RealOpc = Z80::ADD8ao; break;
    case Z80::SUB8_gisel:   RealOpc = Z80::SUB8ar; break;
    case Z80::SUB8_gisel_p: RealOpc = Z80::SUB8ap; break;
    case Z80::SUB8_gisel_o: RealOpc = Z80::SUB8ao; break;
    case Z80::AND8_gisel:   RealOpc = Z80::AND8ar; break;
    case Z80::AND8_gisel_p: RealOpc = Z80::AND8ap; break;
    case Z80::AND8_gisel_o: RealOpc = Z80::AND8ao; break;
    case Z80::OR8_gisel:    RealOpc = Z80::OR8ar;  break;
    case Z80::OR8_gisel_p:  RealOpc = Z80::OR8ap;  break;
    case Z80::OR8_gisel_o:  RealOpc = Z80::OR8ao;  break;
    case Z80::XOR8_gisel:   RealOpc = Z80::XOR8ar; break;
    case Z80::XOR8_gisel_p: RealOpc = Z80::XOR8ap; break;
    case Z80::XOR8_gisel_o: RealOpc = Z80::XOR8ao; break;
    }
    Register DstReg = MI.getOperand(0).getReg();
    Register Src1 = MI.getOperand(1).getReg();

    auto hasOtherUseOfReg = [&](MachineInstr &UseMI, Register Reg,
                                unsigned OperandNo) {
      for (unsigned I = 0, E = UseMI.getNumOperands(); I != E; ++I) {
        if (I == OperandNo)
          continue;
        MachineOperand &MO = UseMI.getOperand(I);
        if (MO.isReg() && MO.isUse() && MO.getReg() &&
            TRI.regsOverlap(MO.getReg(), Reg))
          return true;
      }
      return false;
    };

    if (Src1 != Z80::A && MI.getOperand(1).isKill() &&
        !hasOtherUseOfReg(MI, Src1, 1) &&
        MachineBasicBlock::iterator(MI) != MBB.begin()) {
      auto PrevMI = prev_nodbg(MachineBasicBlock::iterator(MI), MBB.begin());
      if (!PrevMI->isDebugInstr() &&
          (PrevMI->getOpcode() == Z80::LD8gp ||
           PrevMI->getOpcode() == Z80::LD8go) &&
          PrevMI->getOperand(0).getReg() == Src1) {
        PrevMI->getOperand(0).setReg(Z80::A);
        MI.getOperand(1).setReg(Z80::A);
        Src1 = Z80::A;
      }
    }

    // 1. Copy Src1 to Accumulator (if not already there)
    if (Src1 != Z80::A)
      copyPhysReg(MBB, MI, DL, Z80::A, Src1, MI.getOperand(1).isKill());

    // 2. Execute ALU Instruction (implicitly uses A, defines A and F)
    MachineInstrBuilder Alu = BuildMI(MBB, MI, DL, get(RealOpc));
    switch (Opc) {
    default:
      Alu.add(MI.getOperand(2));
      break;
    case Z80::ADD8_gisel_o:
    case Z80::SUB8_gisel_o:
    case Z80::AND8_gisel_o:
    case Z80::OR8_gisel_o:
    case Z80::XOR8_gisel_o:
      Alu.add(MI.getOperand(2)).add(MI.getOperand(3));
      break;
    }
    Alu.cloneMemRefs(MI);

    // When the result goes to another register, the pseudo may still expose
    // the accumulator through an implicit def. Later readers of A must keep
    // it live past the copy or forwarded use below.
    const MachineOperand *ADef =
        DstReg == Z80::A ? nullptr : MI.findRegisterDefOperand(Z80::A, &TRI);
    const bool KeepA = ADef && !ADef->isDead();
    Alu->findRegisterDefOperand(Z80::A, &TRI)
        ->setIsDead(MI.getOperand(0).isDead() && !KeepA);
    if (const MachineOperand *FDef = MI.findRegisterDefOperand(Z80::F, &TRI))
      Alu->findRegisterDefOperand(Z80::F, &TRI)->setIsDead(FDef->isDead());

    // 3. Copy Accumulator to Dst (if Dst is not A)
    auto forwardAResultToOperand = [&](MachineInstr &UseMI, unsigned OperandNo) {
      MachineOperand &UseMO = UseMI.getOperand(OperandNo);
      if (UseMO.getReg() != DstReg || !UseMO.isKill() ||
          hasOtherUseOfReg(UseMI, DstReg, OperandNo))
        return false;
      UseMO.setReg(Z80::A);
      UseMO.setIsKill(!KeepA);
      return true;
    };

    auto canForwardAResult = [&]() {
      if (MI.getOperand(0).isDead())
        return true;

      auto NextMI = skipDebugInstructionsForward(Next, MBB.end());
      if (NextMI == MBB.end())
        return false;

      switch (NextMI->getOpcode()) {
      default:
        return false;
      case Z80::ADD8_gisel:
      case Z80::ADD8_gisel_p:
      case Z80::ADD8_gisel_o:
      case Z80::SUB8_gisel:
      case Z80::SUB8_gisel_p:
      case Z80::SUB8_gisel_o:
      case Z80::AND8_gisel:
      case Z80::AND8_gisel_p:
      case Z80::AND8_gisel_o:
      case Z80::OR8_gisel:
      case Z80::OR8_gisel_p:
      case Z80::OR8_gisel_o:
      case Z80::XOR8_gisel:
      case Z80::XOR8_gisel_p:
      case Z80::XOR8_gisel_o:
      case Z80::LD8pg:
        return forwardAResultToOperand(*NextMI, 1);
      case Z80::LD8og:
        return forwardAResultToOperand(*NextMI, 2);
      }
    };

    if (DstReg != Z80::A && !canForwardAResult())
      copyPhysReg(MBB, MI, DL, DstReg, Z80::A, !KeepA);

    MI.eraseFromParent();
    return true;
  }

  case Z80::Cmp8a0: {
    MachineOperand &UseA = *MI.findRegisterUseOperand(Z80::A, &TRI);
    const bool KillA = UseA.isKill();
    const bool UndefA = UseA.isUndef();
    // OR A,A leaves A unchanged, but the real instruction has an A def.
    UseA.setIsKill(false);
    MI.setDesc(get(Z80::OR8ar));
    MIB.addReg(Z80::A, getKillRegState(KillA) | getUndefRegState(UndefA));
    MI.insert(MI.implicit_operands().begin(),
              {MachineOperand::CreateReg(Z80::A, /*isDef=*/true,
                                         /*isImp=*/true, /*isKill=*/false,
                                         /*isDead=*/KillA)});
    break;
  }
  case Z80::RCF:
    MI.setDesc(get(Z80::OR8ar));
    MIB.addReg(Z80::A, RegState::Undef)
        .addReg(Z80::A, RegState::ImplicitDefine);
    break;
  case Z80::LD8r0:
    if (MI.getOperand(0).getReg() == Z80::A) {
      MI.setDesc(get(Z80::XOR8ar));
      MI.getOperand(0).setIsUse();
      MI.getOperand(0).setIsUndef();
      MIB.addReg(Z80::A, RegState::ImplicitDefine);
    } else {
      MI.setDesc(get(Z80::LD8ri));
      MI.findRegisterDefOperand(Z80::F, /*TRI=*/nullptr, /*isDead=*/false,
                                /*Overlap=*/false)
          ->ChangeToImmediate(0);
    }
    break;
  case Z80::LD24r0:
  case Z80::LD24r_1:
    if (MI.getOperand(0).getReg() == Z80::UHL) {
      if (Opc == Z80::LD24r0)
        expandPostRAPseudo(*BuildMI(MBB, MI, DL, get(Z80::RCF)));
      else
        BuildMI(MBB, MI, DL, get(Z80::SCF));
      MI.setDesc(get(Z80::SBC24aa));
      MI.getOperand(0).setImplicit();
      MIB.addReg(Z80::UHL, RegState::Implicit | RegState::Undef)
          .addReg(Z80::F, RegState::Implicit);
    } else {
      MI.setDesc(get(Z80::LD24ri));
      MI.findRegisterDefOperand(Z80::F, /*TRI=*/nullptr, /*isDead=*/false,
                                /*Overlap=*/false)
          ->ChangeToImmediate(Opc == Z80::LD24r0 ? 0 : -1);
    }
    break;
  case Z80::Cmp16ao:
  case Z80::Cmp24ao: {
    MCRegister Reg = Opc == Z80::Cmp24ao ? Z80::UHL : Z80::HL;
    if (MBB.computeRegisterLiveness(&TRI, Reg, Next) !=
        MachineBasicBlock::LQR_Dead) {
      BuildMI(MBB, Next, DL,
              get(Opc == Z80::Cmp24ao ? Z80::ADD24ao : Z80::ADD16ao), Reg)
          .addReg(Reg).add(MI.getOperand(0));
      MI.getOperand(0).setIsKill(false);
    }
    MIB.addReg(Reg, RegState::ImplicitDefine);
    LLVM_FALLTHROUGH;
  }
  case Z80::Sub16ao:
  case Z80::Sub24ao: {
    // directly emit OR A, A to clear carry flag
    auto ClearCarry = BuildMI(MBB, MI, DL, get(Z80::OR8ar))
                          .addReg(Z80::A, RegState::Undef);
    // BuildMI also adds the descriptor's implicit accumulator use. Keep that
    // dependency when A is live afterward: OR leaves its value unchanged.
    // When A is dead, only the cleared carry is observed and neither input
    // needs a defined value.
    LiveRegUnits Live(TRI);
    Live.addLiveOuts(MBB);
    for (auto I = MBB.end(); I != Next;)
      Live.stepBackward(*--I);
    if (Live.available(Z80::A))
      for (MachineOperand &Use : ClearCarry->uses())
        if (Use.isReg() && Use.isUse() && Use.getReg() == Z80::A)
          Use.setIsUndef();

    MI.setDesc(get(Opc == Z80::Cmp24ao || Opc == Z80::Sub24ao ? Z80::SBC24ao
                                                              : Z80::SBC16ao));
    MIB.addReg(Z80::F, RegState::Implicit);
    break;
  }
  case Z80::Cmp16a0:
  case Z80::Cmp24a0: {
    // Zero-comparison: compare $src against 0 and set S/Z accordingly.
    //
    // The instruction itself is a post-RA pseudo; expand to a sequence that
    // preserves the source register value. Only S/Z are relied upon for
    // equality and signed comparisons against zero.
    //
    // With the TableGen constraint (G16/G24), $src is never an index register
    // (IX/IY), so we avoid clobbering IY in tight loops.
    const bool Is24 = (Opc == Z80::Cmp24a0);
    const MCRegister HLReg = Is24 ? Z80::UHL : Z80::HL;
    const MCRegister HelperReg = Is24 ? Z80::UBC : Z80::BC;
    const unsigned AddOpc = Is24 ? Z80::ADD24ao : Z80::ADD16ao;
    const unsigned SbcOpc = Is24 ? Z80::SBC24ao : Z80::SBC16ao;
    const unsigned SbcAaOpc = Is24 ? Z80::SBC24aa : Z80::SBC16aa;
    const unsigned AdcOpc = Is24 ? Z80::ADC24ao : Z80::ADC16ao;

    const Register SrcReg = MI.getOperand(0).getReg();
    const bool SrcIsO = Is24 ? Z80::O24RegClass.contains(SrcReg)
                             : Z80::O16RegClass.contains(SrcReg);

    if (SrcIsO) {
      // src is BC/DE (O16/O24): compute src in HL without modifying src.
      // this sequence preserves incoming carry:
      //   sbc hl,hl ; HL = -CF
      //   adc hl,src; HL = src
      auto Sbc = BuildMI(MBB, MI, DL, get(SbcAaOpc));
      Sbc->findRegisterUseOperand(HLReg, &TRI)->setIsUndef();
      // The following ADC cancels the incoming carry, so neither the initial
      // HL value nor the initial carry needs to be defined by the caller.
      Sbc->findRegisterUseOperand(Z80::F, &TRI)->setIsUndef();
      BuildMI(MBB, MI, DL, get(AdcOpc)).addReg(SrcReg);
      MI.eraseFromParent();
      return true;
    }

    // src is HL/UHL: use an arbitrary helper register (BC/UBC) without
    // clobbering it. Its value doesn't matter; S/Z depend only on the final
    // result, which is preserved as src by doing (src + helper) - helper.
    BuildMI(MBB, MI, DL, get(AddOpc), HLReg)
        .addReg(HLReg)
        .addReg(HelperReg, RegState::Undef);
    expandPostRAPseudo(*BuildMI(MBB, MI, DL, get(Z80::RCF)));
    BuildMI(MBB, MI, DL, get(SbcOpc))
        .addReg(HelperReg, RegState::Undef)
        .addReg(HLReg, RegState::Implicit)
        .addReg(Z80::F, RegState::Implicit);
    MI.eraseFromParent();
    return true;
  }
  case Z80::LD8ro:
  case Z80::LD8rp: {
    MachineOperand &DstOp = MI.getOperand(0);
    if (Z80::I8RegClass.contains(DstOp.getReg())) {
      // Preserve AF across the temporary use of A. Keep the dependency when
      // either component is live, but do not read an undefined accumulator
      // when both are dead on entry to this block.
      auto SaveAF = BuildMI(MBB, MI, DL,
                            get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF));
      addLiveAFUses(SaveAF);
      applySPAdjust(*SaveAF);
      copyPhysReg(MBB, Next, DL, DstOp.getReg(), Z80::A, true);
      DstOp.setReg(Z80::A);
      applySPAdjust(
          *BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    }
    MI.setDesc(get(Opc == Z80::LD8ro ? Z80::LD8go : Z80::LD8gp));
    break;
  }
  case Z80::LD88rp:
  case Z80::LD88ro: {
    assert(!Subtarget.has16BitEZ80Ops() &&
           "LD88rp/LD88ro should not be used on the ez80 in 16-bit mode");
    MachineOperand &DstOp = MI.getOperand(0);
    MCRegister OrigReg = DstOp.getReg();
    MCRegister Reg = OrigReg;
    const MachineOperand &AddrOp = MI.getOperand(1);
    MCRegister AddrReg = AddrOp.getReg();
    unsigned LowOpc = Opc == Z80::LD88rp ? Z80::LD8rp : Z80::LD8ro;
    unsigned HighOpc =
        RI.isSubRegisterEq(Z80::UHL, AddrReg) ? Z80::LD8rp : Z80::LD8ro;
    bool Index = Z80::I16RegClass.contains(Reg);
    if (Index)
      Reg = Z80::HL;
    bool Overlap = RI.isSubRegisterEq(AddrReg, Reg);
    if (Overlap)
      Reg = Z80::DE;
    MCRegister ScratchReg =
        Is24Bit
            ? TRI.getMatchingSuperReg(Reg, Z80::sub_short, &Z80::R24RegClass)
            : Reg;
    MCRegister LowReg = TRI.getSubReg(Reg, Z80::sub_low);
    bool LoadHighDirect = false;
    if (Is24Bit && Overlap && !Index && HighOpc == Z80::LD8rp &&
        AddrOp.isKill() && MF.getRegInfo().tracksLiveness()) {
      // Count unexpanded pseudos and skip debug instructions. At the limit,
      // assume all scratch candidates are live unless overwritten.
      auto LiveEnd =
          skipDebugInstructionsForward(Next, MBB.end(), /*SkipPseudoOp=*/false);
      for (unsigned N = 0; N != 10 && LiveEnd != MBB.end(); ++N)
        LiveEnd = next_nodbg(LiveEnd, MBB.end(), /*SkipPseudoOp=*/false);
      LiveRegUnits Live(TRI);
      if (LiveEnd == MBB.end())
        Live.addLiveOuts(MBB);
      else
        for (MCPhysReg Candidate : Z80::O8RegClass)
          Live.addReg(Candidate);
      while (LiveEnd != Next) {
        const MachineInstr &Instr = *--LiveEnd;
        if (!Instr.isDebugInstr())
          Live.stepBackward(Instr);
      }
      // The last read can overwrite the address. Only the low byte needs a
      // scratch register until that read has completed. Prefer the existing
      // low scratch byte (E), then try the other bytes outside HL and IX/IY.
      if (!Live.available(LowReg)) {
        for (MCPhysReg Candidate : Z80::O8RegClass) {
          if (Live.available(Candidate)) {
            LowReg = Candidate;
            break;
          }
        }
      }
      LoadHighDirect = Live.available(LowReg);
    }
    bool SaveScratch = (Index || Overlap) && !LoadHighDirect;
    if (SaveScratch)
      // Save scratch register
      applySPAdjust(
          *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
               .addReg(ScratchReg, RegState::Undef));
    MI.setDesc(get(HighOpc));
    DstOp.setReg(TRI.getSubReg(LoadHighDirect ? OrigReg : Reg, Z80::sub_high));
    if (LowOpc != HighOpc) {
      assert(LowOpc == Z80::LD8rp && HighOpc == Z80::LD8ro &&
             "Can't offset low only");
      // Fixup if converting high to offset
      MIB.addImm(1);
    }
    MIB = BuildMI(MBB, MI, DL, get(LowOpc), LowReg).addReg(AddrReg);
    if (HighOpc == Z80::LD8rp) {
      // Compute high address
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::INC24r : Z80::INC16r), AddrReg)
          .addReg(AddrReg);
      if (!AddrOp.isKill())
        // Restore address register
        BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::DEC24r : Z80::DEC16r),
                AddrReg).addReg(AddrReg);
    } else if (LowOpc == Z80::LD8ro) {
      // Fixup if both are offset
      MachineOperand &OffsetMO = MI.getOperand(2);
      MIB.add(OffsetMO);
      OffsetMO.setImm(OffsetMO.getImm() + 1);
      assert(isInt<8>(OffsetMO.getImm()) && "LD88 can't have maximum offset.");
    }
    if (LoadHighDirect) {
      BuildMI(MBB, Next, DL, get(Z80::LD8gg))
          .addReg(TRI.getSubReg(OrigReg, Z80::sub_low),
                  RegState::Define | getDeadRegState(DstOp.isDead()))
          .addReg(LowReg, RegState::Kill);
    } else if (Index) {
      if (Reg == Z80::HL)
        // Restore scratch register and prepare to set original register below
        BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa),
                ScratchReg).addReg(ScratchReg);
      else
        // Set original register directly
        copyPhysReg(MBB, Next, DL, OrigReg, Reg);
    } else if (Overlap)
      copyPhysReg(MBB, Next, DL, OrigReg, Reg, true);
    if (SaveScratch)
      // Restore scratch register or set original register
      applySPAdjust(*BuildMI(
          MBB, Next, DL, get(Is24Bit ? Z80::POP24r : Z80::POP16r),
          Index && Reg == Z80::HL
              ? Is24Bit ? TRI.getMatchingSuperReg(OrigReg, Z80::sub_short,
                                                  &Z80::R24RegClass)
                        : OrigReg
              : ScratchReg));
    expandPostRAPseudo(*MIB);
    expandPostRAPseudo(MI);
    break;
  }
  case Z80::LD8or:
  case Z80::LD8pr: {
    MachineOperand &SrcOp = MI.getOperand(MI.getNumExplicitOperands() - 1);
    if (Z80::I8RegClass.contains(SrcOp.getReg())) {
      auto SaveAF = BuildMI(MBB, MI, DL,
                            get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF));
      addLiveAFUses(SaveAF);
      applySPAdjust(*SaveAF);
      copyPhysReg(MBB, MI, DL, Z80::A, SrcOp.getReg(), SrcOp.isKill());
      SrcOp.setReg(Z80::A);
      SrcOp.setIsKill();
      applySPAdjust(
          *BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    }
    MI.setDesc(get(Opc == Z80::LD8or ? Z80::LD8og : Z80::LD8pg));
    break;
  }
  case Z80::LD88pr:
  case Z80::LD88or: {
    assert(!Subtarget.has16BitEZ80Ops() &&
           "LD88pr/LD88or should not be used on the ez80 in 16-bit mode");
    const MachineOperand &AddrOp = MI.getOperand(0);
    MCRegister AddrReg = AddrOp.getReg();
    MachineOperand &SrcOp = MI.getOperand(MI.getNumExplicitOperands() - 1);
    MCRegister OrigReg = SrcOp.getReg();
    MCRegister Reg = OrigReg;
    unsigned LowOpc = Opc == Z80::LD88pr ? Z80::LD8pr : Z80::LD8or;
    unsigned HighOpc =
        RI.isSubRegisterEq(Z80::UHL, AddrReg) ? Z80::LD8pr : Z80::LD8or;
    bool Index = Z80::I16RegClass.contains(Reg);
    if (Index)
      Reg = Z80::HL;
    bool Overlap = RI.isSubRegisterEq(AddrReg, Reg);
    if (Overlap && Index) {
      // Just use DE instead, so there's no overlap to worry about.
      Reg = Z80::DE;
      Overlap = false;
      assert(!RI.isSubRegisterEq(AddrReg, Reg) && "Shouldn't overlap");
    }
    assert((!Overlap || HighOpc == Z80::LD8pr) &&
           "If we are overlapping, then high shouldn't be offset");
    MCRegister ScratchReg =
        Is24Bit
            ? TRI.getMatchingSuperReg(Reg, Z80::sub_short, &Z80::R24RegClass)
            : Reg;
    MCRegister OrigHighReg = TRI.getSubReg(Reg, Z80::sub_high);
    MCRegister HighReg = OrigHighReg;
    if (Index) {
      MCRegister OrigSuperReg =
          TRI.getMatchingSuperReg(OrigReg, Z80::sub_short, &Z80::R24RegClass);
      // Save scratch register or prepare to set scratch register. A dead
      // scratch value need not be defined, unlike the source value used to
      // initialize HL through EX (SP),HL.
      MCRegister SaveReg =
          UseLEA || Reg == Z80::DE ? ScratchReg
                                  : Is24Bit ? OrigSuperReg : OrigReg;
      LiveRegUnits Live(TRI);
      Live.addLiveOuts(MBB);
      for (auto I = MBB.end(); I != Next;) {
        const MachineInstr &Instr = *--I;
        if (!Instr.isDebugInstr())
          Live.stepBackward(Instr);
      }
      const bool ScratchDead =
          MF.getRegInfo().tracksLiveness() && Live.available(ScratchReg);
      applySPAdjust(
          *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
               .addReg(SaveReg,
                       getUndefRegState(SaveReg == ScratchReg && ScratchDead)));
      if (UseLEA)
        // Set scratch register
        BuildMI(MBB, MI, DL, get(Z80::LEA24ro), ScratchReg)
            .addReg(OrigSuperReg).addImm(0);
      else if (Reg == Z80::HL)
        // The exchange gets its result from the stack. The incoming scratch
        // value only matters if it is needed after the spill.
        BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa),
                ScratchReg).addReg(ScratchReg, getUndefRegState(ScratchDead));
      else
        // Set scratch register directly
        copyPhysReg(MBB, MI, DL, Reg, OrigReg);
    } else if (Overlap) {
      // Save A
      applySPAdjust(
          *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF)));
      HighReg = Z80::A;
    }
    MI.setDesc(get(HighOpc));
    SrcOp.setReg(TRI.getSubReg(Reg, Z80::sub_high));
    if (LowOpc != HighOpc) {
      assert(LowOpc == Z80::LD8pr && HighOpc == Z80::LD8or &&
             "Can't offset low only");
      // Fixup if converting high to offset
      SrcOp.ChangeToImmediate(1);
      MIB.addReg(HighReg);
    } else
      SrcOp.setReg(HighReg);
    MIB = BuildMI(MBB, MI, DL, get(LowOpc)).addReg(AddrReg);
    if (HighOpc == Z80::LD8pr) {
      if (Overlap) {
        assert(!Index && "Should have changed to DE above");
        // Save high reg in A so it isn't clobbered by the inc below
        copyPhysReg(MBB, MI, DL, HighReg, OrigHighReg, false);
      }
      // Compute high address
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::INC24r : Z80::INC16r), AddrReg)
          .addReg(AddrReg);
      if (!AddrOp.isKill())
        // Restore address register
        BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::DEC24r : Z80::DEC16r),
                AddrReg).addReg(AddrReg);
    } else if (LowOpc == Z80::LD8or) {
      // Fixup if both are offset
      MachineOperand &OffsetMO = MI.getOperand(1);
      MIB.add(OffsetMO);
      OffsetMO.setImm(OffsetMO.getImm() + 1);
      assert(isInt<8>(OffsetMO.getImm()) && "LD88 can't have maximum offset.");
    }
    MIB.addReg(TRI.getSubReg(Reg, Z80::sub_low));
    if (Index)
      // Restore scratch register
      applySPAdjust(*BuildMI(
          MBB, Next, DL, get(Is24Bit ? Z80::POP24r : Z80::POP16r), ScratchReg));
    else if (Overlap)
      // Restore A
      applySPAdjust(
          *BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    expandPostRAPseudo(*MIB);
    expandPostRAPseudo(MI);
    break;
  }
  case Z80::LD16rm:
    expandLoadStoreWord(&Z80::A16RegClass, Z80::LD16am,
                        &Z80::O16RegClass, Z80::LD16gm, MI, 0);
    break;
  case Z80::LD24rm:
    expandLoadStoreWord(&Z80::A24RegClass, Z80::LD24am,
                        &Z80::O24RegClass, Z80::LD24gm, MI, 0);
    break;
  case Z80::LD16mr:
    expandLoadStoreWord(&Z80::A16RegClass, Z80::LD16ma,
                        &Z80::O16RegClass, Z80::LD16mg, MI, 1);
    break;
  case Z80::LD24mr:
    expandLoadStoreWord(&Z80::A24RegClass, Z80::LD24ma,
                        &Z80::O24RegClass, Z80::LD24mg, MI, 1);
    break;
  case Z80::CALL16r:
  case Z80::CALL24r: {
    const char *Symbol;
    switch (MI.getOperand(0).getReg()) {
    default: llvm_unreachable("Unexpected indcall register");
    case Z80::HL: case Z80::UHL: Symbol = "_indcallhl"; break;
    case Z80::IX: case Z80::UIX: Symbol = "_indcallix"; break;
    case Z80::IY: case Z80::UIY: Symbol = "_indcall"; break;
    }
    MI.setDesc(get(Opc == Z80::CALL24r ? Z80::CALL24 : Z80::CALL16));
    MI.getOperand(0).ChangeToES(Symbol);
    break;
  }
  case Z80::EI_RETI:
    BuildMI(MBB, MI, DL, get(Z80::EI));
    MI.setDesc(get(Is24Bit ? Z80::RETI24 : Z80::RETI16));
    break;
  case Z80::TCRETURN16:
    MI.setDesc(get(Z80::JP16));
    break;
  case Z80::TCRETURN24:
    MI.setDesc(get(Z80::JP24));
    break;
  case Z80::TCRETURN16r:
    MI.setDesc(get(Z80::JP16r));
    break;
  case Z80::TCRETURN24r:
    MI.setDesc(get(Z80::JP24r));
    break;
  case TargetOpcode::INSERT_SUBREG:
    copyPhysReg(MBB, MI, DL, MI.getOperand(0).getReg(),
                MI.getOperand(1).getReg(), MI.getOperand(1).isKill());
    copyPhysReg(
        MBB, MI, DL,
        TRI.getSubReg(MI.getOperand(0).getReg(), MI.getOperand(3).getImm()),
        MI.getOperand(2).getReg(), MI.getOperand(2).isKill());
    MI.eraseFromParent();
    return true;
  case TargetOpcode::EXTRACT_SUBREG:
    copyPhysReg(
        MBB, MI, DL, MI.getOperand(0).getReg(),
        TRI.getSubReg(MI.getOperand(1).getReg(), MI.getOperand(2).getImm()),
        MI.getOperand(1).isKill());
    MI.eraseFromParent();
    return true;
  }
  LLVM_DEBUG(MI.dump());
  return true;
}

bool Z80InstrInfo::analyzeCompare(const MachineInstr &MI, Register &SrcReg,
                                  Register &SrcReg2, int64_t &CmpMask,
                                  int64_t &CmpValue) const {
  switch (MI.getOpcode()) {
  default: return false;
  case Z80::OR8ar:
  case Z80::TST8ag:
    if (MI.getOperand(0).getReg() != Z80::A)
      return false;
    LLVM_FALLTHROUGH;
  case Z80::Cmp8a0:
    // Compare against zero.
    SrcReg = Z80::A;
    SrcReg2 = 0;
    CmpMask = 0;
    CmpValue = 0;
    break;
  case Z80::CP8ai:
  case Z80::SUB8ai:
    SrcReg = Z80::A;
    SrcReg2 = 0;
    CmpMask = ~0;
    CmpValue = MI.getOperand(0).getImm();
    break;
  case Z80::TST8ai:
    SrcReg = Z80::A;
    SrcReg2 = 0;
    CmpMask = MI.getOperand(0).getImm();
    CmpValue = 0;
    break;
  case Z80::CP8ar:
  case Z80::SUB8ar:
    SrcReg = Z80::A;
    SrcReg2 = MI.getOperand(0).getReg();
    CmpMask = 0;
    CmpValue = 0;
    break;
  case Z80::CP8ap:
  case Z80::CP8ao:
  case Z80::SUB8ap:
  case Z80::SUB8ao:
    SrcReg = Z80::A;
    SrcReg2 = 0;
    CmpMask = 0;
    CmpValue = 0;
    break;
  }
  MachineBasicBlock::const_reverse_iterator I = MI, E = MI.getParent()->rend();
  while (++I != E && I->isFullCopy())
    for (Register *Reg : {&SrcReg, &SrcReg2})
      if (Reg->isPhysical() && *Reg == I->getOperand(0).getReg())
        *Reg = I->getOperand(1).getReg();
  return true;
}

/// Check whether the first instruction, whose only purpose is to update flags,
/// can be made redundant. CP8ar is made redundant by SUB8ar if the operands are
/// the same.
/// SrcReg, SrcReg2: register operands for FlagI.
/// ImmValue: immediate for FlagI if it takes an immediate.
inline static bool isRedundantFlagInstr(MachineInstr &FI, Register SrcReg,
                                        Register SrcReg2, int ImmMask,
                                        int ImmValue, MachineInstr &OI) {
  if (ImmMask == ~0)
    return (FI.getOpcode() == Z80::CP8ai && OI.getOpcode() == Z80::SUB8ai) &&
           OI.getOperand(1).getImm() == ImmValue;
  return (FI.getOpcode() == Z80::CP8ar && OI.getOpcode() == Z80::SUB8ar) &&
         OI.getOperand(1).getReg() == SrcReg2;
}

/// Check whether the instruction sets the sign and zero flag based on its
/// result.
inline static bool isSZSettingInstr(const MachineInstr &MI) {
  switch (MI.getOpcode()) {
  default: return false;
  case Z80::INC8r:   case Z80::INC8p:   case Z80::INC8o:
  case Z80::DEC8r:   case Z80::DEC8p:   case Z80::DEC8o:
  case Z80::ADD8ar:  case Z80::ADD8ai:  case Z80::ADD8ap:  case Z80::ADD8ao:
  case Z80::ADC8ar:  case Z80::ADC8ai:  case Z80::ADC8ap:  case Z80::ADC8ao:
  case Z80::SUB8ar:  case Z80::SUB8ai:  case Z80::SUB8ap:  case Z80::SUB8ao:
  case Z80::SBC8ar:  case Z80::SBC8ai:  case Z80::SBC8ap:  case Z80::SBC8ao:
  case Z80::AND8ar:  case Z80::AND8ai:  case Z80::AND8ap:  case Z80::AND8ao:
  case Z80::XOR8ar:  case Z80::XOR8ai:  case Z80::XOR8ap:  case Z80::XOR8ao:
  case Z80:: OR8ar:  case Z80:: OR8ai:  case Z80:: OR8ap:  case Z80:: OR8ao:
  case Z80::TST8ag:  case Z80::TST8ai:  case Z80::TST8ap:
  case Z80::NEG:     case Z80::Sub16ao: case Z80::Sub24ao:
  case Z80::ADD16aa: case Z80::ADD16ao: case Z80::ADD16as:
  case Z80::SBC16aa: case Z80::SBC16ao: case Z80::SBC16as:
  case Z80::ADC16aa: case Z80::ADC16ao: case Z80::ADC16as:
  case Z80::ADD24aa: case Z80::ADD24ao: case Z80::ADD24as:
  case Z80::SBC24aa: case Z80::SBC24ao: case Z80::SBC24as:
  case Z80::ADC24aa: case Z80::ADC24ao: case Z80::ADC24as:
  case Z80::RLC8g:   case Z80::RLC8p:   case Z80::RLC8o:
  case Z80::RRC8g:   case Z80::RRC8p:   case Z80::RRC8o:
  case Z80:: RL8g:   case Z80:: RL8p:   case Z80:: RL8o:
  case Z80:: RR8g:   case Z80:: RR8p:   case Z80:: RR8o:
  case Z80::SLA8g:   case Z80::SLA8p:   case Z80::SLA8o:
  case Z80::SRA8g:   case Z80::SRA8p:   case Z80::SRA8o:
  case Z80::SRL8g:   case Z80::SRL8p:   case Z80::SRL8o:
    return true;
  }
}

bool Z80::setsSignAndZeroFromAccumulatorResult(const MachineInstr &MI) {
  if (MI.getOpcode() == Z80::OR8ar && MI.getOperand(0).getReg() == Z80::A &&
      MI.getOperand(0).isUndef())
    return false;
  return MI.definesRegister(Z80::A, nullptr) && isSZSettingInstr(MI);
}

bool Z80::isMatchingRMW(const MachineInstr &LoadMI, const MachineInstr &RMWMI) {
  switch (LoadMI.getOpcode()) {
  default: return false;
  case Z80::LD8rp:
  case Z80::LD8gp:
    switch (RMWMI.getOpcode()) {
    default: return false;
    case Z80::INC8p:
    case Z80::DEC8p:
    case Z80::RLC8p:
    case Z80::RRC8p:
    case Z80:: RL8p:
    case Z80:: RR8p:
    case Z80::SLA8p:
    case Z80::SRA8p:
    case Z80::SRL8p:
      return LoadMI.getOperand(1).isIdenticalTo(RMWMI.getOperand(0));
    }
  case Z80::LD8ro:
  case Z80::LD8go:
    switch (RMWMI.getOpcode()) {
    default: return false;
    case Z80::INC8o:
    case Z80::DEC8o:
    case Z80::RLC8o:
    case Z80::RRC8o:
    case Z80:: RL8o:
    case Z80:: RR8o:
    case Z80::SLA8o:
    case Z80::SRA8o:
    case Z80::SRL8o:
      return LoadMI.getOperand(1).isIdenticalTo(RMWMI.getOperand(0)) &&
             LoadMI.getOperand(2).isIdenticalTo(RMWMI.getOperand(1));
    }
  }
}

/// Check if there exists an earlier instruction that operates on the same
/// source operands and sets flags in the same way as Compare; remove Compare if
/// possible.
bool Z80InstrInfo::optimizeCompareInstr(MachineInstr &CmpInstr, Register SrcReg,
                                        Register SrcReg2, int64_t CmpMask,
                                        int64_t CmpValue,
                                        const MachineRegisterInfo *MRI) const {
  // If we are comparing against zero, check whether we can use MI to update F.
  bool IsCmpZero = CmpMask == ~0 && !CmpValue;

  // Check whether we can replace SUB with CP.
  unsigned CpOpc;
  switch (CmpInstr.getOpcode()) {
  default: CpOpc = 0; break;
  case Z80::SUB8ai: CpOpc = IsCmpZero ? Z80::OR8ar : Z80::CP8ai; break;
  case Z80::SUB8ar: CpOpc = Z80::CP8ar; break;
  case Z80::SUB8ap: CpOpc = Z80::CP8ap; break;
  case Z80::SUB8ao: CpOpc = Z80::CP8ao; break;
  }
  if (CpOpc) {
    int DeadDef =
        CmpInstr.findRegisterDefOperandIdx(Z80::A, nullptr, /*isDead*/ true);
    if (DeadDef == -1)
      return false;
    // There is no use of the destination register, so we replace SUB with CP.
    CmpInstr.setDesc(get(CpOpc));
    if (CpOpc == Z80::OR8ar)
      CmpInstr.getOperand(0).ChangeToRegister(Z80::A, false);
    else
      CmpInstr.removeOperand(DeadDef);
  }

  // Get the unique definition of SrcReg.
  MachineInstr *MI;
  Register LookthroughReg = SrcReg;
  do
    MI = MRI->getUniqueVRegDef(LookthroughReg);
  while (MI && MI->isFullCopy() &&
         (LookthroughReg = MI->getOperand(1).getReg()).isVirtual());
  if (!MI) return false;

  MachineBasicBlock::iterator I = CmpInstr, Def = MI;

  const TargetRegisterInfo &TRI = getRegisterInfo();
  if (Def != MI->getParent()->begin()) {
    auto PrevII = std::prev(Def);
    if (Z80::isMatchingRMW(*MI, *PrevII))
      MI = &*PrevII;
  }

  // If MI is not in the same BB as CmpInstr, do not optimize.
  if (IsCmpZero && (MI->getParent() != CmpInstr.getParent() ||
                    !isSZSettingInstr(*MI)))
    return false;

  // We are searching for an earlier instruction, which will be stored in
  // SubInstr, that can make CmpInstr redundant.
  MachineInstr *SubInstr = nullptr;

  // We iterate backwards, starting from the instruction before CmpInstr, and
  // stopping when we reach the definition of a source register or the end of
  // the BB. RI points to the instruction before CmpInstr. If the definition is
  // in this BB, RE points to it, otherwise RE is the beginning of the BB.
  MachineBasicBlock::reverse_iterator RE = CmpInstr.getParent()->rend();
  if (CmpInstr.getParent() == MI->getParent())
    RE = Def.getReverse(); // points to MI
  for (auto RI = ++I.getReverse(); RI != RE; ++RI) {
    MachineInstr &Instr = *RI;
    // Check whether CmpInstr can be made redundant by the current instruction.
    if (!IsCmpZero && isRedundantFlagInstr(CmpInstr, SrcReg, SrcReg2, CmpMask,
                                           CmpValue, Instr)) {
      SubInstr = &Instr;
      break;
    }

    // If this instruction modifies F, we can't remove CmpInstr.
    if (Instr.modifiesRegister(Z80::F, &TRI))
      return false;
  }

  // Return false if no candidates exist.
  if (!IsCmpZero && !SubInstr)
    return false;

  // Scan forward from the instruction after CmpInstr for uses of F.
  // It is safe to remove CmpInstr if F is redefined or killed.
  // If we are at the end of the BB, we need to check whether F is live-out.
  bool IsSafe = false;
  MachineBasicBlock::iterator E = CmpInstr.getParent()->end();
  for (++I; I != E; ++I) {
    const MachineInstr &Instr = *I;
    bool ModifiesFlags = Instr.modifiesRegister(Z80::F, &TRI);
    bool UsesFlags = Instr.readsRegister(Z80::F, &TRI);
    if (ModifiesFlags && !UsesFlags) {
      IsSafe = true;
      break;
    }
    if (!ModifiesFlags && !UsesFlags)
      continue;
    if (IsCmpZero) {
      Z80::CondCode OldCC;
      switch (Instr.getOpcode()) {
      default:
        OldCC = Z80::COND_INVALID;
        break;
      case Z80::JQCC:
        OldCC = Z80::CondCode(Instr.getOperand(1).getImm());
        break;
      case Z80::ADC8ar: case Z80::ADC8ai: case Z80::ADC8ap: case Z80::ADC8ao:
      case Z80::SBC8ar: case Z80::SBC8ai: case Z80::SBC8ap: case Z80::SBC8ao:
      case Z80::SBC16ao:case Z80::ADC16ao:
        OldCC = Z80::COND_C;
        break;
      }
      switch (OldCC) {
      default: return false;
      case Z80::COND_NZ: case Z80::COND_Z:
      case Z80::COND_P: case Z80::COND_M:
        break;
      }
    }
    if (ModifiesFlags || Instr.killsRegister(Z80::F, &TRI)) {
      // It is safe to remove CmpInstr if F is updated again or killed.
      IsSafe = true;
      break;
    }
  }
  if (IsCmpZero && !IsSafe) {
    MachineBasicBlock *MBB = CmpInstr.getParent();
    for (MachineBasicBlock *Successor : MBB->successors())
      if (Successor->isLiveIn(Z80::F))
        return false;
  }

  // The instruction to be updated is either Sub or MI.
  if (IsCmpZero)
    SubInstr = MI;

  // Make sure Sub instruction defines F and mark the def live.
  unsigned i = 0, e = SubInstr->getNumOperands();
  for (; i != e; ++i) {
    MachineOperand &MO = SubInstr->getOperand(i);
    if (MO.isReg() && MO.isDef() && MO.getReg() == Z80::F) {
      MO.setIsDead(false);
      break;
    }
  }
  assert(i != e && "Unable to locate a def EFLAGS operand");

  CmpInstr.eraseFromParent();
  return true;
}

MachineInstr *Z80InstrInfo::optimizeLoadInstr(MachineInstr &MI,
                                              const MachineRegisterInfo *MRI,
                                              Register &FoldAsLoadDefReg,
                                              MachineInstr *&DefMI) const {
  // Check whether we can move DefMI here.
  DefMI = MRI->getUniqueVRegDef(FoldAsLoadDefReg);
  bool SawStore = false;
  if (!DefMI || !DefMI->isSafeToMove(SawStore))
    return nullptr;

  // Collect information about virtual register operands of MI.
  SmallVector<unsigned, 1> SrcOperandIds;
  for (unsigned i = 0, e = MI.getNumOperands(); i != e; ++i) {
    MachineOperand &MO = MI.getOperand(i);
    if (!MO.isReg())
      continue;
    Register Reg = MO.getReg();
    if (Reg != FoldAsLoadDefReg)
      continue;
    // Do not fold if we have a subreg use or a def.
    if (MO.getSubReg() || MO.isDef())
      return nullptr;
    SrcOperandIds.push_back(i);
  }
  if (SrcOperandIds.empty())
    return nullptr;

  // Check whether we can fold the def into SrcOperandId.
  if (MachineInstr *FoldMI = foldMemoryOperand(MI, SrcOperandIds, *DefMI)) {
    FoldAsLoadDefReg = Register();
    return FoldMI;
  }

  return nullptr;
}

bool Z80InstrInfo::isRegisterOperandSubClassEq(
    const MachineOperand &RegMO, const TargetRegisterClass &RC) const {
  assert(RegMO.isReg() && "Expected a register operand.");

  const TargetRegisterInfo &TRI = getRegisterInfo();
  const MachineInstr &MI = *RegMO.getParent();
  const MachineFunction &MF = *MI.getMF();
  const MachineRegisterInfo &MRI = MF.getRegInfo();

  Register Reg = RegMO.getReg();
  if (Reg.isPhysical())
    return RC.contains(Reg);

  assert(Reg.isVirtual() && "Expected a physical or virtual register.");
  const TargetRegisterClass &RegRC = *MRI.getRegClass(Reg);
  if (unsigned SubReg = RegMO.getSubReg())
    return TRI.getMatchingSuperRegClass(&RegRC, &RC, SubReg) == &RegRC;
  return RC.hasSubClassEq(&RegRC);
}

void Z80InstrInfo::updateOperandRegConstraints(MachineFunction &MF,
                                               MachineInstr &NewMI) const {
  MachineRegisterInfo &MRI = MF.getRegInfo();

  for (unsigned Idx : llvm::seq(0u, NewMI.getNumOperands())) {
    MachineOperand &MO = NewMI.getOperand(Idx);
    // We only need to update constraints on virtual register operands.
    if (!MO.isReg())
      continue;
    Register Reg = MO.getReg();
    if (!Reg.isVirtual())
      continue;

    auto *NewRC =
        MRI.constrainRegClass(Reg, getRegClass(NewMI.getDesc(), Idx));
    if (!NewRC) {
      LLVM_DEBUG(
          dbgs() << "WARNING: Unable to update register constraint for operand "
                 << Idx << " of instruction:\n";
          NewMI.dump(); dbgs() << "\n");
    }
  }
}

MachineInstr *Z80InstrInfo::foldMemoryOperandImpl(
    MachineFunction &MF, MachineInstr &MI, unsigned OpNum,
    ArrayRef<MachineOperand> MOs, MachineBasicBlock::iterator InsertPt,
    unsigned Size) const {
  bool IsOff;
  if (MOs.size() == 1 && MOs[0].isReg())
    IsOff = false;
  else if (MOs.size() == 2 && (MOs[0].isReg() || MOs[0].isFI()) &&
           MOs[1].isImm())
    IsOff = true;
  else
    return nullptr;

  unsigned Opc;
  unsigned OpSize = 1;
  if (OpNum == 1) {
    unsigned CommuteOpc = 0;
    switch (MI.getOpcode()) {
    default:
      break;
    case Z80::ADD8_gisel:
      CommuteOpc = IsOff ? Z80::ADD8_gisel_o : Z80::ADD8_gisel_p;
      break;
    case Z80::AND8_gisel:
      CommuteOpc = IsOff ? Z80::AND8_gisel_o : Z80::AND8_gisel_p;
      break;
    case Z80::XOR8_gisel:
      CommuteOpc = IsOff ? Z80::XOR8_gisel_o : Z80::XOR8_gisel_p;
      break;
    case Z80::OR8_gisel:
      CommuteOpc = IsOff ? Z80::OR8_gisel_o : Z80::OR8_gisel_p;
      break;
    }

    if (CommuteOpc) {
      if (Size && Size != OpSize)
        return nullptr;

      MachineInstrBuilder MIB(
          MF, MF.CreateMachineInstr(get(CommuteOpc), MI.getDebugLoc(), true));
      MIB.add(MI.getOperand(0)).add(MI.getOperand(2));
      for (auto &AddrMO : MOs)
        MIB.add(AddrMO);
      for (auto &MO : MI.implicit_operands())
        MIB.add(MO);
      updateOperandRegConstraints(MF, *MIB);
      InsertPt->getParent()->insert(InsertPt, MIB);
      return MIB;
    }
  }

  switch (OpNum) {
  default: return nullptr;
  case 0:
    switch (MI.getOpcode()) {
    default: return nullptr;
    case Z80::BIT8gb: Opc = IsOff ? Z80::BIT8ob : Z80::BIT8pb; break;
    case Z80::ADD8ar: Opc = IsOff ? Z80::ADD8ao : Z80::ADD8ap; break;
    case Z80::ADC8ar: Opc = IsOff ? Z80::ADC8ao : Z80::ADC8ap; break;
    case Z80::SUB8ar: Opc = IsOff ? Z80::SUB8ao : Z80::SUB8ap; break;
    case Z80::SBC8ar: Opc = IsOff ? Z80::SBC8ao : Z80::SBC8ap; break;
    case Z80::AND8ar: Opc = IsOff ? Z80::AND8ao : Z80::AND8ap; break;
    case Z80::XOR8ar: Opc = IsOff ? Z80::XOR8ao : Z80::XOR8ap; break;
    case Z80:: OR8ar: Opc = IsOff ? Z80:: OR8ao : Z80:: OR8ap; break;
    case Z80::TST8ag:
      if (IsOff)
        return nullptr;
      Opc = Z80::TST8ap;
      break;
    case TargetOpcode::COPY:
      if (!isRegisterOperandSubClassEq(MI.getOperand(1), Z80::R8RegClass))
        return nullptr;
      Opc = IsOff ? Z80::LD8or : Z80::LD8pr;
      break;
    }
    break;
  case 1:
    switch (MI.getOpcode()) {
    default: return nullptr;
    case TargetOpcode::COPY:
      if (!isRegisterOperandSubClassEq(MI.getOperand(0), Z80::R8RegClass))
        return nullptr;
      Opc = IsOff ? Z80::LD8ro : Z80::LD8rp;
      break;
    }
    break;
  case 2:
    switch (MI.getOpcode()) {
    default: return nullptr;
    case Z80::ADD8_gisel: Opc = IsOff ? Z80::ADD8_gisel_o : Z80::ADD8_gisel_p; break;
    case Z80::SUB8_gisel: Opc = IsOff ? Z80::SUB8_gisel_o : Z80::SUB8_gisel_p; break;
    case Z80::AND8_gisel: Opc = IsOff ? Z80::AND8_gisel_o : Z80::AND8_gisel_p; break;
    case Z80::XOR8_gisel: Opc = IsOff ? Z80::XOR8_gisel_o : Z80::XOR8_gisel_p; break;
    case Z80::OR8_gisel:  Opc = IsOff ? Z80::OR8_gisel_o  : Z80::OR8_gisel_p;  break;
    }
    break;
  }

  if (Size && Size != OpSize)
    return nullptr;

  MachineInstrBuilder MIB(
      MF, MF.CreateMachineInstr(get(Opc), MI.getDebugLoc(), true));
  for (unsigned Idx : llvm::seq(0u, MI.getNumOperands())) {
    MachineOperand &MO = MI.getOperand(Idx);
    if (Idx == OpNum) {
      assert(MO.isReg() && "Expected to fold into reg operand!");
      for (auto &AddrMO : MOs)
        MIB.add(AddrMO);
    } else
      MIB.add(MO);
  }
  updateOperandRegConstraints(MF, *MIB);
  InsertPt->getParent()->insert(InsertPt, MIB);
  return MIB;
}

MachineInstr *
Z80InstrInfo::foldMemoryOperandImpl(MachineFunction &MF, MachineInstr &MI,
                                    ArrayRef<unsigned> Ops,
                                    MachineBasicBlock::iterator InsertPt,
                                    int FrameIndex, LiveIntervals *LIS,
                                    VirtRegMap *VRM) const {
  for (auto Op : Ops)
    if (MI.getOperand(Op).getSubReg())
      return nullptr;

  // F8 (flags) register spill sequence uses EX which introduces physreg defs
  // that InlineSpiller cannot handle. reject folding for F8 to force the
  // standard spill path
  if (MI.isCopy()) {
    const MachineRegisterInfo &MRI = MF.getRegInfo();
    for (auto Op : Ops) {
      Register Reg = MI.getOperand(Op).getReg();
      if (Reg.isVirtual() &&
          Z80::F8RegClass.hasSubClassEq(MRI.getRegClass(Reg)))
        return nullptr;
    }
  }

  const MachineFrameInfo &MFI = MF.getFrameInfo();
  unsigned Size = MFI.getObjectSize(FrameIndex);

  if (Ops.size() != 1)
    return nullptr;

  MachineOperand MOs[2] = {MachineOperand::CreateFI(FrameIndex),
                           MachineOperand::CreateImm(0)};
  return foldMemoryOperandImpl(MF, MI, Ops[0], MOs, InsertPt, Size);
}

MachineInstr *
Z80InstrInfo::foldMemoryOperandImpl(MachineFunction &MF, MachineInstr &MI,
                                    ArrayRef<unsigned> Ops,
                                    MachineBasicBlock::iterator InsertPt,
                                    MachineInstr &LoadMI,
                                    LiveIntervals *LIS) const {
  for (auto Op : Ops)
    if (MI.getOperand(Op).getSubReg())
      return nullptr;

  int FrameIndex;
  if (isLoadFromStackSlot(LoadMI, FrameIndex))
    return foldMemoryOperandImpl(MF, MI, Ops, InsertPt, FrameIndex, LIS);

  if (Ops.size() != 1)
    return nullptr;

  auto MOs = LoadMI.explicit_uses();
  return foldMemoryOperandImpl(MF, MI, Ops[0], {MOs.begin(), MOs.end()},
                               InsertPt);
}

static cl::opt<unsigned> Z80OutlineMinBytes(
    "z80-machine-outliner-min-sequence-bytes", cl::Hidden, cl::init(16),
    cl::desc("Minimum bytes in an eZ80 outlined sequence"));

// ADL CALL/RET preserve every register and flag except the temporary stack
// return address. Therefore a straight-line, stack-independent sequence needs
// no save/restore frame and no ordinary C ABI clobber mask.
std::optional<std::unique_ptr<outliner::OutlinedFunction>>
Z80InstrInfo::getOutliningCandidateInfo(
    const MachineModuleInfo &MMI,
    std::vector<outliner::Candidate> &RepeatedSequenceLocs,
    unsigned MinRepeats) const {
  if (RepeatedSequenceLocs.size() < MinRepeats)
    return std::nullopt;
  unsigned SequenceSize = 0;
  for (const MachineInstr &MI : RepeatedSequenceLocs.front())
    if (!MI.isMetaInstruction())
      SequenceSize += getInstSizeInBytes(MI);
  if (SequenceSize < Z80OutlineMinBytes)
    return std::nullopt;
  for (outliner::Candidate &C : RepeatedSequenceLocs)
    C.setCallInfo(0, 4); // Native ADL CALL, including the 24-bit target.
  return std::make_unique<outliner::OutlinedFunction>(
      RepeatedSequenceLocs, SequenceSize, 1, 0); // Native RET.
}

bool Z80InstrInfo::isFunctionSafeToOutlineFrom(
    MachineFunction &MF, bool OutlineFromLinkOnceODRs) const {
  const Function &F = MF.getFunction();
  return Subtarget.is24Bit() && !MF.needsFrameMoves() && !F.hasSection() &&
         !F.hasFnAttribute("interrupt") && !F.hasFnAttribute(Attribute::Naked) &&
         (OutlineFromLinkOnceODRs || !F.hasLinkOnceODRLinkage());
}

bool Z80InstrInfo::shouldOutlineFromFunctionByDefault(MachineFunction &MF) const {
  // Sharing code adds a CALL/RET pair. Keep this a size-first policy; ordinary
  // speed-optimized functions remain untouched unless explicitly requested.
  return MF.getFunction().hasMinSize();
}

outliner::InstrType Z80InstrInfo::getOutliningTypeImpl(
    const MachineModuleInfo &MMI, MachineBasicBlock::iterator &MIT,
    unsigned Flags) const {
  const MachineInstr &MI = *MIT;
  if (MI.isCall() || MI.isTerminator() || MI.isInlineAsm() ||
      MI.isCFIInstruction() || MI.isBundled() || MI.getDesc().isPseudo() ||
      MI.getFlag(MachineInstr::FrameSetup) ||
      MI.getFlag(MachineInstr::FrameDestroy) ||
      MI.hasUnmodeledSideEffects() || MI.getOpcode() == Z80::EXAF ||
      MI.getOpcode() == Z80::EXX16 || MI.getOpcode() == Z80::EXX24)
    return outliner::InstrType::Illegal;
  // Inspect descriptors as well: some existing late instructions omit their
  // implicit register operands. CALL changes both stack views, PC and R;
  // also keep interrupt/memory-base state outside outlined regions.
  for (MCRegister Reg :
       {Z80::SPL, Z80::SPS, Z80::PC, Z80::R, Z80::I, Z80::MB})
    if (MI.readsRegister(Reg, &RI) || MI.modifiesRegister(Reg, &RI) ||
        MI.getDesc().hasImplicitUseOfPhysReg(Reg) ||
        MI.getDesc().hasImplicitDefOfPhysReg(Reg))
      return outliner::InstrType::Illegal;
  return outliner::InstrType::Legal;
}

void Z80InstrInfo::buildOutlinedFrame(
    MachineBasicBlock &MBB, MachineFunction &MF,
    const outliner::OutlinedFunction &OF) const {
  // The target's final address/peephole passes run after outlining. Model
  // both results and live-through state at RET, rather than letting those
  // passes treat the void IR helper as having no observable output. For
  // example, ADD IY,DE must not become LEA while its DE/F outputs are live.
  SmallSet<Register, 32> ReturnRegs;
  for (const auto &LI : MBB.liveins())
    ReturnRegs.insert(LI.PhysReg);
  for (MachineInstr &MI : MBB) {
    for (MachineOperand &MO : MI.operands()) {
      if (!MO.isReg() || !MO.getReg())
        continue;
      if (MO.isDef()) {
        ReturnRegs.insert(MO.getReg());
        MO.setIsDead(false);
      } else {
        MO.setIsKill(false);
      }
    }
    for (MCPhysReg Reg : MI.getDesc().implicit_defs())
      ReturnRegs.insert(Reg);
  }
  auto Ret = BuildMI(MBB, MBB.end(), DebugLoc(), get(Z80::RET24));
  for (Register Reg : ReturnRegs)
    if (Reg && Reg != Z80::SPL && Reg != Z80::SPS && Reg != Z80::PC)
      Ret.addReg(Reg, RegState::Implicit);
}

MachineBasicBlock::iterator Z80InstrInfo::insertOutlinedCall(
    Module &M, MachineBasicBlock &MBB, MachineBasicBlock::iterator &It,
    MachineFunction &MF, outliner::Candidate &C) const {
  It = BuildMI(MBB, It, DebugLoc(), get(Z80::CALL24))
           .addGlobalAddress(&MF.getFunction());
  return It;
}
