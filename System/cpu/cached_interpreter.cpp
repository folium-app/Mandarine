#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/config.h"
#include "avocado/system.h"
#include "avocado/cpu/code_cache.h"
#include "avocado/cpu/cpu.h"
#include "avocado/cpu/instructions.h"
#include "avocado/utils/event.h"

#else

#include "config.h"
#include "system.h"
#include "cpu/code_cache.h"
#include "cpu/cpu.h"
#include "cpu/instructions.h"
#include "utils/event.h"

#endif // TARGET_OS_IPHONE

#include <algorithm>

namespace mips
{
    namespace
    {
        uint8_t getFlags(Opcode i)
        {
            using Flags = CodeCache::Flags;
            const uint32_t MEMORY = Flags::Complex | Flags::Check;

            switch (i.op)
            {
            case 0: // SPECIAL
                switch (i.fun)
                {
                case 0: case 2: case 3: case 4: case 6: case 7: // Shifts
                case 16: case 17: case 18: case 19:             // HI, LO
                case 24: case 25: case 26: case 27:             // Multiply, divide
                case 33: case 35: case 36: case 37: case 38: case 39:
                case 42: case 43:
                    return 0;
                case 8: case 9: // JR, JALR
                    return Flags::Complex | Flags::Branch;
                default: // ADD and SUB might overflow, SYSCALL, BREAK and invalid ones always throw
                    return Flags::Complex;
                }
            case 1: case 2: case 3: case 4: case 5: case 6: case 7:
                return Flags::Complex | Flags::Branch;
            case 9: case 10: case 11: case 12: case 13: case 14: case 15:
                return 0;
            case 16: // COP0
                return MEMORY | Flags::Load;
            case 18: // COP2
                if (i.opcode & (1 << 25)) // GTE command
                    return 0;
                if (i.rs == 0 || i.rs == 2) // MFC2, CFC2
                    return Flags::Load;
                if (i.rs == 4 || i.rs == 6) // MTC2, CTC2
                    return 0;
                return Flags::Complex;
            case 32: case 33: case 34: case 35: case 36: case 37: case 38:
                return MEMORY | Flags::Load;
            case 40: case 41: case 42: case 43: case 46: case 50: case 58:
                return MEMORY;
            case 17: case 19: case 48: case 49: case 51: case 56: case 57: case 59: // Ignored COP1 and COP3
                return 0;
            default: // ADDI and invalid ones
                return Flags::Complex;
            }
        }

        CodeCache::Kind getKind(Opcode i)
        {
            using Kind = CodeCache::Kind;
            // Writes to r0 are ignored and these instructions have no other side effects
            auto writes = [](uint32_t r, Kind kind)
            { return r == 0 ? Kind::Nop : kind; };

            switch (i.op)
            {
            case 0:
                switch (i.fun)
                {
                case 0: return writes(i.rd, Kind::Sll);
                case 2: return writes(i.rd, Kind::Srl);
                case 3: return writes(i.rd, Kind::Sra);
                case 4: return writes(i.rd, Kind::Sllv);
                case 6: return writes(i.rd, Kind::Srlv);
                case 7: return writes(i.rd, Kind::Srav);
                case 8: return Kind::Jr;
                case 9: return Kind::Jalr;
                case 16: return writes(i.rd, Kind::Mfhi);
                case 18: return writes(i.rd, Kind::Mflo);
                case 24: return Kind::Mult;
                case 25: return Kind::Multu;
                case 33: return writes(i.rd, Kind::Addu);
                case 35: return writes(i.rd, Kind::Subu);
                case 36: return writes(i.rd, Kind::And);
                case 37: return writes(i.rd, Kind::Or);
                case 38: return writes(i.rd, Kind::Xor);
                case 39: return writes(i.rd, Kind::Nor);
                case 42: return writes(i.rd, Kind::Slt);
                case 43: return writes(i.rd, Kind::Sltu);
                default: return Kind::Generic;
                }
            case 1: return Kind::Bcond;
            case 2: return Kind::J;
            case 3: return Kind::Jal;
            case 4: return Kind::Beq;
            case 5: return Kind::Bne;
            case 6: return Kind::Blez;
            case 7: return Kind::Bgtz;
            case 9: return writes(i.rt, Kind::Addiu);
            case 10: return writes(i.rt, Kind::Slti);
            case 11: return writes(i.rt, Kind::Sltiu);
            case 12: return writes(i.rt, Kind::Andi);
            case 13: return writes(i.rt, Kind::Ori);
            case 14: return writes(i.rt, Kind::Xori);
            case 15: return writes(i.rt, Kind::Lui);
            // Loads to r0 might be used to access IO, leave them to the generic code
            case 32: return i.rt == 0 ? Kind::Generic : Kind::Lb;
            case 33: return i.rt == 0 ? Kind::Generic : Kind::Lh;
            case 35: return i.rt == 0 ? Kind::Generic : Kind::Lw;
            case 36: return i.rt == 0 ? Kind::Generic : Kind::Lbu;
            case 37: return i.rt == 0 ? Kind::Generic : Kind::Lhu;
            case 40: return Kind::Sb;
            case 41: return Kind::Sh;
            case 43: return Kind::Sw;
            default: return Kind::Generic;
            }
        }
    } // namespace

