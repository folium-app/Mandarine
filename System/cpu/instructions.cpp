#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/system.h"
#include "avocado/cpu/instructions.h"

#else

#include "system.h"
#include "cpu/instructions.h"

#endif // TARGET_OS_IPHONE

#include <bit>
#include <cstdio>

using namespace mips;

namespace instructions
{

    // clang-format off
std::array<PrimaryInstruction, 64> OpcodeTable = {{
    {0, special},
    {1, branch},
    {2, op_j},
    {3, op_jal},
    {4, op_beq},
    {5, op_bne},
    {6, op_blez},
    {7, op_bgtz},

    {8, op_addi},
    {9, op_addiu},
    {10, op_slti},
    {11, op_sltiu},
    {12, op_andi},
    {13, op_ori},
    {14, op_xori},
    {15, op_lui},

    {16, op_cop0},
    {17, dummy},
    {18, op_cop2},
    {19, dummy},
    {20, invalid},
    {21, invalid},
    {22, invalid},
    {23, invalid},

    {24, invalid},
    {25, invalid},
    {26, invalid},
    {27, invalid},
    {28, invalid},
    {29, invalid},
    {30, invalid},
    {31, invalid},

    {32, op_lb},
    {33, op_lh},
    {34, op_lwl},
    {35, op_lw},
    {36, op_lbu},
    {37, op_lhu},
    {38, op_lwr},
    {39, invalid},

    {40, op_sb},
    {41, op_sh},
    {42, op_swl},
    {43, op_sw},
    {44, invalid},
    {45, invalid},
    {46, op_swr},
    {47, invalid},

    {48, dummy},
    {49, dummy},
    {50, op_lwc2},
    {51, dummy},
    {52, invalid},
    {53, invalid},
    {54, invalid},
    {55, invalid},

    {56, dummy},
    {57, dummy},
    {58, op_swc2},
    {59, dummy},
    {60, invalid},
    {61, invalid},
    {62, invalid},
    {63, invalid},
}};

// opcodes encoded with "function" field, when opcode == 0
std::array<PrimaryInstruction, 64> SpecialTable = {{
    {0, op_sll},
    {1, invalid},
    {2, op_srl},
    {3, op_sra},
    {4, op_sllv},
    {5, invalid},
    {6, op_srlv},
    {7, op_srav},

    {8, op_jr},
    {9, op_jalr},
    {10, invalid},
    {11, invalid},
    {12, op_syscall},
    {13, op_break},
    {14, invalid},
    {15, invalid},

    {16, op_mfhi},
    {17, op_mthi},
    {18, op_mflo},
    {19, op_mtlo},
    {20, invalid},
    {21, invalid},
    {22, invalid},
    {23, invalid},

    {24, op_mult},
    {25, op_multu},
    {26, op_div},
    {27, op_divu},
    {28, invalid},
    {29, invalid},
    {30, invalid},
    {31, invalid},

    {32, op_add},
    {33, op_addu},
    {34, op_sub},
    {35, op_subu},
    {36, op_and},
    {37, op_or},
    {38, op_xor},
    {39, op_nor},

    {40, invalid},
    {41, invalid},
    {42, op_slt},
    {43, op_sltu},
    {44, invalid},
    {45, invalid},
    {46, invalid},
    {47, invalid},

    {48, invalid},
    {49, invalid},
    {50, invalid},
    {51, invalid},
    {52, invalid},
    {53, invalid},
    {54, invalid},
    {55, invalid},

    {56, invalid},
    {57, invalid},
    {58, invalid},
    {59, invalid},
    {60, invalid},
    {61, invalid},
    {62, invalid},
    {63, invalid},
}};
    // clang-format on

    static Opcode readFaultingInstruction(CPU *cpu)
    {
        cpu->handlingException = true;
        const Opcode i(cpu->sys->readMemory32(cpu->exceptionPC));
        cpu->handlingException = false;
        return i;
    }

