// rivr - Atmel AVR32 instruction selection
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "avr32.h"
#include "codegen/isel.h"

namespace avr32 {

namespace {

struct Sel : ISel {
  Sel(IRModule& m, IRFunc& fn, MFunc& out) : ISel(m, fn, out) {
    spReg = SP;
    slotOp = SUBI;
    laOp = LA;
    lafOp = LAF;
    stLdW = LDW;
    stStW = STW;
    memOps = {
        {{LDUB, LDUH, LDW, 0}, {LDSB, LDSH, LDW, 0}},
        {STB, STH, STW, 0},
        {},
        {},
    };
  }

  bool dispOk(i64 d) override { return fits16(d); }
  bool tailOk(Inst*) override { return true; }
  void tailCall(Inst* i) override { stdTailCall(i, TAIL); }
  bool foldsSelect(Inst* c) override { return isCmp(c->op); }

  void access(MInst& m, Inst* i, u32 bi, bool) override {
    placeAddr(address(i->args[0], i->size), m, bi, i->size);
  }

  void entry() override { putP(P_ENTRY); }
  void selImm(u32 d, i64 val) override { putU(LI, d, (i32)val); }
  void selMov(u32 d, u32 s, u8) override { putI(MOV, d, s); }

  u32 abiArgReg(const ArgLoc& l) override {
    if (l.reg < countof(argRegs))
      return argRegs[l.reg];
    fatal("internal: avr32 argReg %u", l.reg);
  }

  u8 cmpCond(::Op op) {
    switch (op) {
    case ::Op::Eq: return EQ;
    case ::Op::Ne: return NE;
    case ::Op::LtS: return LT;
    case ::Op::LeS: return LE;
    case ::Op::LtU: return CS;
    case ::Op::LeU: return LS;
    default: fatal("internal: avr32 cmp %d", (int)op);
    }
  }

  u8 emitCmp(Inst* a, Inst* b, ::Op op) {
    u8 cc = cmpCond(op);
    if (isC(b) && fits21((i32)b->imm)) {
      u32 ra = reg(a);
      MInst m;
      m.op = CPWI;
      m.nu = 1;
      m.r[0] = ra;
      m.imm = (i32)b->imm;
      put(m);
      return cc;
    }
    if (isC(a) && fits21((i32)a->imm)) {
      u32 rb = reg(b);
      MInst m;
      m.op = CPWI;
      m.nu = 1;
      m.r[0] = rb;
      m.imm = (i32)a->imm;
      put(m);
      static constexpr u8 swap[16] = {EQ, NE, LS, HI, LE, GT, MI, PL, CC, LT, GE, CS, VS, VC, QS, AL};
      return swap[cc];
    }
    u32 ra = reg(a), rb = reg(b);
    MInst m;
    m.op = CPW;
    m.nu = 2;
    m.r[0] = ra;
    m.r[1] = rb;
    put(m);
    return cc;
  }

  u8 emitCond(Inst* c) {
    if (isCmp(c->op))
      return emitCmp(c->args[0], c->args[1], c->op);
    u32 rc = reg(c);
    MInst m;
    m.op = CPWI;
    m.nu = 1;
    m.r[0] = rc;
    m.imm = 0;
    put(m);
    return NE;
  }