    CodeCache::CodeCache(System *sys) : sys(sys)
    {
        busToken = bus.listen<Event::Config::Cpu>([&](auto)
                                                  { reload(); });
        reload();
    }

    CodeCache::~CodeCache() { bus.unlistenAll(busToken); }

    void CodeCache::reload()
    {
        const bool enabled = config.options.system.cachedInterpreter;
        if (enabled == active)
            return;
        active = enabled;

        // Regular interpreter doesn't know about writes that happened in the meantime
        if (!active)
            clearInstructionCache();
        flush();
    }

    void CodeCache::flush()
    {
        const size_t ramEntries = active ? sys->ram.size() / 4 : 0;
        if (ram.size() != ramEntries)
        {
            ram = std::vector<Entry>(ramEntries);
        }
        else
        {
            for (size_t page = 0; page < usedPages.size(); page++)
            {
                if (!usedPages[page])
                    continue;
                const size_t entries = (1 << PAGE_BITS) / 4;
                std::fill_n(ram.begin() + page * entries, entries, Entry());
            }
        }
        usedPages.fill(0);
        bios = std::vector<Entry>(active ? sys->bios.size() / 4 : 0);
    }

    void CodeCache::onStateLoaded()
    {
        if (!active)
            return;
        clearInstructionCache();
        flush();
    }

    void CodeCache::clearInstructionCache()
    {
        if (!sys->cpu) // Still in the constructor
            return;
        for (auto &line : sys->cpu->icache)
            line = {0, 0};
    }

    CodeCache::Entry *CodeCache::find(uint32_t address, int &available)
    {
        if (unlikely(address & 3))
            return nullptr;

        const uint32_t addr = address & 0x1fffffff;
        if (likely(addr < System::RAM_SIZE_8MB))
        {
            const size_t index = (addr / 4) & (ram.size() - 1);
            available = static_cast<int>(ram.size() - index);
            return &ram[index];
        }
        if (addr >= System::BIOS_BASE && addr < System::BIOS_BASE + System::BIOS_SIZE)
        {
            const size_t index = (addr - System::BIOS_BASE) / 4;
            available = static_cast<int>(bios.size() - index);
            return &bios[index];
        }
        return nullptr;
    }

    void CodeCache::decode(Entry &entry, uint32_t address)
    {
        const Opcode i(sys->readMemory32(address));

        entry.opcode = i;
        entry.flags = getFlags(i);
        entry.kind = getKind(i);
        if (i.opcode == 0) // NOP
            entry.instruction = instructions::dummy;
        else if (i.op == 0)
            entry.instruction = instructions::SpecialTable[i.fun].instruction;
        else
            entry.instruction = instructions::OpcodeTable[i.op].instruction;

        const uint32_t addr = address & 0x1fffffff;
#ifdef ENABLE_BIOS_HOOKS
        if (addr == 0xa0 || addr == 0xb0 || addr == 0xc0)
        {
            entry.flags |= Flags::Step;
            entry.kind = Kind::Generic;
        }
#endif
        if (addr < System::RAM_SIZE_8MB)
            usedPages[(addr & (sys->ram.size() - 1)) >> PAGE_BITS] = 1;
    }

    // Single instruction in any CPU state. Does exactly the same things as the loop in executeInstructions
    bool CPU::stepCached()
    {
#ifdef ENABLE_BIOS_HOOKS
        const uint32_t maskedPc = PC & 0x1fff'ffff;
        if (maskedPc == 0xa0 || maskedPc == 0xb0 || maskedPc == 0xc0)
            sys->handleBiosFunction();
#endif

        saveStateForException();
        checkForInterrupts();
        if (unlikely(breakpointsEnabled))
        {
            handleHardwareBreakpoints();
            if (handleSoftwareBreakpoints())
                return false;
        }

        int available;
        if (auto *entry = codeCache.find(PC, available))
        {
            if (entry->kind == CodeCache::Kind::Undecoded)
                codeCache.decode(*entry, PC);
            const auto current = *entry;
            setPC(nextPC);
            current.instruction(this, current.opcode);
        }
        else
        {
            const auto opcode = Opcode(sys->readMemory32(PC));
            setPC(nextPC);
            instructions::OpcodeTable[opcode.op].instruction(this, opcode);
        }
        moveLoadDelaySlots();

        sys->cycles++;
        return true;
    }

