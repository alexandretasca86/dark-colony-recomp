// 32-bit x86 decoder for the full dc.exe translator.
// Covers the instruction set found in the installed executable (integer, string, basic x87).
// Instructions outside that set produce Op::Invalid, and the generator turns them into traps.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace x86 {

enum class Op : uint8_t {
    Invalid,
    // Binary arithmetic and logic (dst, src)
    Add, Or, Adc, Sbb, And, Sub, Xor, Cmp, Test,
    // Unary
    Inc, Dec, Not, Neg,
    // Shifts and rotates (dst, count)
    Rol, Ror, Rcl, Rcr, Shl, Shr, Sar,
    // Multiplication and division
    Mul1, Imul1, Div, Idiv, Imul2, Imul3,
    // Data movement
    Mov, Movzx, Movsx, Lea, Xchg, Les, Lds, Setcc, Cwde, Cbw, Cdq, Cwd,
    // Stack
    Push, Pop, PopDiscard, Pushad, Popad, Pushfd, Popfd, Enter, Leave,
    // Control flow
    Jcc, Jmp, JmpIndirect, Call, CallIndirect, Ret, Loop, Loope, Loopne, Jecxz,
    // Strings
    Movs, Cmps, Stos, Lods, Scas,
    // Flags
    Clc, Stc, Cmc, Cld, Std, Sahf, Lahf,
    // Miscellaneous
    Nop, Int3, Wait, Hlt,
    // x87
    Fld, Fild, Fst, Fstp, Fist, Fistp, Fld1, Fldz, Fxch, Fchs, Fabs, Fsqrt, Frndint,
    Fadd, Fsub, Fsubr, Fmul, Fdiv, Fdivr,       // memory form or ST(0),ST(i) / ST(i),ST(0)
    Faddp, Fsubp, Fsubrp, Fmulp, Fdivp, Fdivrp, // ST(i),ST(0) form with pop
    Fiadd, Fisub, Fisubr, Fimul, Fidiv, Fidivr,
    Fcom, Fcomp, Fcompp, Fucom, Fucomp, Fucompp, Ftst,
    Fnstsw, Fnstcw, Fldcw, Fnclex, Fninit, Ffree,
};

enum class Kind : uint8_t { None, Reg, Mem, Imm, St };

enum Seg : uint8_t { SegNone, SegES, SegCS, SegSS, SegDS, SegFS, SegGS };

struct Operand {
    Kind kind = Kind::None;
    uint8_t size = 0; // bytes: 1, 2, 4; x87 memory: 2, 4, 8, 10
    uint8_t reg = 0;  // register (for 8 bits: 0-3 = AL..BL, 4-7 = AH..BH) or ST(i) index
    int8_t base = -1;
    int8_t index = -1;
    uint8_t scale = 1;
    uint8_t seg = SegNone;
    uint32_t disp = 0;
    uint32_t dispOffset = 0; // offset of the disp field within the instruction (for relocations)
    uint32_t imm = 0;
    uint32_t immOffset = 0;
};

struct Insn {
    uint32_t address = 0;
    uint8_t length = 0;
    Op op = Op::Invalid;
    uint8_t opsize = 4;
    uint8_t cond = 0;    // Jcc, Setcc
    uint8_t rep = 0;     // 0, 0xF2 (REPNE), 0xF3 (REP/REPE)
    uint8_t fpuInt = 0;  // integer memory size in x87 integer instructions
    uint8_t nops = 0;
    Operand o[3];
    uint32_t target = 0; // target of relative branches
    std::string error;
};

class Decoder {
public:
    // bytes points to the start of the instruction; available is how much can be read.
    static Insn Decode(const uint8_t* bytes, size_t available, uint32_t address)
    {
        Decoder d(bytes, available, address);
        Insn insn;
        insn.address = address;
        try {
            d.Run(insn);
        } catch (const char* reason) {
            insn = Insn{};
            insn.address = address;
            insn.op = Op::Invalid;
            insn.error = reason;
            insn.length = 1;
            return insn;
        }
        insn.length = static_cast<uint8_t>(d.pos);
        return insn;
    }

private:
    Decoder(const uint8_t* b, size_t n, uint32_t a) : bytes(b), available(n), address(a) {}

