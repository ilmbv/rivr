// rivr - Atmel AVR32 frame layout, branch relaxation and encoding
// (after the Atmel AVR32 Architecture Document, doc32000)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "avr32.h"
#include "codegen/emit.h"
#include "codegen/frame.h"

namespace avr32 {

static constexpr char names[] =
#define OP(op, name, ...) name "\0"
#include "codegen/avr32/ops.def"
    ;

AVR32::AVR32() {
  stackAlign = 4;
  name = "avr32";
  dwarfSP = SP;
  dwarfRA = LR;
  cfaEntry = 0;
  raOnStack = false;
  bigEndian = true;
  is64 = false;
  elfMachine = 0x18ad;  // EM_AVR32 (Linux arch/avr32)
  pageSize = 4096;
  baseAddr = 0x10000;
  elfAbs32 = elfAbsWord = ELF_32;
  cc = CC_AVR32;
  abiExt = ABI_EXT_NONE;
  maxAlign = 4;
  softFloat = true;
  features = FT_UITOF | FT_UFTOI | FT_MUL | FT_DIV | FT_BSWAP | FT_SELECT | FT_CLZ | FT_ABS | FT_BITREV;

  // Caller-saved argument registers: R12..R8 (allocatable)
  addRange(RC_INT, R8, R12, false, true, 1);
  // Callee-saved allocatable: R0..R5; R6..R7 reserved as spill/div/encoder scratch
  addRange(RC_INT, R0, R5, false, true, -1);
  addRange(RC_INT, R6, R7, false, false, -1);
  ri.callerSaved.set(LR);
  setScratch(RC_INT, R6, R7, 2);
}

u32 AVR32::constCost(i64 v) const {
  i32 x = (i32)v;
  return fits21(x) ? 1 : 2;
}

u32 AVR32::immCost(::Op op, i64 v) const {
  i32 x = (i32)v;
  if (op == ::Op::Sub && fits16(x))
    return 0;
  if (op == ::Op::Add && fits16(-(i64)x))
    return 0;
  return constCost(v);
}

void AVR32::operands(const MInst& m, Vec<u32>& uses, Vec<u32>& defs, bool& clobber) {
  static constexpr u8 regs[] = {R12, R11, R10, R9, R8};
  static constexpr CallOps co = {P_ENTRY, CALL, ICALL, TAIL, RET, countof(regs), regs, 0x1fu, countof(regs), regs};
  if (stdOperands(m, co, uses, defs, clobber))
    return;
  if (m.op == DIVS || m.op == DIVU || m.op == MULSD || m.op == MULUD)
    defs.push(R7);
  if (m.op == SCALL) {
    uses.push(R8);
    for (u32 k = 0; k < m.aux && k < countof(sysRegs); k++)
      uses.push(sysRegs[k]);
    defs.push(R12);
  }
}

bool AVR32::addImm(const MInst& m, u32& r, i64& k) {
  if (m.op != SUBI || m.r[0] != m.r[1])
    return false;
  r = m.r[0];
  k = -m.imm;
  return true;
}

bool AVR32::dispFits(const MInst& m, i64 d) {
  return (m.op >= LDW && m.op <= STB) && fits16(d);
}

SpillForm AVR32::spillForm(u32, u8) { return {LDW, STW, SP}; }

bool AVR32::reloadCopy(u32 d, u32 s, MInst& m) {
  setI(m, MOV, d, s, 0);
  return true;
}

bool AVR32::isCopy(const MInst& m, u32& d, u32& s) {
  if (m.op != MOV)
    return false;
  d = m.r[0];
  s = m.r[1];
  return true;
}

bool AVR32::remat(const MInst& m) {
  return m.op == LI || m.op == LA || m.op == LAF;
}

u32 AVR32::rematCost(const MInst& m) {
  return m.op == LI ? constCost(m.imm) : 2;
}

void AVR32::finalize(MFunc& f) {
  i64 localOff = alignUp((i64)f.outArgs, 4);
  for (MSlot& s : f.slots) {
    u32 a = s.align ? s.align : 4;
    if (a > 4)
      a = 4;
    localOff = alignUp(localOff, (i64)a);
    s.offset = localOff;
    localOff += s.size;
  }
  i64 localSize = alignUp(localOff, 4);

  // Track used callee-saved registers and whether encoder needs R7 for large offsets.
  bool needR7 = false;
  for (MBlock& b : f.blocks)
    for (MInst& m : b.insts) {
      if (m.flags & MF_DBG)
        continue;
      for (u32 k = 0; k < (u32)m.nd + m.nu; k++)
        if (m.r[k] <= R7)
          f.usedRegs.set(m.r[k]);
      if (m.op == DIVS || m.op == DIVU || m.op == MULSD || m.op == MULUD) {
        f.usedRegs.set(R6);
        f.usedRegs.set(R7);
      }
      if (m.op == SCALL && m.aux >= 5)
        f.usedRegs.set(R6);
      if (m.op == SCALL && m.aux >= 6)
        f.usedRegs.set(R5);
    }

  i64 maxSave = 9 * 4;  // R0..R7 + LR
  if (!fits16(localSize) || !fits16(-localSize))
    needR7 = true;
  for (MBlock& b : f.blocks)
    for (MInst& m : b.insts) {
      if (m.flags & MF_DBG)
        continue;
      i64 off = m.imm + (m.flags & MF_FRAME ? f.slots[m.sym].offset : m.flags & MF_INARG ? localSize + maxSave
                                                                                         : 0);
      if ((m.op >= LDW && m.op <= STB) || m.op == SUBI)
        if (!fits16(off) || !fits16(-off))
          needR7 = true;
    }
  if (needR7)
    f.usedRegs.set(R7);

  u32 saveMask = 0;
  u32 nSaved = 0;
  for (u32 r = R0; r <= R7; r++)
    if (f.usedRegs.has(r)) {
      saveMask |= 1u << r;
      nSaved++;
    }
  if (f.hasCalls) {
    saveMask |= 1u << LR;
    nSaved++;
  }

  i64 saveBytes = (i64)nSaved * 4;
  i64 frameSize = saveBytes + localSize;
  checkFrameSize(f, frameSize);
  f.frameSize = frameSize;
  f.cfaFromSP = frameSize;

  Vec<MInst> pro, epi;
  if (saveMask) {
    MInst st;
    st.op = STM;
    st.imm = saveMask;
    markCfiDef(st, saveBytes);
    pro.push(st);
    // stm --sp pushes highest-numbered register first (lowest address = lowest reg).
    i64 off = saveBytes;
    for (u32 r = R0; r <= LR; r++)
      if (saveMask & (1u << r)) {
        pushCfi(pro, P_CFI, r, off, true);
        off -= 4;
      }
  }
  if (localSize) {
    MInst sub;
    sub.op = ADDSP;
    sub.imm = -localSize;
    markCfiDef(sub, frameSize);
    pro.push(sub);

    MInst add;
    add.op = ADDSP;
    add.imm = localSize;
    markCfiDef(add, saveBytes);
    epi.push(add);
  }
  if (saveMask) {
    MInst ld;
    ld.op = LDM;
    ld.imm = saveMask;
    markCfiDef(ld, 0);
    epi.push(ld);
    for (u32 r = R0; r <= LR; r++)
      if (saveMask & (1u << r))
        pushCfi(epi, P_CFI, r, 0, false);
  }

  // Patch slot offsets: slots live at [SP + slot.offset], incoming args at [SP + frameSize + off].
  for (MBlock& b : f.blocks)
    for (MInst& m : b.insts) {
      if (m.flags & MF_FRAME) {
        i64 off = f.slots[m.sym].offset + m.imm;
        if (m.op == SUBI)
          m.imm = -off;  // SUBI computes d = SP - imm = SP + off
        else
          m.imm = off;
        m.flags &= ~MF_FRAME;
      } else if (m.flags & MF_INARG) {
        m.imm = frameSize + m.imm;
        m.flags &= ~MF_INARG;
      }
    }

  if (frameSize > 0) {
    Vec<u8> need;
    need.assign(f.blocks.n, 1);
    insertFrame(f, *this, pro, epi, RET, TAIL, need, P_CFI);
  } else {
    for (MBlock& b : f.blocks)
      for (u32 j = 0; j < b.insts.n; j++)
        if (b.insts[j].op == P_ENTRY) {
          b.insts.erase(j);
          break;
        }
  }
}

namespace {

struct Avr32Emit : Emitter {
  AVR32& T;
  Avr32Emit(AVR32& t, MFunc& fn, Obj& ob) : Emitter(fn, ob, true), T(t) {}

