#pragma once

#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/cpu/code_cache.h"
#include "avocado/cpu/cop0.h"
#include "avocado/cpu/opcode.h"
#include "avocado/cpu/gte/gte.h"
#include "avocado/pgxp/pgxp.h"
#include "avocado/utils/macros.h"

#else

#include "cpu/code_cache.h"
#include "cpu/cop0.h"
#include "cpu/opcode.h"
#include "cpu/gte/gte.h"
#include "pgxp/pgxp.h"
#include "utils/macros.h"

#endif // TARGET_OS_IPHONE

#include <cstdint>
#include <unordered_map>

struct System;

namespace mips
{

    /*
    Based on http://problemkaputt.de/psx-spx.htm
    0x00000000 - 0x20000000 is cache enabled
    0x80000000 is mirrored to 0x00000000 (with cache)
    0xA0000000 is mirrored to 0x00000000 (without cache)

    00000000 - 00200000 2048K  RAM
    1F000000 - 1F800000 8192K  Expansion ROM
    1F800000 - 1F800400 1K     Scratchpad
    1F801000 - 1F803000 8K     I/O
    1F802000 - 1F804000 8K     Expansion 2
    1FA00000 - 1FC00000 2048K  Expansion 3
    1FC00000 - 1FC80000 512K   BIOS ROM
    FFFE0000 - FFFE0100 0.5K   I/O (Cache Control)
    */
    /*
    r0      zero  - always 0
    r1      at    - assembler temporary, reserved for use by assembler
    r2-r3   v0-v1 - (value) returned by subroutine
    r4-r7   a0-a3 - (arguments) first four parameters for a subroutine
    r8-r15  t0-t7 - (temporaries) subroutines may use without saving
    r16-r23 s0-s7 - saved temporaries, must be saved
    r24-r25 t8-t9
    r26-r27 k0-k1 - Reserved for use by interrupt/trap handler
    r28     gp    - global pointer - used for accessing static/extern variables
    r29     sp    - stack pointer
    r30     fp    - frame pointer
    r31     ra    - return address
    */

    struct LoadSlot
    {
        uint32_t reg;
        uint32_t data;

        template <class Archive>
        void serialize(Archive &ar)
        {
            ar(reg, data);
        }
    };

#define CACHE_LINE_VALID_BIT 0x80000000
    struct CacheLine
    {
        // Valid bit is stored as highest bit of of tag field
        uint32_t tag; // 20 bit used
        uint32_t data;

        template <class Archive>
        void serialize(Archive &ar)
        {
            ar(tag, data);
        }
    };

    struct CPU
    {
        inline static const int REGISTER_COUNT = 32;
#define DUMMY_REG 32 // Used as dummy Load Delay slot

        // Saved state for exception handling
        uint32_t exceptionPC;
        bool exceptionIsInBranchDelay;
        bool exceptionIsBranchTaken;

        uint32_t PC;        // Address to be executed
        uint32_t nextPC;    // Next address to be executed
        bool inBranchDelay; // Is CPU currently in Branch Delay slot
        bool branchTaken;   // If CPU is in Branch Delay slot, was the branch taken
        LoadSlot slots[2];  // Load Delay slots

        uint32_t reg[REGISTER_COUNT + 1];
        uint32_t hi, lo;
        COP0 cop0;
        GTE gte;
        pgxp::PGXP pgxp;
        System *sys;

        bool icacheEnabled;
        CacheLine icache[1024];
        CodeCache codeCache; // Used instead of the icache by the cached interpreter

        bool breakpointsEnabled = false;