    const uint8_t* bytes;
    size_t available;
    uint32_t address;
    size_t pos = 0;
    uint8_t seg = SegNone;
    bool opsize16 = false;

    uint8_t U8()
    {
        if (pos >= available || pos >= 15) throw "truncated instruction";
        return bytes[pos++];
    }
    uint16_t U16()
    {
        const uint16_t lo = U8();
        return static_cast<uint16_t>(lo | (U8() << 8));
    }
    uint32_t U32()
    {
        uint32_t v = U16();
        return v | (static_cast<uint32_t>(U16()) << 16);
    }

    struct ModRM {
        uint8_t mod, reg, rm;
    };

    ModRM ReadModRM()
    {
        const uint8_t b = U8();
        return {static_cast<uint8_t>(b >> 6), static_cast<uint8_t>((b >> 3) & 7), static_cast<uint8_t>(b & 7)};
    }

    Operand Rm(const ModRM& m, uint8_t size)
    {
        Operand o;
        o.size = size;
        if (m.mod == 3) {
            o.kind = Kind::Reg;
            o.reg = m.rm;
            return o;
        }
        o.kind = Kind::Mem;
        o.seg = seg;
        uint8_t rm = m.rm;
        if (rm == 4) {
            const uint8_t sib = U8();
            const uint8_t scale = sib >> 6, index = (sib >> 3) & 7, base = sib & 7;
            o.scale = static_cast<uint8_t>(1u << scale);
            if (index != 4) o.index = static_cast<int8_t>(index);
            if (base == 5 && m.mod == 0) {
                o.dispOffset = static_cast<uint32_t>(pos);
                o.disp = U32();
            } else {
                o.base = static_cast<int8_t>(base);
            }
        } else if (rm == 5 && m.mod == 0) {
            o.dispOffset = static_cast<uint32_t>(pos);
            o.disp = U32();
            return o;
        } else {
            o.base = static_cast<int8_t>(rm);
        }
        if (m.mod == 1) {
            o.disp = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(U8())));
        } else if (m.mod == 2) {
            o.dispOffset = static_cast<uint32_t>(pos);
            o.disp = U32();
        }
        return o;
    }

    static Operand Reg(uint8_t r, uint8_t size)
    {
        Operand o;
        o.kind = Kind::Reg;
        o.reg = r;
        o.size = size;
        return o;
    }

    Operand Imm(uint8_t size, bool signExtendByte = false, uint8_t destSize = 0)
    {
        Operand o;
        o.kind = Kind::Imm;
        o.immOffset = static_cast<uint32_t>(pos);
        if (size == 1) {
            const uint8_t v = U8();
            o.imm = signExtendByte ? static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(v))) : v;
        } else if (size == 2) {
            o.imm = U16();
        } else {
            o.imm = U32();
        }
        o.size = destSize ? destSize : size;
        if (o.size == 2) o.imm &= 0xFFFF;
        if (o.size == 1) o.imm &= 0xFF;
        return o;
    }

    static Operand St(uint8_t i)
    {
        Operand o;
        o.kind = Kind::St;
        o.reg = i;
        return o;
    }

    void Set(Insn& insn, Op op, std::initializer_list<Operand> ops)
    {
        insn.op = op;
        insn.nops = 0;
        for (const auto& o : ops) insn.o[insn.nops++] = o;
    }

    uint8_t V() const { return opsize16 ? 2 : 4; }

    void Run(Insn& insn)
    {
        uint8_t b;
        for (;;) {
            b = U8();
            if (b == 0x66) opsize16 = true;
            else if (b == 0xF2 || b == 0xF3) insn.rep = b;
            else if (b == 0xF0) {}
            else if (b == 0x26) seg = SegES;
            else if (b == 0x2E) seg = SegCS;
            else if (b == 0x36) seg = SegSS;
            else if (b == 0x3E) seg = SegDS;
            else if (b == 0x64) seg = SegFS;
            else if (b == 0x65) seg = SegGS;
            else if (b == 0x67) throw "address-size prefix";
            else break;
        }
        insn.opsize = V();
        const uint8_t v = V();

        if (b < 0x40 && (b & 7) < 6) {
            static const Op alu[8] = {Op::Add, Op::Or, Op::Adc, Op::Sbb, Op::And, Op::Sub, Op::Xor, Op::Cmp};
            const Op op = alu[b >> 3];
            switch (b & 7) {
            case 0: { auto m = ReadModRM(); auto d = Rm(m, 1); Set(insn, op, {d, Reg(m.reg, 1)}); insn.opsize = 1; return; }
            case 1: { auto m = ReadModRM(); auto d = Rm(m, v); Set(insn, op, {d, Reg(m.reg, v)}); return; }
            case 2: { auto m = ReadModRM(); auto s = Rm(m, 1); Set(insn, op, {Reg(m.reg, 1), s}); insn.opsize = 1; return; }
            case 3: { auto m = ReadModRM(); auto s = Rm(m, v); Set(insn, op, {Reg(m.reg, v), s}); return; }
            case 4: Set(insn, op, {Reg(0, 1), Imm(1)}); insn.opsize = 1; return;
            case 5: Set(insn, op, {Reg(0, v), Imm(v)}); return;
            }
        }
        if (b >= 0x40 && b <= 0x47) { Set(insn, Op::Inc, {Reg(b & 7, v)}); return; }
        if (b >= 0x48 && b <= 0x4F) { Set(insn, Op::Dec, {Reg(b & 7, v)}); return; }
        if (b >= 0x50 && b <= 0x57) { Set(insn, Op::Push, {Reg(b & 7, v)}); return; }
        if (b >= 0x58 && b <= 0x5F) { Set(insn, Op::Pop, {Reg(b & 7, v)}); return; }
        if (b >= 0x70 && b <= 0x7F) {
            const auto rel = static_cast<int8_t>(U8());
            insn.op = Op::Jcc;
            insn.cond = b & 15;
            insn.target = address + static_cast<uint32_t>(pos) + static_cast<uint32_t>(static_cast<int32_t>(rel));
            return;
        }
        if (b >= 0x91 && b <= 0x97) { Set(insn, Op::Xchg, {Reg(0, v), Reg(b & 7, v)}); return; }
        if (b >= 0xB0 && b <= 0xB7) { Set(insn, Op::Mov, {Reg(b & 7, 1), Imm(1)}); insn.opsize = 1; return; }
        if (b >= 0xB8 && b <= 0xBF) { Set(insn, Op::Mov, {Reg(b & 7, v), Imm(v)}); return; }

        // Segment registers in the Win32 flat model: fixed selectors, loads ignored.
        auto selector = [](unsigned sreg) -> uint32_t {
            switch (sreg) {
            case 1: return 0x1B;  // CS
            case 4: return 0x3B;  // FS
            case 5: return 0x00;  // GS
            default: return 0x23; // ES, SS, DS
            }
        };
        if (b == 0x06 || b == 0x0E || b == 0x16 || b == 0x1E) {
            Operand o;
            o.kind = Kind::Imm;
            o.size = v;
            o.imm = selector(b >> 3);
            Set(insn, Op::Push, {o});
            return;
        }
        if (b == 0x07 || b == 0x17 || b == 0x1F) { insn.op = Op::PopDiscard; return; }

        switch (b) {
        case 0x0F: return TwoByte(insn);
        case 0x8C: {
            auto m = ReadModRM();
            Operand d = Rm(m, m.mod == 3 ? v : 2);
            Operand o;
            o.kind = Kind::Imm;
            o.size = d.size;
            o.imm = selector(m.reg);
            Set(insn, Op::Mov, {d, o});
            insn.opsize = d.size;
            return;
        }
        case 0x8E: { auto m = ReadModRM(); Rm(m, 2); insn.op = Op::Nop; return; }
        case 0x60: insn.op = Op::Pushad; return;
        case 0x61: insn.op = Op::Popad; return;
        case 0x68: Set(insn, Op::Push, {Imm(v)}); return;
        case 0x6A: Set(insn, Op::Push, {Imm(1, true, v)}); return;
        case 0x69: { auto m = ReadModRM(); auto s = Rm(m, v); Set(insn, Op::Imul3, {Reg(m.reg, v), s, Imm(v)}); return; }
        case 0x6B: { auto m = ReadModRM(); auto s = Rm(m, v); Set(insn, Op::Imul3, {Reg(m.reg, v), s, Imm(1, true, v)}); return; }
        case 0x80: case 0x81: case 0x83: {
            static const Op alu[8] = {Op::Add, Op::Or, Op::Adc, Op::Sbb, Op::And, Op::Sub, Op::Xor, Op::Cmp};
            auto m = ReadModRM();
            const uint8_t size = b == 0x80 ? 1 : v;
            auto d = Rm(m, size);
            Operand i = b == 0x81 ? Imm(v) : Imm(1, b == 0x83, size);
            Set(insn, alu[m.reg], {d, i});
            insn.opsize = size;
            return;
        }
        case 0x84: { auto m = ReadModRM(); auto d = Rm(m, 1); Set(insn, Op::Test, {d, Reg(m.reg, 1)}); insn.opsize = 1; return; }
        case 0x85: { auto m = ReadModRM(); auto d = Rm(m, v); Set(insn, Op::Test, {d, Reg(m.reg, v)}); return; }
        case 0x86: { auto m = ReadModRM(); auto d = Rm(m, 1); Set(insn, Op::Xchg, {d, Reg(m.reg, 1)}); insn.opsize = 1; return; }
        case 0x87: { auto m = ReadModRM(); auto d = Rm(m, v); Set(insn, Op::Xchg, {d, Reg(m.reg, v)}); return; }
        case 0x88: { auto m = ReadModRM(); auto d = Rm(m, 1); Set(insn, Op::Mov, {d, Reg(m.reg, 1)}); insn.opsize = 1; return; }
        case 0x89: { auto m = ReadModRM(); auto d = Rm(m, v); Set(insn, Op::Mov, {d, Reg(m.reg, v)}); return; }
        case 0x8A: { auto m = ReadModRM(); auto s = Rm(m, 1); Set(insn, Op::Mov, {Reg(m.reg, 1), s}); insn.opsize = 1; return; }
        case 0x8B: { auto m = ReadModRM(); auto s = Rm(m, v); Set(insn, Op::Mov, {Reg(m.reg, v), s}); return; }
        case 0x8D: {
            auto m = ReadModRM();
            if (m.mod == 3) throw "LEA with register operand";
            const auto saved = seg;
            seg = SegNone;
            auto s = Rm(m, v);
            seg = saved;
            Set(insn, Op::Lea, {Reg(m.reg, v), s});
            return;
        }
        case 0x8F: { auto m = ReadModRM(); if (m.reg) throw "invalid 8F"; Set(insn, Op::Pop, {Rm(m, v)}); return; }
        case 0x90: insn.op = Op::Nop; return;
        case 0x98: insn.op = opsize16 ? Op::Cbw : Op::Cwde; return;
        case 0x99: insn.op = opsize16 ? Op::Cwd : Op::Cdq; return;
        case 0x9B: insn.op = Op::Wait; return;
        case 0x9C: insn.op = Op::Pushfd; return;
        case 0x9D: insn.op = Op::Popfd; return;
        case 0x9E: insn.op = Op::Sahf; return;
        case 0x9F: insn.op = Op::Lahf; return;
        case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
            const uint8_t size = (b & 1) ? v : 1;
            Operand m;
            m.kind = Kind::Mem;
            m.size = size;
            m.seg = seg;
            m.dispOffset = static_cast<uint32_t>(pos);
            m.disp = U32();
            if (b < 0xA2) Set(insn, Op::Mov, {Reg(0, size), m});
            else Set(insn, Op::Mov, {m, Reg(0, size)});
            insn.opsize = size;
            return;
        }
        case 0xA4: case 0xA5: insn.op = Op::Movs; insn.opsize = (b & 1) ? v : 1; return;
        case 0xA6: case 0xA7: insn.op = Op::Cmps; insn.opsize = (b & 1) ? v : 1; return;
        case 0xA8: Set(insn, Op::Test, {Reg(0, 1), Imm(1)}); insn.opsize = 1; return;
        case 0xA9: Set(insn, Op::Test, {Reg(0, v), Imm(v)}); return;
        case 0xAA: case 0xAB: insn.op = Op::Stos; insn.opsize = (b & 1) ? v : 1; return;
        case 0xAC: case 0xAD: insn.op = Op::Lods; insn.opsize = (b & 1) ? v : 1; return;
        case 0xAE: case 0xAF: insn.op = Op::Scas; insn.opsize = (b & 1) ? v : 1; return;
        case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3: {
            static const Op sh[8] = {Op::Rol, Op::Ror, Op::Rcl, Op::Rcr, Op::Shl, Op::Shr, Op::Shl, Op::Sar};
            auto m = ReadModRM();
            const uint8_t size = (b & 1) ? v : 1;
            auto d = Rm(m, size);
            Operand c;
            if (b <= 0xC1) c = Imm(1);
            else if (b <= 0xD1) { c.kind = Kind::Imm; c.size = 1; c.imm = 1; }
            else c = Reg(1, 1); // CL
            Set(insn, sh[m.reg], {d, c});
            insn.opsize = size;
            return;
        }
        case 0xC2: { insn.op = Op::Ret; Operand i = Imm(2); insn.o[0] = i; insn.nops = 1; return; }
        case 0xC3: insn.op = Op::Ret; return;
        case 0xC4: case 0xC5: {
            auto m = ReadModRM();
            if (m.mod == 3) throw "LES/LDS with register operand";
            auto s = Rm(m, v);
            Set(insn, b == 0xC4 ? Op::Les : Op::Lds, {Reg(m.reg, v), s});
            return;
        }
        case 0xC6: { auto m = ReadModRM(); if (m.reg) throw "invalid C6"; auto d = Rm(m, 1); Set(insn, Op::Mov, {d, Imm(1)}); insn.opsize = 1; return; }
        case 0xC7: { auto m = ReadModRM(); if (m.reg) throw "invalid C7"; auto d = Rm(m, v); Set(insn, Op::Mov, {d, Imm(v)}); return; }
        case 0xC8: { insn.op = Op::Enter; insn.o[0] = Imm(2); insn.o[1] = Imm(1); insn.nops = 2; return; }
        case 0xC9: insn.op = Op::Leave; return;
        case 0xCC: insn.op = Op::Int3; return;
        case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF: return Fpu(insn, b);
        case 0xE0: case 0xE1: case 0xE2: case 0xE3: {
            const auto rel = static_cast<int8_t>(U8());
            static const Op lp[4] = {Op::Loopne, Op::Loope, Op::Loop, Op::Jecxz};
            insn.op = lp[b - 0xE0];
            insn.target = address + static_cast<uint32_t>(pos) + static_cast<uint32_t>(static_cast<int32_t>(rel));
            return;
        }
        case 0xE8: case 0xE9: {
            const auto rel = U32();
            insn.op = b == 0xE8 ? Op::Call : Op::Jmp;
            insn.target = address + static_cast<uint32_t>(pos) + rel;
            return;
        }
        case 0xEB: {
            const auto rel = static_cast<int8_t>(U8());
            insn.op = Op::Jmp;
            insn.target = address + static_cast<uint32_t>(pos) + static_cast<uint32_t>(static_cast<int32_t>(rel));
            return;
        }
        case 0xF4: insn.op = Op::Hlt; return;
        case 0xF5: insn.op = Op::Cmc; return;
        case 0xF6: case 0xF7: {
            auto m = ReadModRM();
            const uint8_t size = b == 0xF6 ? 1 : v;
            auto d = Rm(m, size);
            insn.opsize = size;
            switch (m.reg) {
            case 0: case 1: Set(insn, Op::Test, {d, Imm(size)}); return;
            case 2: Set(insn, Op::Not, {d}); return;
            case 3: Set(insn, Op::Neg, {d}); return;
            case 4: Set(insn, Op::Mul1, {d}); return;
            case 5: Set(insn, Op::Imul1, {d}); return;
            case 6: Set(insn, Op::Div, {d}); return;
            case 7: Set(insn, Op::Idiv, {d}); return;
            }
            return;
        }
        case 0xF8: insn.op = Op::Clc; return;
        case 0xF9: insn.op = Op::Stc; return;
        case 0xFC: insn.op = Op::Cld; return;
        case 0xFD: insn.op = Op::Std; return;
        case 0xFE: {
            auto m = ReadModRM();
            if (m.reg > 1) throw "invalid FE";
            Set(insn, m.reg ? Op::Dec : Op::Inc, {Rm(m, 1)});
            insn.opsize = 1;
            return;
        }
        case 0xFF: {
            auto m = ReadModRM();
            switch (m.reg) {
            case 0: Set(insn, Op::Inc, {Rm(m, v)}); return;
            case 1: Set(insn, Op::Dec, {Rm(m, v)}); return;
            case 2: Set(insn, Op::CallIndirect, {Rm(m, 4)}); return;
            case 4: Set(insn, Op::JmpIndirect, {Rm(m, 4)}); return;
            case 6: Set(insn, Op::Push, {Rm(m, v)}); return;
            default: throw "FF with far call or jump";
            }
        }
        default: throw "unsupported opcode";
        }
    }

    void TwoByte(Insn& insn)
    {
        const uint8_t b = U8();
        const uint8_t v = V();
        if (b >= 0x80 && b <= 0x8F) {
            const auto rel = U32();
            insn.op = Op::Jcc;
            insn.cond = b & 15;
            insn.target = address + static_cast<uint32_t>(pos) + rel;
            return;
        }
        if (b >= 0x90 && b <= 0x9F) {
            auto m = ReadModRM();
            insn.op = Op::Setcc;
            insn.cond = b & 15;
            insn.o[0] = Rm(m, 1);
            insn.nops = 1;
            insn.opsize = 1;
            return;
        }
        switch (b) {
        case 0xA0: case 0xA8: {
            Operand o;
            o.kind = Kind::Imm;
            o.size = v;
            o.imm = b == 0xA0 ? 0x3B : 0;
            Set(insn, Op::Push, {o});
            return;
        }
        case 0xA1: case 0xA9: insn.op = Op::PopDiscard; return;
        case 0xAF: { auto m = ReadModRM(); auto s = Rm(m, v); Set(insn, Op::Imul2, {Reg(m.reg, v), s}); return; }
        case 0xB6: case 0xB7: case 0xBE: case 0xBF: {
            auto m = ReadModRM();
            auto s = Rm(m, (b & 1) ? 2 : 1);
            Set(insn, b < 0xB8 ? Op::Movzx : Op::Movsx, {Reg(m.reg, v), s});
            return;
        }
        default: throw "unsupported 0F opcode";
        }
    }

    Operand FpuMem(const ModRM& m, uint8_t size)
    {
        auto o = Rm(m, 4);
        o.size = size;
        return o;
    }

    void Fpu(Insn& insn, uint8_t b)
    {
        auto m = ReadModRM();
        const uint8_t r = m.reg;
        static const Op arith[8] = {Op::Fadd, Op::Fmul, Op::Fcom, Op::Fcomp, Op::Fsub, Op::Fsubr, Op::Fdiv, Op::Fdivr};
        static const Op iarith[8] = {Op::Fiadd, Op::Fimul, Op::Invalid, Op::Invalid, Op::Fisub, Op::Fisubr, Op::Fidiv, Op::Fidivr};
        if (m.mod != 3) {
            switch (b) {
            case 0xD8: Set(insn, arith[r], {FpuMem(m, 4)}); return;
            case 0xDC: Set(insn, arith[r], {FpuMem(m, 8)}); return;
            case 0xDA: if (iarith[r] == Op::Invalid) throw "x87 DA"; Set(insn, iarith[r], {FpuMem(m, 4)}); insn.fpuInt = 4; return;
            case 0xDE: if (iarith[r] == Op::Invalid) throw "x87 DE"; Set(insn, iarith[r], {FpuMem(m, 2)}); insn.fpuInt = 2; return;
            case 0xD9:
                switch (r) {
                case 0: Set(insn, Op::Fld, {FpuMem(m, 4)}); return;
                case 2: Set(insn, Op::Fst, {FpuMem(m, 4)}); return;
                case 3: Set(insn, Op::Fstp, {FpuMem(m, 4)}); return;
                case 5: Set(insn, Op::Fldcw, {FpuMem(m, 2)}); return;
                case 7: Set(insn, Op::Fnstcw, {FpuMem(m, 2)}); return;
                default: throw "x87 D9 memory";
                }
            case 0xDB:
                switch (r) {
                case 0: Set(insn, Op::Fild, {FpuMem(m, 4)}); return;
                case 2: Set(insn, Op::Fist, {FpuMem(m, 4)}); return;
                case 3: Set(insn, Op::Fistp, {FpuMem(m, 4)}); return;
                case 5: Set(insn, Op::Fld, {FpuMem(m, 10)}); return;
                case 7: Set(insn, Op::Fstp, {FpuMem(m, 10)}); return;
                default: throw "x87 DB memory";
                }
            case 0xDD:
                switch (r) {
                case 0: Set(insn, Op::Fld, {FpuMem(m, 8)}); return;
                case 2: Set(insn, Op::Fst, {FpuMem(m, 8)}); return;
                case 3: Set(insn, Op::Fstp, {FpuMem(m, 8)}); return;
                case 7: Set(insn, Op::Fnstsw, {FpuMem(m, 2)}); return;
                default: throw "x87 DD memory";
                }
            case 0xDF:
                switch (r) {
                case 0: Set(insn, Op::Fild, {FpuMem(m, 2)}); return;
                case 2: Set(insn, Op::Fist, {FpuMem(m, 2)}); return;
                case 3: Set(insn, Op::Fistp, {FpuMem(m, 2)}); return;
                case 5: Set(insn, Op::Fild, {FpuMem(m, 8)}); return;
                case 7: Set(insn, Op::Fistp, {FpuMem(m, 8)}); return;
                default: throw "x87 DF memory";
                }
            }
            throw "x87 memory";
        }
        const uint8_t i = m.rm;
        switch (b) {
        case 0xD8: Set(insn, arith[r], {St(0), St(i)}); return;
        case 0xDC: {
            // ST(i), ST(0) forms. In Intel encoding, DC E0+i is FSUBR and DC E8+i is FSUB (and likewise for DIV).
            static const Op rev[8] = {Op::Fadd, Op::Fmul, Op::Fcom, Op::Fcomp, Op::Fsubr, Op::Fsub, Op::Fdivr, Op::Fdiv};
            Set(insn, rev[r], {St(i), St(0)});
            return;
        }
        case 0xDE: {
            static const Op pop[8] = {Op::Faddp, Op::Fmulp, Op::Invalid, Op::Fcompp, Op::Fsubrp, Op::Fsubp, Op::Fdivrp, Op::Fdivp};
            if (r == 3 && i != 1) throw "x87 DE D8";
            if (pop[r] == Op::Invalid) throw "x87 DE";
            if (r == 3) { insn.op = Op::Fcompp; return; }
            Set(insn, pop[r], {St(i), St(0)});
            return;
        }
        case 0xD9:
            if (r == 0) { Set(insn, Op::Fld, {St(i)}); return; }
            if (r == 1) { Set(insn, Op::Fxch, {St(i)}); return; }
            if (r == 2 && i == 0) { insn.op = Op::Nop; return; }
            if (r == 4) {
                if (i == 0) { insn.op = Op::Fchs; return; }
                if (i == 1) { insn.op = Op::Fabs; return; }
                if (i == 4) { insn.op = Op::Ftst; return; }
            }
            if (r == 5) {
                if (i == 0) { insn.op = Op::Fld1; return; }
                if (i == 6) { insn.op = Op::Fldz; return; }
            }
            if (r == 7) {
                if (i == 2) { insn.op = Op::Fsqrt; return; }
                if (i == 4) { insn.op = Op::Frndint; return; }
            }
            throw "x87 D9 register";
        case 0xDA:
            if (r == 5 && i == 1) { insn.op = Op::Fucompp; return; }
            throw "x87 DA register";
        case 0xDB:
            if (r == 4 && i == 2) { insn.op = Op::Fnclex; return; }
            if (r == 4 && i == 3) { insn.op = Op::Fninit; return; }
            throw "x87 DB register";
        case 0xDD:
            if (r == 0) { Set(insn, Op::Ffree, {St(i)}); return; }
            if (r == 2) { Set(insn, Op::Fst, {St(i)}); return; }
            if (r == 3) { Set(insn, Op::Fstp, {St(i)}); return; }
            if (r == 4) { Set(insn, Op::Fucom, {St(i)}); return; }
            if (r == 5) { Set(insn, Op::Fucomp, {St(i)}); return; }
            throw "x87 DD register";
        case 0xDF:
            if (r == 4 && i == 0) { insn.op = Op::Fnstsw; Operand ax = Reg(0, 2); insn.o[0] = ax; insn.nops = 1; return; }
            throw "x87 DF register";
        }
        throw "x87";
    }
};

} // namespace x86
