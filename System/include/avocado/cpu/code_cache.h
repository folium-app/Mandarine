#pragma once

#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/cpu/opcode.h"
#include "avocado/utils/macros.h"

#else

#include "cpu/opcode.h"
#include "utils/macros.h"

#endif // TARGET_OS_IPHONE

#include <array>
#include <cstdint>
#include <vector>

struct System;

namespace mips
{
    struct CPU;

    /**
     * Storage for the cached interpreter (CPU::executeCached)
     *
     * Holds a decoded version of every instruction in RAM and BIOS that was executed at least once.
     * Entries are dropped one by one when something writes to the RAM, so self modifying code is always up to date.
     *
     * Note: PS1 instruction cache is not emulated in this mode. Code that depends on the CPU executing old, already
     * overwritten instructions needs the regular interpreter.
     */
    class CodeCache
    {
    public:
        enum Flags : uint8_t
        {
            Load = 1 << 0,    // Uses load delay slot
            Complex = 1 << 1, // Might read PC, access memory or throw an exception. Needs up to date CPU state
            Branch = 1 << 2,  // Next instruction is in the branch delay slot
            Check = 1 << 3,   // Might cause an interrupt or change breakpoints
            Step = 1 << 4,    // Has to be executed by the CPU::stepCached
        };

        // Instructions implemented directly in the CPU::runCached
        enum class Kind : uint8_t
        {
            Undecoded, // Has to be 0
            Generic,   // Everything else, uses Entry::instruction
            Nop,
            Sll, Srl, Sra, Sllv, Srlv, Srav,
            Addu, Subu, And, Or, Xor, Nor, Slt, Sltu,
            Addiu, Slti, Sltiu, Andi, Ori, Xori, Lui,
            Mfhi, Mflo, Mult, Multu,
            Lb, Lbu, Lh, Lhu, Lw,
            Sb, Sh, Sw,
            // Branches have to be last
            Jr, Jalr, J, Jal, Beq, Bne, Blez, Bgtz, Bcond,
        };

        struct Entry
        {
            void (*instruction)(CPU *, Opcode) = nullptr;
            Opcode opcode;
            Kind kind = Kind::Undecoded;
            uint8_t flags = 0;
        };

        explicit CodeCache(System *sys);
        ~CodeCache();
        CodeCache(const CodeCache &) = delete;
        CodeCache &operator=(const CodeCache &) = delete;

        INLINE bool isActive() const { return active; }

        void reload();
        void flush();         // RAM or BIOS was replaced
        void onStateLoaded(); // Same, but for save states

        // Has to be called on every RAM write. offset - from the beginning of the RAM
        INLINE void invalidate(uint32_t offset)
        {
            if (unlikely(usedPages[offset >> PAGE_BITS]))
                ram[offset / 4].kind = Kind::Undecoded;
        }

        /**
         * Returns (not necessarily decoded) entry for the address or nullptr, if code there cannot be cached.
         * available - number of entries that follow in the memory, including the returned one
         */
        Entry *find(uint32_t address, int &available);
        void decode(Entry &entry, uint32_t address);

    private:
        static const int PAGE_BITS = 10;

        System *sys;
        int busToken = -1;
        bool active = false;

        std::vector<Entry> ram;
        std::vector<Entry> bios;
        std::array<uint8_t, ((8 * 1024 * 1024) >> PAGE_BITS)> usedPages{}; // RAM pages with any decoded instructions

        void clearInstructionCache();
    };
} // namespace mips