    /**
     * Runs as many instructions as possible without checking for interrupts and breakpoints - stops only after instructions
     * that might have changed them and when something unusual happens.
     * State that can be observed only by some of the instructions (PC, cycles...) is updated just for them and at the end.
     *
     * Must not be called in the branch delay slot, with an interrupt pending or breakpoints enabled.
     * usePgxp - PGXP needs to see every instruction, use original implementations of them instead of the inlined ones
     * Returns number of executed instructions, might be 0.
     */
    template <bool usePgxp>
    int CPU::runCached(int count)
    {
        using Kind = CodeCache::Kind;
        using Flags = CodeCache::Flags;

        const uint64_t startCycles = sys->cycles;
        uint8_t *const ram = sys->ram.data();
        const uint32_t ramMask = static_cast<uint32_t>(sys->ram.size() - 1);

        uint32_t pc = PC;
        int executed = 0;

        // Entries are contiguous only up to the end of the memory region
        int available;
        auto *entry = codeCache.find(pc, available);
        if (unlikely(!entry))
            return 0;
        int limit = std::min(count, available);

        // slots[0] might have a value that has to be written to the register after the next instruction.
        // slots[1] is always empty in between instructions
        bool loadPending = true;

        // Set in the branch delay slot
        bool delaySlot = false;
        bool taken = false;
        uint32_t target = 0;

        // Exception state set by the last delay slot is up to date, if nothing was executed since then
        int exceptionStateValidAt = 0;

        auto commitLoad = [&](uint32_t overwritten)
        {
            if (loadPending)
            {
                if (slots[0].reg != overwritten)
                    reg[slots[0].reg] = slots[0].data;
                slots[0].reg = DUMMY_REG;
                loadPending = false;
            }
        };
        // r can't be 0
        auto write = [&](uint32_t r, uint32_t value)
        {
            commitLoad(r);
            reg[r] = value;
        };
        auto load = [&](uint32_t r, uint32_t value)
        {
            commitLoad(r);
            slots[0] = {r, value};
            loadPending = true;
        };
        auto branch = [&](uint32_t address, bool condition)
        {
            delaySlot = true;
            taken = condition;
            target = condition ? address : pc + 8;
        };
        auto branchRelative = [&](Opcode i, bool condition)
        { branch(pc + 4 + i.offset * 4, condition); };

        // Host pointer for the RAM and scratchpad
        auto readable = [&](uint32_t address) -> uint8_t *
        {
            const uint32_t addr = address & 0x1fffffff;
            if (likely(addr < System::RAM_SIZE_8MB))
                return ram + (addr & ramMask);
            if (addr - System::SCRATCHPAD_BASE < static_cast<uint32_t>(System::SCRATCHPAD_SIZE))
                return sys->scratchpad.data() + (addr - System::SCRATCHPAD_BASE);
            return nullptr;
        };
        auto writable = [&](uint32_t address) -> uint8_t *
        {
            if (unlikely(cop0.status.isolateCache))
                return nullptr;
            const uint32_t addr = address & 0x1fffffff;
            if (likely(addr < System::RAM_SIZE_8MB))
            {
                codeCache.invalidate(addr & ramMask);
                return ram + (addr & ramMask);
            }
            if (addr - System::SCRATCHPAD_BASE < static_cast<uint32_t>(System::SCRATCHPAD_SIZE))
                return sys->scratchpad.data() + (addr - System::SCRATCHPAD_BASE);
            return nullptr;
        };

        while (executed < limit)
        {
            const Opcode i = entry->opcode;
            const Kind kind = entry->kind;

            // Branch in the delay slot of another branch
            if (unlikely(delaySlot && kind >= Kind::Jr))
                break;

            if (usePgxp && kind >= Kind::Nop && kind < Kind::Jr)
                goto generic;

            switch (kind)
            {
            case Kind::Undecoded:
                codeCache.decode(*entry, pc);
                continue;

            case Kind::Nop: commitLoad(DUMMY_REG); break;

            case Kind::Sll: write(i.rd, reg[i.rt] << i.sh); break;
            case Kind::Srl: write(i.rd, reg[i.rt] >> i.sh); break;
            case Kind::Sra: write(i.rd, (int32_t)reg[i.rt] >> i.sh); break;
            case Kind::Sllv: write(i.rd, reg[i.rt] << (reg[i.rs] & 0x1f)); break;
            case Kind::Srlv: write(i.rd, reg[i.rt] >> (reg[i.rs] & 0x1f)); break;
            case Kind::Srav: write(i.rd, (int32_t)reg[i.rt] >> (reg[i.rs] & 0x1f)); break;

            case Kind::Addu: write(i.rd, reg[i.rs] + reg[i.rt]); break;
            case Kind::Subu: write(i.rd, reg[i.rs] - reg[i.rt]); break;
            case Kind::And: write(i.rd, reg[i.rs] & reg[i.rt]); break;
            case Kind::Or: write(i.rd, reg[i.rs] | reg[i.rt]); break;
            case Kind::Xor: write(i.rd, reg[i.rs] ^ reg[i.rt]); break;
            case Kind::Nor: write(i.rd, ~(reg[i.rs] | reg[i.rt])); break;
            case Kind::Slt: write(i.rd, (int32_t)reg[i.rs] < (int32_t)reg[i.rt]); break;
            case Kind::Sltu: write(i.rd, reg[i.rs] < reg[i.rt]); break;

            case Kind::Addiu: write(i.rt, reg[i.rs] + i.offset); break;
            case Kind::Slti: write(i.rt, (int32_t)reg[i.rs] < (int32_t)i.offset); break;
            case Kind::Sltiu: write(i.rt, reg[i.rs] < (uint32_t)i.offset); break;
            case Kind::Andi: write(i.rt, reg[i.rs] & i.imm); break;
            case Kind::Ori: write(i.rt, reg[i.rs] | i.imm); break;
            case Kind::Xori: write(i.rt, reg[i.rs] ^ i.imm); break;
            case Kind::Lui: write(i.rt, (uint32_t)i.imm << 16); break;

            case Kind::Mfhi: write(i.rd, hi); break;
            case Kind::Mflo: write(i.rd, lo); break;
            case Kind::Mult:
            {
                const uint64_t result = (int64_t)(int32_t)reg[i.rs] * (int64_t)(int32_t)reg[i.rt];
                lo = static_cast<uint32_t>(result);
                hi = static_cast<uint32_t>(result >> 32);
                commitLoad(DUMMY_REG);
                break;
            }
            case Kind::Multu:
            {
                const uint64_t result = (uint64_t)reg[i.rs] * (uint64_t)reg[i.rt];
                lo = static_cast<uint32_t>(result);
                hi = static_cast<uint32_t>(result >> 32);
                commitLoad(DUMMY_REG);
                break;
            }

            // IO, unaligned addresses and everything else that isn't a plain memory is handled by the original implementation
            case Kind::Lb:
            case Kind::Lbu:
            {
                const uint8_t *memory = readable(reg[i.rs] + i.offset);
                if (unlikely(!memory))
                    goto generic;
                load(i.rt, kind == Kind::Lb ? (uint32_t)(int32_t)(int8_t)*memory : *memory);
                break;
            }
            case Kind::Lh:
            case Kind::Lhu:
            {
                const uint32_t address = reg[i.rs] + i.offset;
                const uint8_t *memory = readable(address);
                if (unlikely(!memory || (address & 1)))
                    goto generic;
                const uint16_t value = *reinterpret_cast<const uint16_t *>(memory);
                load(i.rt, kind == Kind::Lh ? (uint32_t)(int32_t)(int16_t)value : value);
                break;
            }
            case Kind::Lw:
            {
                const uint32_t address = reg[i.rs] + i.offset;
                const uint8_t *memory = readable(address);
                if (unlikely(!memory || (address & 3)))
                    goto generic;
                load(i.rt, *reinterpret_cast<const uint32_t *>(memory));
                break;
            }
            case Kind::Sb:
            {
                uint8_t *memory = writable(reg[i.rs] + i.offset);
                if (unlikely(!memory))
                    goto generic;
                *memory = static_cast<uint8_t>(reg[i.rt]);
                commitLoad(DUMMY_REG);
                break;
            }
            case Kind::Sh:
            {
                const uint32_t address = reg[i.rs] + i.offset;
                uint8_t *memory = (address & 1) ? nullptr : writable(address);
                if (unlikely(!memory))
                    goto generic;
                *reinterpret_cast<uint16_t *>(memory) = static_cast<uint16_t>(reg[i.rt]);
                commitLoad(DUMMY_REG);
                break;
            }
            case Kind::Sw:
            {
                const uint32_t address = reg[i.rs] + i.offset;
                uint8_t *memory = (address & 3) ? nullptr : writable(address);
                if (unlikely(!memory))
                    goto generic;
                *reinterpret_cast<uint32_t *>(memory) = reg[i.rt];
                commitLoad(DUMMY_REG);
                break;
            }

            case Kind::Jr:
            case Kind::Jalr:
            {
                const uint32_t address = reg[i.rs];
                if (unlikely(address & 3))
                    goto generic;
                branch(address, true);
                break;
            }
            case Kind::J:
            case Kind::Jal: branch(((pc + 8) & 0xf0000000) | (i.target * 4), true); break;
            case Kind::Beq: branchRelative(i, reg[i.rs] == reg[i.rt]); break;
            case Kind::Bne: branchRelative(i, reg[i.rs] != reg[i.rt]); break;
            case Kind::Blez: branchRelative(i, (int32_t)reg[i.rs] <= 0); break;
            case Kind::Bgtz: branchRelative(i, (int32_t)reg[i.rs] > 0); break;
            case Kind::Bcond: branchRelative(i, ((int32_t)reg[i.rs] < 0) != ((i.rt & 1) != 0)); break;

            case Kind::Generic:
            generic:
            {
                // Entry might get invalidated by its own instruction
                const uint8_t flags = entry->flags;
                const bool isComplex = (flags & (Flags::Complex | Flags::Step)) != 0;

                if (isComplex)
                {
                    // stepCached will take care of it
                    if (delaySlot || (flags & Flags::Step))
                        goto finish;

                    exceptionPC = pc;
                    exceptionIsInBranchDelay = false;
                    exceptionIsBranchTaken = false;
                    setPC(pc + 4);
                    sys->cycles = startCycles + executed;
                }

                entry->instruction(this, i);
                if (loadPending || (flags & Flags::Load))
                {
                    moveLoadDelaySlots();
                    loadPending = (flags & Flags::Load) != 0;
                }

                if (isComplex)
                {
                    // Exception or something that has to be handled before the next instruction.
                    // Only unaligned jumps get here with the Branch flag and they always cause an exception
                    if (unlikely(PC != pc + 4) || (flags & Flags::Branch) ||
                        ((flags & Flags::Check) && unlikely(isInterruptPending() || breakpointsEnabled)))
                    {
                        executed++;
                        sys->cycles = startCycles + executed;
                        return executed;
                    }
                }
                break;
            }
            }

            if (kind >= Kind::Jr)
            {
                // Return address. Jump target is already known, so it's safe to overwrite the register
                uint32_t link = 0;
                if (kind == Kind::Jal || (kind == Kind::Bcond && (i.rt & 0x1e) == 0x10))
                    link = 31;
                else if (kind == Kind::Jalr)
                    link = i.rd;

                if (link != 0)
                {
                    if (usePgxp)
                        pgxp.invalidateReg(link);
                    if (usePgxp && loadPending)
                    {
                        setReg(link, pc + 8);
                        moveLoadDelaySlots();
                        loadPending = false;
                    }
                    else
                    {
                        write(link, pc + 8);
                    }
                }
                else if (usePgxp)
                {
                    moveLoadDelaySlots();
                    loadPending = false;
                }
                else
                {
                    commitLoad(DUMMY_REG);
                }
                pc += 4;
                entry++;
                executed++;
                continue;
            }

            pc += 4;
            entry++;
            executed++;

            if (delaySlot)
            {
                exceptionPC = pc - 4;
                exceptionIsInBranchDelay = true;
                exceptionIsBranchTaken = taken;
                exceptionStateValidAt = executed;

                delaySlot = false;
                pc = target;
                entry = codeCache.find(pc, available);
                if (unlikely(!entry))
                    break;
                limit = std::min<int64_t>(count, static_cast<int64_t>(executed) + available);
            }
        }

    finish:
        if (executed > 0)
        {
            if (executed != exceptionStateValidAt)
            {
                exceptionPC = pc - 4;
                exceptionIsInBranchDelay = false;
                exceptionIsBranchTaken = false;
            }
            PC = pc;
            nextPC = delaySlot ? target : pc + 4;
            inBranchDelay = delaySlot;
            branchTaken = delaySlot && taken;
            sys->cycles = startCycles + executed;
        }
        return executed;
    }

    bool CPU::executeCached(int count)
    {
        while (count > 0)
        {
            if (likely(!inBranchDelay && !breakpointsEnabled && !isInterruptPending()))
            {
                const int executed = pgxp.isActive() ? runCached<true>(count) : runCached<false>(count);
                count -= executed;
                if (likely(executed > 0))
                    continue;
            }

            if (!stepCached())
                return false;
            count--;
        }
        return true;
    }
} // namespace mips
