#pragma once

#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/utils/macros.h"

#else

#include "utils/macros.h"

#endif // TARGET_OS_IPHONE

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

struct System;

/**
 * PGXP - Parallel/Precision Geometry Transform Pipeline
 *
 * PS1 GTE outputs vertices snapped to whole pixels and throws their depth away. That is what makes polygons wobble and
 * textures warp. PGXP keeps a shadow copy of the lost data and follows it on its way from the GTE, through CPU registers
 * and memory, to the GPU, where it's used by both hardware and software renderers.
 *
 * How it works here:
 * Every tracked 32bit word has a Value with two *corrections* - differences between the precise coordinate and the integer
 * one stored in the lower (X) and upper (Y) half of the word. Value also remembers the word it describes. If something
 * modified the word behind our back (DMA, byte store, save state...) both no longer match and the Value is ignored, so the
 * worst case is always the original, integer vertex.
 *
 * Emulated state is never modified, with the exception of the NCLIP result when Culling correction is enabled.
 */
namespace pgxp
{
    struct Value
    {
        enum Flags : uint32_t
        {
            X = 1 << 0,      // dx is valid
            Y = 1 << 1,      // dy is valid
            XY = X | Y,      //
            Z = 1 << 2,      // z is valid
            Scalar = 1 << 3, // Word is a single 32bit number (multiply/divide result), not a pair of coordinates
        };

        uint32_t word = 0;  // Word described by this value
        uint32_t flags = 0; // 0 - not tracked
        float dx = 0.f;     // Correction for bits 0..15
        float dy = 0.f;     // Correction for bits 16..31
        float z = 0.f;      // Depth used for projection

        bool tracked() const { return (flags & XY) != 0; }
        bool has(uint32_t mask) const { return (flags & mask) == mask; }

        int16_t x() const { return static_cast<int16_t>(word & 0xffff); }
        int16_t y() const { return static_cast<int16_t>(word >> 16); }
        float preciseX() const { return x() + dx; }
        float preciseY() const { return y() + dy; }
    };

    class PGXP
    {
    public:
        explicit PGXP(System *sys);
        ~PGXP();
        PGXP(const PGXP &) = delete;
        PGXP &operator=(const PGXP &) = delete;

        INLINE bool isActive() const { return active; }
        INLINE bool isCpuMode() const { return cpuMode; }

        void reload();
        void reset();
        void newFrame() { frame++; }

        // ---- CPU registers
        INLINE Value getReg(uint32_t r, uint32_t word) const { return validate(regs[r], word); }
        INLINE void setReg(uint32_t r, uint32_t word, const Value &v)
        {
            regs[r] = v;
            regs[r].word = word;
        }
        INLINE void invalidateReg(uint32_t r) { regs[r].flags = 0; }

        // Load delay slots, mirrors CPU::slots
        INLINE Value getPendingLoad(uint32_t word) const { return validate(loadSlots[0], word); }
        INLINE void setLoad(uint32_t word, const Value &v)
        {
            loadSlots[1] = v;
            loadSlots[1].word = word;
        }
        INLINE void invalidateLoad() { loadSlots[1].flags = 0; }
        INLINE void commitLoad(uint32_t r) { regs[r] = loadSlots[0]; }
        INLINE void advanceLoads()
        {
            loadSlots[0] = loadSlots[1];
            loadSlots[1].flags = 0;
        }

        // ---- Memory
        Value load(uint32_t address, uint32_t word) const;
        Value loadHalf(uint32_t address, uint32_t fullWord) const;
        void store(uint32_t address, uint32_t word, const Value &v);
        void storeHalf(uint32_t address, uint32_t oldWord, uint32_t newWord, const Value &v);
        bool isMemoryTracked(uint32_t address) const { return memorySlot(address) != nullptr; }

        // ---- GTE data registers
        Value readGte(uint32_t n, uint32_t word) const;
        void writeGte(uint32_t n, uint32_t word, const Value &v);

        // Vertex projected by RTPS/RTPT. word is SXY2 register after the operation
        void pushVertex(uint32_t word, double x, double y, double z);

        // Returns corrected MAC0 for NCLIP command
        int64_t correctNclip(int64_t mac0, uint32_t sxy0, uint32_t sxy1, uint32_t sxy2) const;
        bool preserveProjection() const { return preserveProjectionPrecision; }

        // ---- GPU
        // Value for the next word written to the GP0. Has to be called before the write
        void stageGp0(const Value &v)
        {
            stagedGp0 = v;
        }
        Value takeGp0(uint32_t word)
        {
            Value v = validate(stagedGp0, word);
            stagedGp0.flags = 0;
            return v;
        }
        // Final check before rendering, might take the vertex from Vertex cache. Always returns usable corrections
        Value resolveVertex(uint32_t word, const Value &v) const;
        bool useTextureCorrection() const { return textureCorrection; }
        bool useColorCorrection() const { return colorCorrection; }

        // ---- CPU operations
        // Lossless ones, always tracked
        static Value shiftHalfLeft(uint32_t result, const Value &a);               // sll 16
        static Value shiftHalfRight(uint32_t result, const Value &a, bool arith); // srl/sra 16
        static Value bitAnd(uint32_t result, const Value &a, const Value &b);
        static Value bitOr(uint32_t result, const Value &a, const Value &b); // or, xor
        Value add(uint32_t result, const Value &a, const Value &b) const;    // Without CPU mode only moves (x + 0) are tracked
        Value sub(uint32_t result, const Value &a, const Value &b) const;

        // CPU mode only
        Value shiftLeft(uint32_t result, const Value &a, uint32_t n) const;
        Value shiftRight(uint32_t result, const Value &a, uint32_t n, bool arith) const;
        void multiply(uint64_t result, const Value &a, const Value &b, bool isSigned);
        void divide(uint32_t quotient, uint32_t remainder, const Value &a, const Value &b, bool isSigned);

        Value hi, lo;

        static INLINE Value validate(const Value &v, uint32_t word)
        {
            if (v.flags != 0 && v.word == word)
                return v;
            Value untracked;
            untracked.word = word;
            return untracked;
        }

    private:
        struct CachedVertex
        {
            float dx, dy, z;
            uint32_t frame; // Frame number + 1, 0 - empty. Highest bit - ambiguous
        };

        System *sys;
        int busToken = -1;

        bool active = false;
        bool cpuMode = false;
        bool textureCorrection = false;
        bool colorCorrection = false;
        bool cullingCorrection = false;
        bool preserveProjectionPrecision = false;

        uint32_t frame = 0;

        std::array<Value, 33> regs; // +1 for DUMMY_REG
        std::array<Value, 2> loadSlots;
        std::array<Value, 32> gte;
        Value stagedGp0;

        std::vector<Value> ram;
        std::array<Value, 256> scratchpad;
        std::vector<CachedVertex> vertexCache; // Empty if disabled

        const Value *memorySlot(uint32_t address) const;
        Value *memorySlot(uint32_t address) { return const_cast<Value *>(static_cast<const PGXP *>(this)->memorySlot(address)); }

        static int vertexCacheIndex(uint32_t word);
        void cacheVertex(const Value &v);
        bool lookupVertex(uint32_t word, Value &v) const;
    };
} // namespace pgxp