  u32 codeAlign() override { return 2; }
  u32 funcAlign() override { return 4; }
  bool isJump(const MInst& m) override { return m.op == BR; }
  bool isCondBr(const MInst& m) override { return m.op == BRCC; }
  void invert(MInst& m) override { m.imm = invCond((u8)m.imm); }

  u8 relax(const MInst& m, i64 dist) override {
    if (m.op == BR)
      return (dist >= -1024 && dist <= 1022) ? 0 : 1;
    if (m.op == BRCC)
      return (m.imm < 8 && dist >= -256 && dist <= 254) ? 0 : 1;
    return 0;
  }

  void emitMov(u32 d, u32 s) {
    if (d != s)
      b16((s << 9) | 0x0090 | d);
  }

  void emitLi(u32 d, i32 v) {
    if (fits8(v)) {
      b16(0x3000 | (((u32)v & 0xff) << 4) | d);
      return;
    }
    if (fits21(v)) {
      u32 u = (u32)v;
      b32(0xE0600000u | (((u >> 17) & 0xf) << 25) | (((u >> 16) & 1) << 20) | (d << 16) | (u & 0xffff));
      return;
    }
    u32 u = (u32)v;
    // lo fits unsigned in 21-bit signed mov; orh fills upper halfword (AVR32A rev 1).
    b32(0xE0600000u | (d << 16) | (u & 0xffff));
    b32(0xEA100000u | (d << 16) | (u >> 16));
  }