        CPU(System *sys);
        void checkForInterrupts();
        INLINE void moveLoadDelaySlots()
        {
            reg[slots[0].reg] = slots[0].data;
            if (unlikely(pgxp.isActive()))
            {
                if (slots[0].reg != DUMMY_REG)
                    pgxp.commitLoad(slots[0].reg);
                pgxp.advanceLoads();
            }
            slots[0] = slots[1];
            slots[1].reg = DUMMY_REG; // invalidate
        }
        INLINE void loadDelaySlot(uint32_t r, uint32_t data)
        {
            if (r == 0)
                return;
            if (r == slots[0].reg)
            {
                slots[0].reg = DUMMY_REG; // Override previous write to same register
            }

            slots[1] = {r, data};

            if (unlikely(pgxp.isActive()))
                pgxp.invalidateLoad();
        }
        INLINE void setReg(uint32_t r, uint32_t data)
        {
            if (r == 0)
                return;
            reg[r] = data;

            // Invalidate
            if (slots[0].reg == r)
            {
                slots[0].reg = DUMMY_REG;
            }

            if (unlikely(pgxp.isActive()))
                pgxp.invalidateReg(r);
        }

        /**
         * Same as setReg and loadDelaySlot, but they also set the PGXP value of the register.
         * value - function returning pgxp::Value, called only if PGXP is active (and before the register is changed)
         */
        template <typename F>
        INLINE void setReg(uint32_t r, uint32_t data, F &&value)
        {
            if (likely(!pgxp.isActive()))
                setReg(r, data);
            else
                setRegPrecise(r, data, value);
        }
        // Not inlined to keep instructions small and fast when PGXP is disabled
        template <typename F>
        NOINLINE void setRegPrecise(uint32_t r, uint32_t data, F value)
        {
            const pgxp::Value v = value();
            setReg(r, data);
            if (r != 0)
                pgxp.setReg(r, data, v);
        }
        template <typename F>
        INLINE void loadDelaySlot(uint32_t r, uint32_t data, F &&value)
        {
            loadDelaySlot(r, data);
            if (unlikely(pgxp.isActive()))
                setLoadPrecise(r, data, value);
        }
        template <typename F>
        NOINLINE void setLoadPrecise(uint32_t r, uint32_t data, F value)
        {
            if (r != 0)
                pgxp.setLoad(data, value());
        }
        // PGXP value of the register
        INLINE pgxp::Value precise(uint32_t r) const { return pgxp.getReg(r, reg[r]); }
        INLINE void jump(uint32_t address)
        {
            nextPC = address;
            branchTaken = true;
        }
        INLINE void setPC(uint32_t address)
        {
            PC = address;
            nextPC = address + 4;
        }

        void saveStateForException();
        void handleHardwareBreakpoints();
        bool handleSoftwareBreakpoints();
        INLINE uint32_t fetchInstruction(uint32_t address);
        bool executeInstructions(int count);

        // Cached interpreter
        bool executeCached(int count);
        template <bool usePgxp>
        int runCached(int count);
        bool stepCached();
        INLINE bool isInterruptPending() const
        {
            return (cop0.cause.interruptPending & cop0.status.interruptMask) && cop0.status.interruptEnable;
        }

        void busError();
        bool handlingException = false; // Bus errors are ignored while exception() looks at the faulting instruction

        struct Breakpoint
        {
            bool enabled = true;
            int hitCount = 0;
            bool singleTime = false;

            Breakpoint() = default;
            Breakpoint(bool singleTime) : singleTime(singleTime) {}
        };
        std::unordered_map<uint32_t, Breakpoint> breakpoints;

        // Helper
        void addBreakpoint(uint32_t address, Breakpoint bp = Breakpoint(true))
        {
            breakpoints[address] = bp;
            updateBreakpointsFlag();
        }
        void removeBreakpoint(uint32_t address)
        {
            breakpoints.erase(address);
            updateBreakpointsFlag();
        }
        void updateBreakpointsFlag() { breakpointsEnabled = !breakpoints.empty() || cop0.dcic.codeBreakpointEnabled(); }

        template <class Archive>
        void serialize(Archive &ar)
        {
            ar(PC, nextPC, inBranchDelay, branchTaken);
            ar(slots);
            ar(reg, hi, lo);
            ar(cop0);
            ar(gte);
            ar(icacheEnabled, icache);
        }
    };
}; // namespace mips