    void exception(CPU *cpu, COP0::CAUSE::Exception cause)
    {
        using Exception = COP0::CAUSE::Exception;

        // Hardware quirk:
        // If COP2 opcode is executed when interrupt occures
        // COP0 set EPC to the same opcode causing it to execute twice
        // HACK: Delay interrupts if current opcode is GTE command
        if (cause == Exception::interrupt)
        {
            Opcode i = readFaultingInstruction(cpu);
            if (i.op == 18)
            { // COP2 opcode
                return;
            }
        }

        cpu->cop0.cause.clearForException();
        cpu->cop0.cause.exception = cause;

        cpu->cop0.status.enterException();

        if (cause != Exception::busErrorInstruction)
        {
            Opcode i = readFaultingInstruction(cpu);
            cpu->cop0.cause.coprocessorNumber = i.op & 3;
        }

        if (cause == Exception::interrupt)
        {
            cpu->cop0.epc = cpu->PC;
        }
        else
        {
            cpu->cop0.epc = cpu->exceptionPC;
        }

        if (cpu->exceptionIsInBranchDelay)
        {
            cpu->cop0.epc -= 4;
            cpu->cop0.cause.branchDelay = true;

            if (cpu->exceptionIsBranchTaken)
            {
                cpu->cop0.cause.branchTaken = true;
            }

            cpu->cop0.tar = cpu->PC;
        }

        uint32_t handlerAddress = cpu->cop0.status.getHandlerAddress();
        if (cause == Exception::breakpoint && cpu->cop0.dcic.codeBreakpointHit)
        {
            handlerAddress -= 0x40;
        }

        cpu->setPC(handlerAddress);
    }

    void dummy(CPU *cpu, Opcode i)
    {
        UNUSED(cpu);
        UNUSED(i);
    }

    void invalid(CPU *cpu, Opcode i)
    {
        UNUSED(i);

        exception(cpu, COP0::CAUSE::Exception::reservedInstruction);
    }

    void special(CPU *cpu, Opcode i)
    {
        const auto &instruction = SpecialTable[i.fun];
        instruction.instruction(cpu, i);
    }

    // PGXP value of a constant - not tracked
    static inline pgxp::Value preciseConstant(uint32_t word) { return pgxp::PGXP::validate({}, word); }

    static inline void setShiftLeft(CPU *cpu, Opcode i, uint32_t n)
    {
        const uint32_t result = cpu->reg[i.rt] << n;
        cpu->setReg(i.rd, result, [=]
                    { return cpu->pgxp.shiftLeft(result, cpu->precise(i.rt), n); });
    }

    static inline void setShiftRight(CPU *cpu, Opcode i, uint32_t n, bool arith)
    {
        const uint32_t result = arith ? (uint32_t)((int32_t)cpu->reg[i.rt] >> n) : cpu->reg[i.rt] >> n;
        cpu->setReg(i.rd, result, [=]
                    { return cpu->pgxp.shiftRight(result, cpu->precise(i.rt), n, arith); });
    }

    // Shift Word Left Logical
    // SLL rd, rt, a
    void op_sll(CPU *cpu, Opcode i) { setShiftLeft(cpu, i, i.sh); }

    // Shift Word Right Logical
    // SRL rd, rt, a
    void op_srl(CPU *cpu, Opcode i) { setShiftRight(cpu, i, i.sh, false); }

    // Shift Word Right Arithmetic
    // SRA rd, rt, a
    void op_sra(CPU *cpu, Opcode i) { setShiftRight(cpu, i, i.sh, true); }

    // Shift Word Left Logical Variable
    // SLLV rd, rt, rs
    void op_sllv(CPU *cpu, Opcode i) { setShiftLeft(cpu, i, cpu->reg[i.rs] & 0x1f); }

    // Shift Word Right Logical Variable
    // SRLV rd, rt, a
    void op_srlv(CPU *cpu, Opcode i) { setShiftRight(cpu, i, cpu->reg[i.rs] & 0x1f, false); }

    // Shift Word Right Arithmetic Variable
    // SRAV rd, rt, rs
    void op_srav(CPU *cpu, Opcode i) { setShiftRight(cpu, i, cpu->reg[i.rs] & 0x1f, true); }