  void emitAddSp(i64 delta) {
    i64 sub = -delta;
    if (sub == 0)
      return;
    if ((sub & 3) == 0 && fits8(sub >> 2)) {
      b16(0x2000 | ((((u32)(sub >> 2)) & 0xff) << 4) | SP);
      return;
    }
    if (fits16(sub)) {
      b32(0xE0C00000u | (SP << 25) | (SP << 16) | ((u32)sub & 0xffff));
      return;
    }
    emitLi(R7, (i32)delta);
    b16((R7 << 9) | SP);
  }

  void emitSymAddr(u32 d, u8 rsym, u32 sym, i64 add) {
    // mov d, 0; orh d, hi16(sym); orl d, lo16(sym)
    b16(0x3000 | d);
    reloc(RK_HI16, rsym, sym, add);
    b32(0xEA100000u | (d << 16));
    reloc(RK_LO16, rsym, sym, add);
    b32(0xE8100000u | (d << 16));
  }

  void encode(const MInst& m, u8 reach, i64 here) override {
    if ((m.flags & MF_DBG) || m.op == OP_DBG || m.op == P_ENTRY || m.op == P_CFI)
      return;
    switch (m.op) {
    case MOV: emitMov(m.r[0], m.r[1]); break;
    case LI: emitLi(m.r[0], (i32)m.imm); break;
    case LA: emitSymAddr(m.r[0], RS_DATA, m.sym, m.imm); break;
    case LAF: emitSymAddr(m.r[0], RS_FUNC, m.sym, 0); break;
    case LAB: {
      // PC-relative: load (boff[sym] - (here + 8)) into d, then add d, pc.
      i32 diff = m.sym < boff.n ? (i32)(boff[m.sym] - (here + 8)) : 0;
      u32 u = (u32)diff;
      b32(0xE0600000u | (m.r[0] << 16) | (u & 0xffff));
      b32(0xEA100000u | (m.r[0] << 16) | (u >> 16));
      b16((PC << 9) | m.r[0]);
      break;
    }
    case ADD:
      if (m.r[0] == m.r[1])
        b16((m.r[2] << 9) | m.r[0]);
      else
        b32(0xE0000000u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]);
      break;
    case SUB:
      if (m.r[0] == m.r[1])
        b16((m.r[2] << 9) | 0x0010 | m.r[0]);
      else
        b32(0xE0000100u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]);
      break;
    case SUBI:
      if (fits16(m.imm)) {
        b32(0xE0C00000u | (m.r[1] << 25) | (m.r[0] << 16) | ((u32)m.imm & 0xffff));
      } else {
        emitLi(R7, (i32)(-m.imm));
        if (m.r[0] == m.r[1])
          b16((R7 << 9) | m.r[0]);
        else
          b32(0xE0000000u | (m.r[1] << 25) | (R7 << 16) | m.r[0]);
      }
      break;
    case RSUBI:
      b32(0xE0001100u | (m.r[1] << 25) | (m.r[0] << 16) | ((u32)m.imm & 0xff));
      break;
    case AND:
      if (m.r[0] == m.r[1])
        b16((m.r[2] << 9) | 0x0060 | m.r[0]);
      else
        b32(0xE1E00000u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]);
      break;
    case OR:
      if (m.r[0] == m.r[1])
        b16((m.r[2] << 9) | 0x0040 | m.r[0]);
      else
        b32(0xE1E01000u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]);
      break;
    case EOR:
      if (m.r[0] == m.r[1])
        b16((m.r[2] << 9) | 0x0050 | m.r[0]);
      else
        b32(0xE1E02000u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]);
      break;
    case ANDL: b32(0xE0100000u | (m.r[0] << 16) | ((u32)m.imm & 0xffff)); break;
    case ANDH: b32(0xE4100000u | (m.r[0] << 16) | ((u32)m.imm & 0xffff)); break;
    case ORL: b32(0xE8100000u | (m.r[0] << 16) | ((u32)m.imm & 0xffff)); break;
    case ORH: b32(0xEA100000u | (m.r[0] << 16) | ((u32)m.imm & 0xffff)); break;
    case EORL: b32(0xEC100000u | (m.r[0] << 16) | ((u32)m.imm & 0xffff)); break;
    case EORH: b32(0xEE100000u | (m.r[0] << 16) | ((u32)m.imm & 0xffff)); break;
    case LSL: b32(0xE0000940u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]); break;
    case LSR: b32(0xE0000A40u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]); break;
    case ASR: b32(0xE0000840u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]); break;
    case LSLI: b32(0xE0001500u | (m.r[1] << 25) | (m.r[0] << 16) | ((u32)m.imm & 31)); break;
    case LSRI: b32(0xE0001600u | (m.r[1] << 25) | (m.r[0] << 16) | ((u32)m.imm & 31)); break;
    case ASRI: b32(0xE0001400u | (m.r[1] << 25) | (m.r[0] << 16) | ((u32)m.imm & 31)); break;
    case MUL: b32(0xE0000240u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]); break;
    case MULSD: b32(0xE0000440u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]); break;
    case MULUD: b32(0xE0000640u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]); break;
    case DIVS: b32(0xE0000C00u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]); break;
    case DIVU: b32(0xE0000D00u | (m.r[1] << 25) | (m.r[2] << 16) | m.r[0]); break;
    case NEG: b16(0x5C30 | m.r[0]); break;
    case COM: b16(0x5CD0 | m.r[0]); break;
    case ABS: b16(0x5C40 | m.r[0]); break;
    case CLZ: b32(0xE0001200u | (m.r[1] << 25) | (m.r[0] << 16)); break;
    case SWAPB: b16(0x5CB0 | m.r[0]); break;
    case BREV: b16(0x5C90 | m.r[0]); break;
    case CASTSB: b16(0x5C60 | m.r[0]); break;
    case CASTSH: b16(0x5C80 | m.r[0]); break;
    case CASTUB: b16(0x5C50 | m.r[0]); break;
    case CASTUH: b16(0x5C70 | m.r[0]); break;
    case LDW:
    case LDSH:
    case LDUH:
    case LDSB:
    case LDUB: {
      static constexpr u32 opc[] = {0xE0F00000u, 0xE1000000u, 0xE1100000u, 0xE1200000u, 0xE1300000u};
      u32 base = m.r[1];
      i64 disp = m.imm;
      if (!fits16(disp)) {
        emitLi(R7, (i32)disp);
        b32(0xE0000000u | (base << 25) | (R7 << 16) | R7);
        base = R7;
        disp = 0;
      }
      b32(opc[m.op - LDW] | (base << 25) | (m.r[0] << 16) | ((u32)disp & 0xffff));
      break;
    }
    case STW:
    case STH:
    case STB: {
      static constexpr u32 opc[] = {0xE1400000u, 0xE1500000u, 0xE1600000u};
      u32 base = m.r[0];
      i64 disp = m.imm;
      if (!fits16(disp)) {
        emitLi(R7, (i32)disp);
        b32(0xE0000000u | (base << 25) | (R7 << 16) | R7);
        base = R7;
        disp = 0;
      }
      b32(opc[m.op - STW] | (base << 25) | (m.r[1] << 16) | ((u32)disp & 0xffff));
      break;
    }
    case CPW: b16((m.r[1] << 9) | 0x0030 | m.r[0]); break;
    case CPWI:
      if (fits6(m.imm)) {
        b16(0x5800 | (((u32)m.imm & 0x3f) << 4) | m.r[0]);
      } else {
        u32 u = (u32)(i32)m.imm;
        b32(0xE0400000u | (((u >> 17) & 0xf) << 25) | (((u >> 16) & 1) << 20) | (m.r[0] << 16) | (u & 0xffff));
      }
      break;
    case SRCC: b16(0x5F00 | (((u32)m.imm & 15) << 4) | m.r[0]); break;
    case MOVCC:
      b32(0xE0001700u | (m.r[2] << 25) | (m.r[0] << 16) | (((u32)m.imm & 15) << 4));
      break;
    case BR: {
      i64 d = dest(m) - here;
      if (reach == 0) {
        u32 d10 = (u32)(d >> 1);
        b16(0xC008 | ((d10 & 0xff) << 4) | ((d10 >> 8) & 3));
      } else {
        u32 d21 = (u32)(d >> 1);
        b32(0xE0800000u | (((d21 >> 17) & 0xf) << 25) | (((d21 >> 16) & 1) << 20) | (AL << 16) | (d21 & 0xffff));
      }
      break;
    }
    case BRCC: {
      i64 d = dest(m) - here;
      u32 cc = (u32)m.imm & 15;
      if (reach == 0 && cc < 8) {
        u32 d8 = (u32)(d >> 1);
        b16(0xC000 | ((d8 & 0xff) << 4) | cc);
      } else {
        u32 d21 = (u32)(d >> 1);
        b32(0xE0800000u | (((d21 >> 17) & 0xf) << 25) | (((d21 >> 16) & 1) << 20) | (cc << 16) | (d21 & 0xffff));
      }
      break;
    }
    case CALL:
      reloc(RK_PCREL22, RS_FUNC, m.sym, 0);
      b32(0xE0A00000u);  // rcall 0
      break;
    case TAIL:
      reloc(RK_PCREL22, RS_FUNC, m.sym, 0);
      b32(0xE08F0000u);  // bral 0
      break;
    case ICALL: b16(0x5D10 | m.r[0]); break;
    case TAILIND:
    case JMPT: b16((m.r[0] << 9) | 0x0090 | PC); break;  // mov pc, r
    case RET: b16((LR << 9) | 0x0090 | PC); break;       // mov pc, lr
    case SCALL: b16(0xD733); break;
    case NOP: b16(0xD703); break;
    case STM: b32(0xEBC00000u | (SP << 16) | ((u32)m.imm & 0xffff)); break;
    case LDM: b32(0xE3C00000u | (SP << 16) | ((u32)m.imm & 0xffff)); break;
    case ADDSP: emitAddSp(m.imm); break;
    default: fatal("internal: avr32 encode op %d", m.op);
    }
  }
};

}  // namespace