  void inst(Inst* i) override {
    if (i->op == ::Op::Phi || i->op == ::Op::SlotEnd)
      return;
    if (i->op == ::Op::CallRes) {
      putI(MOV, v(i), abiRetReg(callSig(i->args[0]).rets[(u32)i->imm]));
      return;
    }
    if (folded[i->id] == F_COND)
      return;
    switch (i->op) {
    case ::Op::Const:
    case ::Op::Slot:
    case ::Op::Global:
    case ::Op::Func:
      return;

    case ::Op::Arg:
      stdArg(i);
      return;

    case ::Op::Bitcast:
      copyTo(v(i), i->args[0]);
      return;

    case ::Op::Add: {
      u32 d = v(i);
      if (isC(i->args[1]) && fits16(-(i64)(i32)i->args[1]->imm)) {
        putI(SUBI, d, reg(i->args[0]), -(i64)(i32)i->args[1]->imm);
        return;
      }
      if (isC(i->args[0]) && fits16(-(i64)(i32)i->args[0]->imm)) {
        putI(SUBI, d, reg(i->args[1]), -(i64)(i32)i->args[0]->imm);
        return;
      }
      putR(ADD, d, reg(i->args[0]), reg(i->args[1]));
      return;
    }

    case ::Op::Sub: {
      u32 d = v(i);
      if (isC(i->args[1]) && fits16((i32)i->args[1]->imm)) {
        putI(SUBI, d, reg(i->args[0]), (i32)i->args[1]->imm);
        return;
      }
      if (isC(i->args[0]) && fits8((i32)i->args[0]->imm)) {
        putI(RSUBI, d, reg(i->args[1]), (i32)i->args[0]->imm);
        return;
      }
      putR(SUB, d, reg(i->args[0]), reg(i->args[1]));
      return;
    }

    case ::Op::And:
    case ::Op::Or:
    case ::Op::Xor: {
      u32 d = v(i);
      Inst* a = i->args[0];
      Inst* b = i->args[1];
      if (isC(a) && !isC(b))
        std::swap(a, b);
      if (isC(b)) {
        u32 imm = (u32)b->imm;
        if (i->op == ::Op::And && (imm & 0xffff0000u) == 0xffff0000u) {
          putI(MOV, d, reg(a));
          put2i(ANDL, d, imm & 0xffffu);
          return;
        }
        if (i->op == ::Op::And && (imm & 0x0000ffffu) == 0x0000ffffu) {
          putI(MOV, d, reg(a));
          put2i(ANDH, d, imm >> 16);
          return;
        }
        if (i->op == ::Op::Or && (imm & 0xffff0000u) == 0) {
          putI(MOV, d, reg(a));
          put2i(ORL, d, imm & 0xffffu);
          return;
        }
        if (i->op == ::Op::Or && (imm & 0x0000ffffu) == 0) {
          putI(MOV, d, reg(a));
          put2i(ORH, d, imm >> 16);
          return;
        }
        if (i->op == ::Op::Xor && (imm & 0xffff0000u) == 0) {
          putI(MOV, d, reg(a));
          put2i(EORL, d, imm & 0xffffu);
          return;
        }
        if (i->op == ::Op::Xor && (imm & 0x0000ffffu) == 0) {
          putI(MOV, d, reg(a));
          put2i(EORH, d, imm >> 16);
          return;
        }
      }
      putR(i->op == ::Op::And ? AND : i->op == ::Op::Or ? OR
                                                        : EOR,
           d, reg(a), reg(b));
      return;
    }

    case ::Op::Shl:
    case ::Op::ShrL:
    case ::Op::ShrA: {
      u32 d = v(i);
      if (isC(i->args[1])) {
        u32 sh = (u32)i->args[1]->imm & 31;
        putI(i->op == ::Op::Shl ? LSLI : i->op == ::Op::ShrL ? LSRI
                                                             : ASRI,
             d, reg(i->args[0]), sh);
      } else {
        putR(i->op == ::Op::Shl ? LSL : i->op == ::Op::ShrL ? LSR
                                                            : ASR,
             d, reg(i->args[0]), reg(i->args[1]));
      }
      return;
    }

    case ::Op::Mul:
      putR(MUL, v(i), reg(i->args[0]), reg(i->args[1]));
      return;

    case ::Op::MulHS:
    case ::Op::MulHU: {
      u32 d = v(i);
      u32 a = reg(i->args[0]), b = reg(i->args[1]);
      // muls.d/mulu.d write R7:R6 = Rx * Ry (high word in R7).
      putR(i->op == ::Op::MulHS ? MULSD : MULUD, R6, a, b);
      putI(MOV, d, R7);
      return;
    }

    case ::Op::DivS:
    case ::Op::DivU:
    case ::Op::RemS:
    case ::Op::RemU: {
      u32 d = v(i);
      u32 a = reg(i->args[0]), b = reg(i->args[1]);
      bool sig = i->op == ::Op::DivS || i->op == ::Op::RemS;
      bool rem = i->op == ::Op::RemS || i->op == ::Op::RemU;
      // divs/divu write quotient to even R6 and remainder to R7.
      putR(sig ? DIVS : DIVU, R6, a, b);
      putI(MOV, d, rem ? R7 : R6);
      return;
    }

    case ::Op::Neg:
      putI(MOV, v(i), reg(i->args[0]));
      put2i(NEG, v(i), 0);
      return;

    case ::Op::Not:
      putI(MOV, v(i), reg(i->args[0]));
      put2i(COM, v(i), 0);
      return;

    case ::Op::Abs:
      putI(MOV, v(i), reg(i->args[0]));
      put2i(ABS, v(i), 0);
      return;

    case ::Op::Clz: {
      u32 d = v(i), s = reg(i->args[0]);
      if (i->imm > 0 && i->imm < 32) {
        u32 t = newV();
        putI(LSLI, t, s, 32 - i->imm);
        putI(CLZ, d, t);
      } else {
        putI(CLZ, d, s);
      }
      return;
    }

    case ::Op::Bswap: {
      u32 d = v(i);
      putI(MOV, d, reg(i->args[0]));
      put2i(SWAPB, d, 0);
      if (i->imm == 16)
        putI(LSRI, d, d, 16);
      return;
    }

    case ::Op::BitRev: {
      u32 d = v(i);
      putI(MOV, d, reg(i->args[0]));
      put2i(BREV, d, 0);
      if (i->imm > 0 && i->imm < 32)
        putI(LSRI, d, d, 32 - i->imm);
      return;
    }

    case ::Op::SExt:
    case ::Op::ZExt: {
      u32 d = v(i);
      putI(MOV, d, reg(i->args[0]));
      if (i->imm == 8)
        put2i(i->op == ::Op::SExt ? CASTSB : CASTUB, d, 0);
      else if (i->imm == 16)
        put2i(i->op == ::Op::SExt ? CASTSH : CASTUH, d, 0);
      else if (i->imm > 0 && i->imm < 32) {
        u32 sh = 32 - (u32)i->imm;
        putI(LSLI, d, d, sh);
        putI(i->op == ::Op::SExt ? ASRI : LSRI, d, d, sh);
      }
      return;
    }

    case ::Op::Load:
      stdLoad(i);
      return;

    case ::Op::Store:
      stdStore(i);
      return;

    case ::Op::Eq:
    case ::Op::Ne:
    case ::Op::LtS:
    case ::Op::LeS:
    case ::Op::LtU:
    case ::Op::LeU: {
      u8 cc = emitCmp(i->args[0], i->args[1], i->op);
      putU(SRCC, v(i), cc);
      return;
    }

    case ::Op::Select: {
      u32 d = v(i);
      u32 tv = reg(i->args[1]), fv = reg(i->args[2]);
      u8 cc = emitCond(i->args[0]);
      putI(MOV, d, fv);
      MInst m;
      m.op = MOVCC;
      m.nd = 1;
      m.nu = 2;
      m.r[0] = d;
      m.r[1] = d;
      m.r[2] = tv;
      m.imm = cc;
      put(m);
      return;
    }

    case ::Op::Br:
      putBr(BR, i->bb->succs[0]->id);
      return;

    case ::Op::CondBr: {
      u8 cc = emitCond(i->args[0]);
      MInst m;
      m.op = BRCC;
      m.sym = i->bb->succs[0]->id;
      m.imm = cc;
      put(m);
      putBr(BR, i->bb->succs[1]->id);
      return;
    }

    case ::Op::JumpTable: {
      static constexpr JumpTableOps jt = {LAB, LDW, ADD, JMPT, LSLI, 0, 0, 0};
      stdJumpTable(i, jt);
      return;
    }

    case ::Op::Call:
    case ::Op::CallInd:
      stdCall(i, CALL, ICALL);
      return;

    case ::Op::Ret:
      stdRet(i, RET);
      return;

    case ::Op::Syscall:
      stdSyscall(i, SCALL, MOV, R8, R12, sysRegs, countof(sysRegs));
      return;

    case ::Op::Sp:
    case ::Op::StackSave:
      putI(MOV, v(i), SP);
      return;

    case ::Op::Pc:
      putI(MOV, v(i), PC);
      return;

    case ::Op::StackRestore:
      putI(MOV, SP, reg(i->args[0]));
      return;

    case ::Op::Prefetch:
      return;

    case ::Op::Asm:
      selectAsm(i);
      return;

    default:
      fatal("internal: avr32 cannot select op %d", (int)i->op);
    }
  }
};

}  // namespace

void AVR32::isel(IRModule& m, IRFunc& f, MFunc& mf) {
  Sel s(m, f, mf);
  s.run();
}

}  // namespace avr32