    // Jump Register
    // JR rs
    void op_jr(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs];
        cpu->inBranchDelay = true;
        if (unlikely(addr & 3))
        {
            cpu->cop0.bada = addr;
            exception(cpu, COP0::CAUSE::Exception::addressErrorLoad);
            return;
        }
        cpu->jump(addr);
    }

    // Jump Register
    // JALR
    void op_jalr(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs];
        cpu->inBranchDelay = true;
        cpu->setReg(i.rd, cpu->nextPC);
        if (unlikely(addr & 3))
        {
            cpu->cop0.bada = addr;
            exception(cpu, COP0::CAUSE::Exception::addressErrorLoad);
            return;
        }
        cpu->jump(addr);
    }

    // Syscall
    // SYSCALL
    void op_syscall(CPU *cpu, Opcode i)
    {
        UNUSED(i);
        if (cpu->sys->biosLog)
        {
            cpu->sys->handleSyscallFunction();
        }
        exception(cpu, COP0::CAUSE::Exception::syscall);
    }

    // Break
    // BREAK
    void op_break(CPU *cpu, Opcode i)
    {
        UNUSED(i);
        exception(cpu, COP0::CAUSE::Exception::breakpoint);
    }

    // Update PGXP values of HI and LO
    static NOINLINE void multiplyPrecise(CPU *cpu, Opcode i, uint64_t result, bool isSigned)
    {
        cpu->pgxp.multiply(result, cpu->precise(i.rs), cpu->precise(i.rt), isSigned);
    }

    static NOINLINE void dividePrecise(CPU *cpu, Opcode i, bool isSigned)
    {
        cpu->pgxp.divide(cpu->lo, cpu->hi, cpu->precise(i.rs), cpu->precise(i.rt), isSigned);
    }

    // Move From Hi
    // MFHI rd
    void op_mfhi(CPU *cpu, Opcode i)
    {
        cpu->setReg(i.rd, cpu->hi, [=]
                    { return pgxp::PGXP::validate(cpu->pgxp.hi, cpu->hi); });
    }

    // Move To Hi
    // MTHI rd
    void op_mthi(CPU *cpu, Opcode i)
    {
        cpu->hi = cpu->reg[i.rs];
        if (unlikely(cpu->pgxp.isActive()))
            cpu->pgxp.hi = cpu->precise(i.rs);
    }

    // Move From Lo
    // MFLO rd
    void op_mflo(CPU *cpu, Opcode i)
    {
        cpu->setReg(i.rd, cpu->lo, [=]
                    { return pgxp::PGXP::validate(cpu->pgxp.lo, cpu->lo); });
    }

    // Move To Lo
    // MTLO rd
    void op_mtlo(CPU *cpu, Opcode i)
    {
        cpu->lo = cpu->reg[i.rs];
        if (unlikely(cpu->pgxp.isActive()))
            cpu->pgxp.lo = cpu->precise(i.rs);
    }

    // Multiply
    // mult rs, rt
    void op_mult(CPU *cpu, Opcode i)
    {
        uint64_t temp = (int64_t)(int32_t)cpu->reg[i.rs] * (int64_t)(int32_t)cpu->reg[i.rt];
        cpu->lo = temp & 0xffffffff;
        cpu->hi = temp >> 32;
        if (unlikely(cpu->pgxp.isActive()))
            multiplyPrecise(cpu, i, temp, true);
    }

    // Multiply Unsigned
    // multu rs, rt
    void op_multu(CPU *cpu, Opcode i)
    {
        uint64_t temp = (uint64_t)cpu->reg[i.rs] * (uint64_t)cpu->reg[i.rt];
        cpu->lo = temp & 0xffffffff;
        cpu->hi = temp >> 32;
        if (unlikely(cpu->pgxp.isActive()))
            multiplyPrecise(cpu, i, temp, false);
    }
    // Divide
    // div rs, rt
    void op_div(CPU *cpu, Opcode i)
    {
        int32_t rs = (int32_t)cpu->reg[i.rs];
        int32_t rt = (int32_t)cpu->reg[i.rt];
        if (rt == 0)
        {
            cpu->lo = (rs < 0) ? 0x00000001 : 0xffffffff;
            cpu->hi = rs;
        }
        else if ((uint32_t)rs == 0x80000000 && (uint32_t)rt == 0xffffffff)
        {
            cpu->lo = 0x80000000;
            cpu->hi = 0x00000000;
        }
        else
        {
            cpu->lo = rs / rt;
            cpu->hi = rs % rt;
        }
        if (unlikely(cpu->pgxp.isActive()))
            dividePrecise(cpu, i, true);
    }

    // Divide Unsigned Word
    // divu rs, rt
    void op_divu(CPU *cpu, Opcode i)
    {
        uint32_t rs = cpu->reg[i.rs];
        uint32_t rt = cpu->reg[i.rt];

        if (rt == 0)
        {
            cpu->lo = 0xffffffff;
            cpu->hi = rs;
        }
        else
        {
            cpu->lo = rs / rt;
            cpu->hi = rs % rt;
        }
        if (unlikely(cpu->pgxp.isActive()))
            dividePrecise(cpu, i, false);
    }

    // add rd, rs, rt
    void op_add(CPU *cpu, Opcode i)
    {
        uint32_t a = cpu->reg[i.rs];
        uint32_t b = cpu->reg[i.rt];
        uint32_t result = a + b;

        if (unlikely(!((a ^ b) & 0x80000000) && ((result ^ a) & 0x80000000)))
        {
            exception(cpu, COP0::CAUSE::Exception::arithmeticOverflow);
            return;
        }
        cpu->setReg(i.rd, result, [=]
                    { return cpu->pgxp.add(result, cpu->precise(i.rs), cpu->precise(i.rt)); });
    }

    // Add unsigned
    // addu rd, rs, rt
    void op_addu(CPU *cpu, Opcode i)
    {
        const uint32_t result = cpu->reg[i.rs] + cpu->reg[i.rt];
        cpu->setReg(i.rd, result, [=]
                    { return cpu->pgxp.add(result, cpu->precise(i.rs), cpu->precise(i.rt)); });
    }

    // Subtract
    // sub rd, rs, rt
    void op_sub(CPU *cpu, Opcode i)
    {
        uint32_t a = cpu->reg[i.rs];
        uint32_t b = cpu->reg[i.rt];
        uint32_t result = a - b;

        if (unlikely(((a ^ b) & 0x80000000) && ((result ^ a) & 0x80000000)))
        {
            exception(cpu, COP0::CAUSE::Exception::arithmeticOverflow);
            return;
        }
        cpu->setReg(i.rd, result, [=]
                    { return cpu->pgxp.sub(result, cpu->precise(i.rs), cpu->precise(i.rt)); });
    }

    // Subtract unsigned
    // subu rd, rs, rt
    void op_subu(CPU *cpu, Opcode i)
    {
        const uint32_t result = cpu->reg[i.rs] - cpu->reg[i.rt];
        cpu->setReg(i.rd, result, [=]
                    { return cpu->pgxp.sub(result, cpu->precise(i.rs), cpu->precise(i.rt)); });
    }

    // And
    // and rd, rs, rt
    void op_and(CPU *cpu, Opcode i)
    {
        const uint32_t result = cpu->reg[i.rs] & cpu->reg[i.rt];
        cpu->setReg(i.rd, result, [=]
                    { return pgxp::PGXP::bitAnd(result, cpu->precise(i.rs), cpu->precise(i.rt)); });
    }

    // Or
    // OR rd, rs, rt
    void op_or(CPU *cpu, Opcode i)
    {
        const uint32_t result = cpu->reg[i.rs] | cpu->reg[i.rt];
        cpu->setReg(i.rd, result, [=]
                    { return pgxp::PGXP::bitOr(result, cpu->precise(i.rs), cpu->precise(i.rt)); });
    }

    // Xor
    // XOR rd, rs, rt
    void op_xor(CPU *cpu, Opcode i)
    {
        const uint32_t result = cpu->reg[i.rs] ^ cpu->reg[i.rt];
        cpu->setReg(i.rd, result, [=]
                    { return pgxp::PGXP::bitOr(result, cpu->precise(i.rs), cpu->precise(i.rt)); });
    }

    // Nor
    // NOR rd, rs, rt
    void op_nor(CPU *cpu, Opcode i) { cpu->setReg(i.rd, ~(cpu->reg[i.rs] | cpu->reg[i.rt])); }

    // Set On Less Than Signed
    // SLT rd, rs, rt
    void op_slt(CPU *cpu, Opcode i)
    {
        if ((int32_t)cpu->reg[i.rs] < (int32_t)cpu->reg[i.rt])
            cpu->setReg(i.rd, 1);
        else
            cpu->setReg(i.rd, 0);
    }

    // Set On Less Than Unsigned
    // SLTU rd, rs, rt
    void op_sltu(CPU *cpu, Opcode i)
    {
        if (cpu->reg[i.rs] < cpu->reg[i.rt])
            cpu->setReg(i.rd, 1);
        else
            cpu->setReg(i.rd, 0);
    }

    /**
     *  These 4 branch instructions are encoded in weird way.
     *  Bit0 decides if register comparison should be
     *  0: less then zero
     *  1: greater than or equal to zero
     *
     *  When bits4:1 are equal to 0x10 (and only then!) then return address is saved.
     */
    void branch(CPU *cpu, Opcode i)
    {
        bool greaterAndEqual = i.rt & 0x01;
        bool link = (i.rt & 0x1e) == 0x10;
        bool condition;

        if (!greaterAndEqual)
        {
            // Branch On Less Than Zero (And Link)
            // BLTZ rs, offset / BLTZAL rs, offset
            condition = (int32_t)cpu->reg[i.rs] < 0;
        }
        else
        {
            // Branch On Greater Than Or Equal To Zero (And Link)
            // BGEZ rs, offset / BGEZAL rs, offset
            condition = (int32_t)cpu->reg[i.rs] >= 0;
        }

        if (link)
            cpu->setReg(31, cpu->nextPC);

        cpu->inBranchDelay = true;
        if (condition)
        {
            cpu->jump((int32_t)(cpu->PC) + (i.offset * 4));
        }
    }

    // Jump
    // J target
    void op_j(CPU *cpu, Opcode i)
    {
        cpu->inBranchDelay = true;
        cpu->jump((cpu->nextPC & 0xf0000000) | (i.target * 4));
    }

    // Jump And Link
    // JAL target
    void op_jal(CPU *cpu, Opcode i)
    {
        cpu->inBranchDelay = true;
        cpu->setReg(31, cpu->nextPC);
        cpu->jump((cpu->nextPC & 0xf0000000) | (i.target * 4));
    }

    // Branch On Equal
    // BEQ rs, rt, offset
    void op_beq(CPU *cpu, Opcode i)
    {
        cpu->inBranchDelay = true;
        if (cpu->reg[i.rt] == cpu->reg[i.rs])
        {
            cpu->jump((int32_t)(cpu->PC) + (i.offset * 4));
        }
    }

    // Branch On Greater Than Zero
    // BGTZ rs, offset
    void op_bgtz(CPU *cpu, Opcode i)
    {
        cpu->inBranchDelay = true;
        if ((int32_t)cpu->reg[i.rs] > 0)
        {
            cpu->jump((int32_t)(cpu->PC) + (i.offset * 4));
        }
    }

    // Branch On Less Than Or Equal To Zero
    // BLEZ rs, offset
    void op_blez(CPU *cpu, Opcode i)
    {
        cpu->inBranchDelay = true;
        if ((int32_t)cpu->reg[i.rs] <= 0)
        {
            cpu->jump((int32_t)(cpu->PC) + (i.offset * 4));
        }
    }

    // Branch On Not Equal
    // BNE rs, offset
    void op_bne(CPU *cpu, Opcode i)
    {
        cpu->inBranchDelay = true;
        if (cpu->reg[i.rt] != cpu->reg[i.rs])
        {
            cpu->jump((int32_t)(cpu->PC) + (i.offset * 4));
        }
    }

    // Add Immediate Word
    // ADDI rt, rs, imm
    void op_addi(CPU *cpu, Opcode i)
    {
        uint32_t a = cpu->reg[i.rs];
        uint32_t b = i.offset;
        uint32_t result = a + b;

        if (unlikely(!((a ^ b) & 0x80000000) && ((result ^ a) & 0x80000000)))
        {
            exception(cpu, COP0::CAUSE::Exception::arithmeticOverflow);
            return;
        }
        cpu->setReg(i.rt, result, [=]
                    { return cpu->pgxp.add(result, cpu->precise(i.rs), preciseConstant(b)); });
    }

    // Add Immediate Unsigned Word
    // ADDIU rt, rs, imm
    void op_addiu(CPU *cpu, Opcode i)
    {
        const uint32_t result = cpu->reg[i.rs] + i.offset;
        cpu->setReg(i.rt, result, [=]
                    { return cpu->pgxp.add(result, cpu->precise(i.rs), preciseConstant((int32_t)i.offset)); });
    }

    // Set On Less Than Immediate
    // SLTI rd, rs, rt
    void op_slti(CPU *cpu, Opcode i)
    {
        if ((int32_t)cpu->reg[i.rs] < (int32_t)i.offset)
            cpu->setReg(i.rt, 1);
        else
            cpu->setReg(i.rt, 0);
    }

    // Set On Less Than Immediate Unsigned
    // SLTIU rd, rs, rt
    void op_sltiu(CPU *cpu, Opcode i)
    {
        if (cpu->reg[i.rs] < (uint32_t)i.offset)
            cpu->setReg(i.rt, 1);
        else
            cpu->setReg(i.rt, 0);
    }

    // And Immediate
    // ANDI rt, rs, imm
    void op_andi(CPU *cpu, Opcode i)
    {
        const uint32_t result = cpu->reg[i.rs] & i.imm;
        cpu->setReg(i.rt, result, [=]
                    { return pgxp::PGXP::bitAnd(result, cpu->precise(i.rs), preciseConstant(i.imm)); });
    }

    // Or Immediete
    // ORI rt, rs, imm
    void op_ori(CPU *cpu, Opcode i)
    {
        const uint32_t result = cpu->reg[i.rs] | i.imm;
        cpu->setReg(i.rt, result, [=]
                    { return pgxp::PGXP::bitOr(result, cpu->precise(i.rs), preciseConstant(i.imm)); });
    }

    // Xor Immediate
    // XORI rt, rs, imm
    void op_xori(CPU *cpu, Opcode i)
    {
        const uint32_t result = cpu->reg[i.rs] ^ i.imm;
        cpu->setReg(i.rt, result, [=]
                    { return pgxp::PGXP::bitOr(result, cpu->precise(i.rs), preciseConstant(i.imm)); });
    }

    // Load Upper Immediate
    // LUI rt, imm
    void op_lui(CPU *cpu, Opcode i) { cpu->setReg(i.rt, i.imm << 16); }

    // Coprocessor zero
    void op_cop0(CPU *cpu, Opcode i)
    {
        switch (i.rs)
        {
        case 0:
        {
            // Move from co-processor zero (to cpu reg)
            // MFC0 rt, cop0.rd
            auto [val, throwException] = cpu->cop0.read(i.rd);
            if (throwException)
            {
                exception(cpu, COP0::CAUSE::Exception::reservedInstruction);
                return;
            }
            cpu->loadDelaySlot(i.rt, val);
            break;
        }

        case 4:
            // Move to co-processor zero (from cpu reg)
            // MTC0 rt, cop0.rd
            cpu->cop0.write(i.rd, cpu->reg[i.rt]);
            cpu->updateBreakpointsFlag();
            break;

        case 16:
            // Restore from exception
            // RFE
            cpu->cop0.returnFromException();
            break;

        default:
            exception(cpu, COP0::CAUSE::Exception::reservedInstruction);
            break;
        }
    }

    // Coprocessor two
    void op_cop2(CPU *cpu, Opcode i)
    {
        gte::Command command(i.opcode);
        if (i.opcode & (1 << 25))
        {
            cpu->gte.command(command);
            return;
        }

        if (i.rs == 0x00)
        {
            // Move data from co-processor two
            // MFC2 rt, cop2.<nn>
            const uint32_t data = cpu->gte.read(i.rd);
            cpu->loadDelaySlot(i.rt, data, [=]
                               { return cpu->pgxp.readGte(i.rd, data); });
        }
        else if (i.rs == 0x02)
        {
            // Move control from co-processor two
            // CFC2 rt, cop2.<nn + 32>
            cpu->loadDelaySlot(i.rt, cpu->gte.read(i.rd + 32));
        }
        else if (i.rs == 0x04)
        {
            // Move data to co-processor two
            // MTC2 rt, cop2.<nn>
            cpu->gte.write(i.rd, cpu->reg[i.rt]);
            if (unlikely(cpu->pgxp.isActive()))
                cpu->pgxp.writeGte(i.rd, cpu->reg[i.rt], cpu->precise(i.rt));
        }
        else if (i.rs == 0x06)
        {
            // Move control to co-processor two
            // CTC2 rt, cop2.<nn + 32>
            cpu->gte.write(i.rd + 32, cpu->reg[i.rt]);
        }
        else
        {
            invalid(cpu, i);
        }
    }

    static inline void loadWord(CPU *cpu, uint32_t r, uint32_t addr, uint32_t data)
    {
        cpu->loadDelaySlot(r, data, [=]
                           { return cpu->pgxp.load(addr, data); });
    }

    static inline void loadHalfword(CPU *cpu, uint32_t r, uint32_t addr, uint32_t data)
    {
        cpu->loadDelaySlot(r, data, [=]
                           { return cpu->pgxp.isMemoryTracked(addr) ? cpu->pgxp.loadHalf(addr, cpu->sys->readMemory32(addr & 0xfffffffc))
                                                                    : pgxp::Value(); });
    }

    // Functions below are used only if PGXP is active
    static NOINLINE void storeWord(CPU *cpu, uint32_t addr, uint32_t data, const pgxp::Value &value)
    {
        // PGXP goes first, as this might be a write to the GPU
        if (likely(!cpu->cop0.status.isolateCache))
            cpu->pgxp.store(addr, data, value);
        cpu->sys->writeMemory32(addr, data);
    }

    static NOINLINE void storeRegister(CPU *cpu, uint32_t addr, uint32_t r) { storeWord(cpu, addr, cpu->reg[r], cpu->precise(r)); }

    static NOINLINE void storeGteRegister(CPU *cpu, uint32_t addr, uint32_t n, uint32_t data)
    {
        storeWord(cpu, addr, data, cpu->pgxp.readGte(n, data));
    }

    static NOINLINE void loadGteRegister(CPU *cpu, uint32_t addr, uint32_t n, uint32_t data)
    {
        cpu->pgxp.writeGte(n, data, cpu->pgxp.load(addr, data));
    }

    static NOINLINE void storeHalfword(CPU *cpu, uint32_t addr, uint32_t r)
    {
        if (cpu->cop0.status.isolateCache || !cpu->pgxp.isMemoryTracked(addr))
        {
            cpu->sys->writeMemory16(addr, cpu->reg[r]);
            return;
        }
        const uint32_t oldWord = cpu->sys->readMemory32(addr & 0xfffffffc);
        cpu->sys->writeMemory16(addr, cpu->reg[r]);
        cpu->pgxp.storeHalf(addr, oldWord, cpu->sys->readMemory32(addr & 0xfffffffc), cpu->precise(r));
    }

    // Load Byte
    // LB rt, offset(base)
    void op_lb(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        cpu->loadDelaySlot(i.rt, ((int32_t)(cpu->sys->readMemory8(addr) << 24)) >> 24);
    }

    // Load Halfword
    // LH rt, offset(base)
    void op_lh(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        if (unlikely(addr & 1))
        {
            cpu->cop0.bada = addr;
            exception(cpu, COP0::CAUSE::Exception::addressErrorLoad);
            return;
        }
        loadHalfword(cpu, i.rt, addr, (int32_t)(int16_t)cpu->sys->readMemory16(addr));
    }

    // Load Word Left
    // LWL rt, offset(base)
    void op_lwl(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        uint32_t mem = cpu->sys->readMemory32(addr & 0xfffffffc);

        uint32_t reg;
        if (cpu->slots[0].reg == i.rt)
        {
            reg = cpu->slots[0].data;
        }
        else
        {
            reg = cpu->reg[i.rt];
        }

        uint32_t result = 0;
        switch (addr % 4)
        {
        case 0:
            result = (reg & 0x00ffffff) | (mem << 24);
            break;
        case 1:
            result = (reg & 0x0000ffff) | (mem << 16);
            break;
        case 2:
            result = (reg & 0x000000ff) | (mem << 8);
            break;
        case 3:
            // Whole word is loaded, no need to merge anything
            loadWord(cpu, i.rt, addr & 0xfffffffc, mem);
            return;
        }
        cpu->loadDelaySlot(i.rt, result);
    }

    // Load Word
    // LW rt, offset(base)
    void op_lw(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        if (unlikely(addr & 3))
        {
            cpu->cop0.bada = addr;
            exception(cpu, COP0::CAUSE::Exception::addressErrorLoad);
            return;
        }
        loadWord(cpu, i.rt, addr, cpu->sys->readMemory32(addr));
    }

    // Load Byte Unsigned
    // LBU rt, offset(base)
    void op_lbu(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        cpu->loadDelaySlot(i.rt, cpu->sys->readMemory8(addr));
    }

    // Load Halfword Unsigned
    // LHU rt, offset(base)
    void op_lhu(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        if (unlikely(addr & 1))
        {
            cpu->cop0.bada = addr;
            exception(cpu, COP0::CAUSE::Exception::addressErrorLoad);
            return;
        }
        loadHalfword(cpu, i.rt, addr, cpu->sys->readMemory16(addr));
    }

    // Load Word Right
    // LWR rt, offset(base)
    void op_lwr(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;

        uint32_t mem = cpu->sys->readMemory32(addr & 0xfffffffc);

        uint32_t reg;
        if (cpu->slots[0].reg == i.rt)
        {
            reg = cpu->slots[0].data;
        }
        else
        {
            reg = cpu->reg[i.rt];
        }

        uint32_t result = 0;
        switch (addr % 4)
        {
        case 0:
            // Whole word is loaded, no need to merge anything
            loadWord(cpu, i.rt, addr, mem);
            return;
        case 1:
            result = (reg & 0xff000000) | (mem >> 8);
            break;
        case 2:
            result = (reg & 0xffff0000) | (mem >> 16);
            break;
        case 3:
            result = (reg & 0xffffff00) | (mem >> 24);
            break;
        }
        cpu->loadDelaySlot(i.rt, result);
    }

    // Store Byte
    // SB rt, offset(base)
    void op_sb(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        cpu->sys->writeMemory8(addr, cpu->reg[i.rt]);
    }

    // Store Halfword
    // SH rt, offset(base)
    void op_sh(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        if (unlikely(addr & 1))
        {
            cpu->cop0.bada = addr;
            exception(cpu, COP0::CAUSE::Exception::addressErrorStore);
            return;
        }
        if (unlikely(cpu->pgxp.isActive()))
        {
            storeHalfword(cpu, addr, i.rt);
            return;
        }
        cpu->sys->writeMemory16(addr, cpu->reg[i.rt]);
    }

    // Store Word Left
    // SWL rt, offset(base)
    void op_swl(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        uint32_t mem = cpu->sys->readMemory32(addr & 0xfffffffc);
        uint32_t reg = cpu->reg[i.rt];

        uint32_t result = 0;
        switch (addr % 4)
        {
        case 0:
            result = (mem & 0xffffff00) | (reg >> 24);
            break;
        case 1:
            result = (mem & 0xffff0000) | (reg >> 16);
            break;
        case 2:
            result = (mem & 0xff000000) | (reg >> 8);
            break;
        case 3:
            result = (mem & 0x00000000) | (reg);
            if (unlikely(cpu->pgxp.isActive()))
            {
                storeRegister(cpu, addr & 0xfffffffc, i.rt);
                return;
            }
            break;
        }
        cpu->sys->writeMemory32(addr & 0xfffffffc, result);
    }

    // Store Word
    // SW rt, offset(base)
    void op_sw(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        if (unlikely(addr & 3))
        {
            cpu->cop0.bada = addr;
            exception(cpu, COP0::CAUSE::Exception::addressErrorStore);
            return;
        }
        if (unlikely(cpu->pgxp.isActive()))
        {
            storeRegister(cpu, addr, i.rt);
            return;
        }
        cpu->sys->writeMemory32(addr, cpu->reg[i.rt]);
    }

    // Store Word Right
    // SWR rt, offset(base)
    void op_swr(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        uint32_t mem = cpu->sys->readMemory32(addr & 0xfffffffc);
        uint32_t reg = cpu->reg[i.rt];

        uint32_t result = 0;
        switch (addr % 4)
        {
        case 0:
            result = (reg) | (mem & 0x00000000);
            if (unlikely(cpu->pgxp.isActive()))
            {
                storeRegister(cpu, addr, i.rt);
                return;
            }
            break;
        case 1:
            result = (reg << 8) | (mem & 0x000000ff);
            break;
        case 2:
            result = (reg << 16) | (mem & 0x0000ffff);
            break;
        case 3:
            result = (reg << 24) | (mem & 0x00ffffff);
            break;
        }
        cpu->sys->writeMemory32(addr & 0xfffffffc, result);
    }

    // Load to coprocessor 2
    // LWC2 ??? ???
    void op_lwc2(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;

        assert(i.rt < 64);
        auto data = cpu->sys->readMemory32(addr);
        cpu->gte.write(i.rt, data);
        if (unlikely(cpu->pgxp.isActive()))
            loadGteRegister(cpu, addr, i.rt, data);
    }

    // Store from coprocessor 2
    // SWC2 ??? ???
    void op_swc2(CPU *cpu, Opcode i)
    {
        uint32_t addr = cpu->reg[i.rs] + i.offset;
        assert(i.rt < 64);
        auto gteRead = cpu->gte.read(i.rt);
        if (unlikely(cpu->pgxp.isActive()))
        {
            storeGteRegister(cpu, addr, i.rt, gteRead);
            return;
        }
        cpu->sys->writeMemory32(addr, gteRead);
    }
}; // namespace instructions