void AVR32::emit(MFunc& f, Obj& o) {
  Avr32Emit e(*this, f, o);
  e.run();
}

void AVR32::emitStart(Obj& o, u32 mainIdx, u8 mainTy, bool args) {
  while (o.text.n & 3)
    putN(o.text, 0xD703, 2, true);
  o.startOff = o.text.n;
  auto e16 = [&](u16 w) { putN(o.text, w, 2, true); };
  auto e32 = [&](u32 w) { putN(o.text, w, 4, true); };
  if (args) {
    // r12 = *(sp) (argc); r11 = sp + 4 (argv)
    e32(0xE0F00000u | (SP << 25) | (R12 << 16));
    e32(0xE0C00000u | (SP << 25) | (R11 << 16) | ((u32)(-4) & 0xffff));
  }
  // rcall main
  o.relocs.push(Reloc{o.text.n, RK_PCREL22, RS_FUNC, mainIdx, 0});
  e32(0xE0A00000u);
  if (mainTy == IT_VOID)
    e16((u16)(0x3000 | R12));  // mov r12, 0
  // r8 = 1 (NR_EXIT); scall
  e16((u16)(0x3000 | (1 << 4) | R8));
  e16(0xD733);
}

void AVR32::applyReloc(Obj& o, const Reloc& r, u64 P, u64 S) {
  u8* p = o.text.p + r.off;
  u64 v = S;
  switch (r.kind) {
  case RK_PCREL22: {
    i64 dist = (i64)(v - P);
    if (dist < -(1 << 21) || dist >= (1 << 21) || (dist & 1))
      fatal("avr32: PCREL22 relocation out of range (%lld)", (long long)dist);
    u32 d21 = (u32)(dist >> 1);
    u32 w = (u32)getN(p, 4, true);
    w &= 0xE1EF0000u;
    w |= (((d21 >> 17) & 0xf) << 25) | (((d21 >> 16) & 1) << 20) | (d21 & 0xffff);
    setN(p, w, 4, true);
    break;
  }
  case RK_HI16:
    setN(p + 2, (v >> 16) & 0xffff, 2, true);
    break;
  case RK_LO16:
    setN(p + 2, v & 0xffff, 2, true);
    break;
  case RK_ABS32:
    setN(p, v, 4, true);
    break;
  default:
    fatal("internal: avr32 reloc %u", r.kind);
  }
}

