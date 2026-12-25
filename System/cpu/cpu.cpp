#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/system.h"
#include "avocado/bios/functions.h"
#include "avocado/cpu/cpu.h"
#include "avocado/cpu/instructions.h"

#else

#include "system.h"
#include "bios/functions.h"
#include "cpu/cpu.h"
#include "cpu/instructions.h"

#endif // TARGET_OS_IPHONE

namespace mips
{
    CPU::CPU(System *sys) : pgxp(sys), sys(sys), codeCache(sys)
    {
        gte.pgxp = &pgxp;
        setPC(0xBFC00000);
        inBranchDelay = false;
        branchTaken = false;
        icacheEnabled = false;
        for (auto &r : reg)
            r = 0;
        hi = 0;
        lo = 0;

        for (auto &slot : slots)
            slot = {DUMMY_REG, 0};
        for (auto &line : icache)
            line = {0, 0};
    }

    void CPU::saveStateForException()
    {
        exceptionPC = PC;
        exceptionIsInBranchDelay = inBranchDelay;
        exceptionIsBranchTaken = branchTaken;

        inBranchDelay = false;
        branchTaken = false;
    }

    void CPU::handleHardwareBreakpoints()
    {
        if (cop0.dcic.codeBreakpointEnabled() && ((PC ^ cop0.bpcm) & cop0.bpc) == 0)
        {
            cop0.dcic.codeBreakpointHit = 1;
            cop0.dcic.breakpointHit = 1;
            instructions::exception(this, COP0::CAUSE::Exception::breakpoint);
        }
    }

    bool CPU::handleSoftwareBreakpoints()
    {
        if (breakpoints.empty())
            return false;

        auto bp = breakpoints.find(PC);
        if (bp == breakpoints.end())
            return false;
        if (!bp->second.enabled)
            return false;

        bp->second.hitCount++;
        if (bp->second.singleTime)
        {
            removeBreakpoint(PC);
        }
        sys->state = System::State::pause;
        return true;
    }

    INLINE uint32_t CPU::fetchInstruction(uint32_t address)
    {
        // Only KUSEG and KSEG0 have code-cache
        // I'm completely clueless if address comparison here makes any sense
        // Host CPU branch predictor sure isn't happy about it
        if (unlikely(!icacheEnabled) || address >= 0xa000'0000)
        {
            return sys->readMemory32(address);
        }

        uint32_t tag = ((address & 0xfffff000) >> 12) | CACHE_LINE_VALID_BIT;
        uint16_t index = (address & 0xffc) >> 2;

        CacheLine line = icache[index];
        if (line.tag == tag)
        {
            return line.data;
        }

        uint32_t data = sys->readMemory32(address);
        icache[index] = CacheLine{tag, data};

        return data;
    }

    bool CPU::executeInstructions(int count)
    {
        if (codeCache.isActive())
            return executeCached(count);

        for (int i = 0; i < count; i++)
        {
#ifdef ENABLE_BIOS_HOOKS
            uint32_t maskedPc = PC & 0x1fff'ffff;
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

            const auto opcode = Opcode(fetchInstruction(PC));
            const auto &op = instructions::OpcodeTable[opcode.op];

            setPC(nextPC);
            op.instruction(this, opcode);
            moveLoadDelaySlots();

            sys->cycles++;
        }
        return true;
    }

    void CPU::checkForInterrupts()
    {
        if (isInterruptPending())
        {
            instructions::exception(this, COP0::CAUSE::Exception::interrupt);
        }
    }

    void CPU::busError()
    {
        // Jump to an unmapped address, don't try to read it over and over again
        if (handlingException)
            return;
        instructions::exception(this, COP0::CAUSE::Exception::busErrorData);
    }

} // namespace mips