void AVR32::elfRelocs(const Reloc& r, Vec<ElfReloc>& out) {
  switch (r.kind) {
  case RK_PCREL22: out.push(ElfReloc{r.off, ELF_22H_PCREL, 0, false}); break;
  case RK_HI16: out.push(ElfReloc{r.off, ELF_HI16, 0, false}); break;
  case RK_LO16: out.push(ElfReloc{r.off, ELF_LO16, 0, false}); break;
  case RK_ABS32: out.push(ElfReloc{r.off, ELF_32, 0, false}); break;
  default: fatal("internal: avr32 elf reloc %u", r.kind);
  }
}

const char* AVR32::opName(u16 op) { return op < OP_COUNT ? nthStr(names, op) : "?"; }

const char* AVR32::regName(u32 r, char* buf) {
  if (r <= R12) {
    snprintf(buf, REG_NAME_SIZE, "r%u", r);
    return buf;
  }
  if (r == SP)
    return "sp";
  if (r == LR)
    return "lr";
  if (r == PC)
    return "pc";
  snprintf(buf, REG_NAME_SIZE, "v%u", r - VREG0);
  return buf;
}

u8 AVR32::symKind(u16 op) {
  return stdSymKind(op, op == BR || op == BRCC || op == LAB, CALL, TAIL, LAF, LA);
}

u32 AVR32::dwarfReg(u32 r) { return r; }

}  // namespace avr32

Target* targetAVR32() { return new avr32::AVR32(); }
