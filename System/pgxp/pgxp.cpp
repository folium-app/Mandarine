#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/config.h"
#include "avocado/system.h"
#include "avocado/pgxp/pgxp.h"
#include "avocado/utils/event.h"

#else

#include "config.h"
#include "system.h"
#include "pgxp/pgxp.h"
#include "utils/event.h"

#endif // TARGET_OS_IPHONE

#include <algorithm>
#include <cmath>

namespace pgxp
{
    namespace
    {
        const uint32_t GP0_ADDRESS = 0x1f801810;

        // SXY range after GTE saturation
        const int COORD_MIN = -1024;
        const int COORD_MAX = 1023;
        const int CACHE_WIDTH = COORD_MAX - COORD_MIN + 1;
        const uint32_t CACHE_AMBIGUOUS = 1u << 31;

        // Corrections bigger than this (in pixels) mean that we have lost track of what the game is doing
        const float MAX_CORRECTION = 2.f;
        const float MAX_CORRECTION_PRESERVE = 64.f; // Full precision projection legitimately differs more near the camera

        // Number that has to be added to a word (treated as a 32bit integer) to make it precise
        double scalarCorrection(const Value &v) { return v.dx + v.dy * 65536.0; }

        Value makeScalar(uint32_t word, double correction)
        {
            Value v;
            v.word = word;
            v.flags = Value::XY | Value::Scalar;
            v.dx = static_cast<float>(correction);
            return v;
        }

        // Depth is a property of a vertex, not a coordinate, so it's enough if any of the operands has it
        void inheritDepth(Value &result, const Value &a, const Value &b)
        {
            if (!result.tracked())
                return;
            const Value *source = a.has(Value::Z) ? &a : (b.has(Value::Z) ? &b : nullptr);
            if (source == nullptr)
                return;
            result.z = source->z;
            result.flags |= Value::Z;
        }

        bool isPlainZero(const Value &v) { return v.word == 0 && !v.tracked(); }
    } // namespace

    PGXP::PGXP(System *sys) : sys(sys)
    {
        busToken = bus.listen<Event::Config::Graphics>([&](auto)
                                                       { reload(); });
        reload();
    }

    PGXP::~PGXP() { bus.unlistenAll(busToken); }

    void PGXP::reload()
    {
        const auto &graphics = config.options.graphics;
        const bool enabled = graphics.pgxp.enabled;

        cpuMode = enabled && graphics.pgxp.cpuMode;
        textureCorrection = graphics.pgxp.textureCorrection;
        colorCorrection = graphics.pgxp.colorCorrection;
        cullingCorrection = graphics.pgxp.cullingCorrection;
        preserveProjectionPrecision = graphics.pgxp.preserveProjection;

        const bool useVertexCache = enabled && graphics.pgxp.vertexCache;
        if (useVertexCache && vertexCache.empty())
        {
            vertexCache.resize(CACHE_WIDTH * CACHE_WIDTH);
        }
        else if (!useVertexCache)
        {
            vertexCache = {};
        }

        if (enabled == active)
            return;

        // Shadow memory is quite big, keep it only if it's needed
        active = enabled;
        ram = {};
        if (active)
        {
            ram.resize(sys->ram.size() / 4);
        }
        reset();
    }

    void PGXP::reset()
    {
        regs.fill({});
        loadSlots.fill({});
        gte.fill({});
        hi = lo = stagedGp0 = {};
        std::fill(ram.begin(), ram.end(), Value());
        scratchpad.fill({});
        std::fill(vertexCache.begin(), vertexCache.end(), CachedVertex());
        frame = 0;
    }

    const Value *PGXP::memorySlot(uint32_t address) const
    {
        const uint32_t addr = address & 0x1fffffff;
        if (addr < System::RAM_SIZE_8MB)
        {
            return ram.empty() ? nullptr : &ram[(addr / 4) & (ram.size() - 1)];
        }
        if (addr >= System::SCRATCHPAD_BASE && addr < System::SCRATCHPAD_BASE + System::SCRATCHPAD_SIZE)
        {
            return &scratchpad[(addr - System::SCRATCHPAD_BASE) / 4];
        }
        return nullptr;
    }

    Value PGXP::load(uint32_t address, uint32_t word) const
    {
        const Value *slot = memorySlot(address);
        return validate(slot ? *slot : Value(), word);
    }

    Value PGXP::loadHalf(uint32_t address, uint32_t fullWord) const
    {
        const Value v = load(address, fullWord);
        const bool upper = (address & 2) != 0;

        Value result;
        if (!v.has(upper ? Value::Y : Value::X))
            return result;

        result.flags = Value::X | (v.flags & Value::Z);
        result.dx = upper ? v.dy : v.dx;
        result.z = v.z;
        return result;
    }

    void PGXP::store(uint32_t address, uint32_t word, const Value &v)
    {
        if (Value *slot = memorySlot(address))
        {
            *slot = v;
            slot->word = word;
        }
        else if ((address & 0x1fffffff) == GP0_ADDRESS)
        {
            stageGp0(validate(v, word));
        }
    }

    void PGXP::storeHalf(uint32_t address, uint32_t oldWord, uint32_t newWord, const Value &v)
    {
        Value *slot = memorySlot(address);
        if (!slot)
            return;

        Value result = validate(*slot, oldWord);
        const uint32_t half = (address & 2) ? Value::Y : Value::X;
        float &correction = (address & 2) ? result.dy : result.dx;

        result.word = newWord;
        result.flags &= ~(half | Value::Scalar);
        correction = 0.f;
        if (v.has(Value::X))
        {
            result.flags |= half;
            correction = v.dx;
            if (v.has(Value::Z))
            {
                result.flags |= Value::Z;
                result.z = v.z;
            }
        }

        if (!result.tracked())
            result.flags = 0;
        *slot = result;
    }

    Value PGXP::readGte(uint32_t n, uint32_t word) const
    {
        if (n >= gte.size())
            return validate({}, word);
        return validate(gte[n == 15 ? 14 : n], word); // SXYP returns SXY2
    }

    void PGXP::writeGte(uint32_t n, uint32_t word, const Value &v)
    {
        if (n >= gte.size())
            return;
        if (n == 15) // SXYP - push to the FIFO
        {
            gte[12] = gte[13];
            gte[13] = gte[14];
            n = 14;
        }
        gte[n] = v;
        gte[n].word = word;
    }

    void PGXP::pushVertex(uint32_t word, double x, double y, double z)
    {
        Value v;
        v.word = word;
        v.flags = Value::XY | Value::Z;
        // Same saturation as in the GTE
        v.dx = static_cast<float>(std::clamp<double>(x, COORD_MIN, COORD_MAX) - v.x());
        v.dy = static_cast<float>(std::clamp<double>(y, COORD_MIN, COORD_MAX) - v.y());
        v.z = static_cast<float>(z);

        writeGte(15, word, v);
        cacheVertex(v);
    }

    int64_t PGXP::correctNclip(int64_t mac0, uint32_t sxy0, uint32_t sxy1, uint32_t sxy2) const
    {
        if (!cullingCorrection)
            return mac0;

        const Value a = readGte(12, sxy0);
        const Value b = readGte(13, sxy1);
        const Value c = readGte(14, sxy2);
        if (!a.has(Value::XY) || !b.has(Value::XY) || !c.has(Value::XY))
            return mac0;

        const double abx = (double)b.preciseX() - a.preciseX();
        const double aby = (double)b.preciseY() - a.preciseY();
        const double acx = (double)c.preciseX() - a.preciseX();
        const double acy = (double)c.preciseY() - a.preciseY();
        const double precise = abx * acy - acx * aby;

        // Too close to call, or the integer version got it right
        if (std::abs(precise) < 0.1 || (mac0 < 0 && precise < 0) || (mac0 > 0 && precise > 0))
            return mac0;

        // Round away from zero, games treat 0 as an invisible polygon
        return static_cast<int64_t>(precise > 0 ? std::ceil(precise) : std::floor(precise));
    }

    int PGXP::vertexCacheIndex(uint32_t word)
    {
        Value v;
        v.word = word;
        const int x = v.x() - COORD_MIN;
        const int y = v.y() - COORD_MIN;
        if (x < 0 || y < 0 || x >= CACHE_WIDTH || y >= CACHE_WIDTH)
            return -1;
        return y * CACHE_WIDTH + x;
    }

    void PGXP::cacheVertex(const Value &v)
    {
        if (vertexCache.empty())
            return;
        const int index = vertexCacheIndex(v.word);
        if (index < 0)
            return;

        CachedVertex &entry = vertexCache[index];
        const uint32_t stamp = (frame + 1) & ~CACHE_AMBIGUOUS;
        if ((entry.frame & ~CACHE_AMBIGUOUS) == stamp)
        {
            // Different vertices ended up on the same pixel, there is no way to tell them apart later
            if (entry.dx != v.dx || entry.dy != v.dy || entry.z != v.z)
                entry.frame |= CACHE_AMBIGUOUS;
            return;
        }
        entry = {v.dx, v.dy, v.z, stamp};
    }

    bool PGXP::lookupVertex(uint32_t word, Value &v) const
    {
        if (vertexCache.empty())
            return false;
        const int index = vertexCacheIndex(word);
        if (index < 0)
            return false;

        const CachedVertex &entry = vertexCache[index];
        if (entry.frame == 0 || (entry.frame & CACHE_AMBIGUOUS))
            return false;
        // Games usually draw one frame while calculating the next one
        if (frame + 1 - entry.frame > 1)
            return false;

        v.word = word;
        v.flags = Value::XY | Value::Z;
        v.dx = entry.dx;
        v.dy = entry.dy;
        v.z = entry.z;
        return true;
    }

    Value PGXP::resolveVertex(uint32_t word, const Value &v) const
    {
        Value result = v;
        if (!result.has(Value::XY))
            lookupVertex(word, result);

        const float limit = preserveProjectionPrecision ? MAX_CORRECTION_PRESERVE : MAX_CORRECTION;
        // Negated, so that NaNs are rejected too
        if (!(std::abs(result.dx) <= limit && std::abs(result.dy) <= limit))
            result = Value();
        if (result.has(Value::Z) && !(result.z > 0.f && std::isfinite(result.z)))
            result.flags &= ~Value::Z;

        // Not tracked half is as good as an integer one
        if (!result.has(Value::X))
            result.dx = 0.f;
        if (!result.has(Value::Y))
            result.dy = 0.f;
        result.word = word;
        return result;
    }

    Value PGXP::shiftHalfLeft(uint32_t result, const Value &a)
    {
        Value v;
        v.word = result;
        if (a.has(Value::X))
        {
            v.flags = Value::Y;
            v.dy = a.dx;
            inheritDepth(v, a, a);
        }
        return v;
    }

    Value PGXP::shiftHalfRight(uint32_t result, const Value &a, bool arith)
    {
        UNUSED(arith); // Sign extension affects only the upper half, which has no correction
        Value v;
        v.word = result;
        if (a.has(Value::Y))
        {
            v.flags = Value::X;
            v.dx = a.dy;
            inheritDepth(v, a, a);
        }
        return v;
    }

    Value PGXP::bitAnd(uint32_t result, const Value &a, const Value &b)
    {
        Value v;
        v.word = result;

        // Mask might strip sign bits of a coordinate, but GPU uses only 11 lowest ones anyway
        auto keepsCoordinate = [](uint32_t mask)
        { return mask >= 0x7ff && (mask & (mask + 1)) == 0; };

        auto half = [&](Value::Flags flag, int shift, float Value::*correction)
        {
            if (a.has(flag) && !b.has(flag) && keepsCoordinate((b.word >> shift) & 0xffff))
            {
                v.flags |= flag;
                v.*correction = a.*correction;
            }
            else if (b.has(flag) && !a.has(flag) && keepsCoordinate((a.word >> shift) & 0xffff))
            {
                v.flags |= flag;
                v.*correction = b.*correction;
            }
        };
        half(Value::X, 0, &Value::dx);
        half(Value::Y, 16, &Value::dy);
        inheritDepth(v, a, b);
        return v;
    }

    Value PGXP::bitOr(uint32_t result, const Value &a, const Value &b)
    {
        if (isPlainZero(b))
            return a;
        if (isPlainZero(a))
            return b;

        Value v;
        v.word = result;
        auto half = [&](Value::Flags flag, int shift, float Value::*correction)
        {
            const bool aIsZero = ((a.word >> shift) & 0xffff) == 0;
            const bool bIsZero = ((b.word >> shift) & 0xffff) == 0;
            if (a.has(flag) && bIsZero && !b.has(flag))
            {
                v.flags |= flag;
                v.*correction = a.*correction;
            }
            else if (b.has(flag) && aIsZero && !a.has(flag))
            {
                v.flags |= flag;
                v.*correction = b.*correction;
            }
        };
        half(Value::X, 0, &Value::dx);
        half(Value::Y, 16, &Value::dy);
        inheritDepth(v, a, b);
        return v;
    }

    Value PGXP::add(uint32_t result, const Value &a, const Value &b) const
    {
        if (isPlainZero(b))
            return a;
        if (isPlainZero(a))
            return b;

        Value v;
        v.word = result;
        if (!cpuMode || (!a.tracked() && !b.tracked()))
            return v;

        if ((a.flags | b.flags) & Value::Scalar)
        {
            v = makeScalar(result, scalarCorrection(a) + scalarCorrection(b));
        }
        else
        {
            v.flags = (a.flags | b.flags) & Value::XY;
            v.dx = a.dx + b.dx;
            v.dy = a.dy + b.dy;
        }

        if (a.has(Value::Z) && b.has(Value::Z) && a.z != b.z)
        {
            // Most likely a midpoint calculation: (a + b) / 2. Depth isn't linear in the screen space, but its inverse is
            v.flags |= Value::Z;
            v.z = 2.f / (1.f / a.z + 1.f / b.z);
        }
        else
        {
            inheritDepth(v, a, b);
        }
        return v;
    }

    Value PGXP::sub(uint32_t result, const Value &a, const Value &b) const
    {
        if (isPlainZero(b))
            return a;

        Value v;
        v.word = result;
        if (!cpuMode || (!a.tracked() && !b.tracked()))
            return v;

        if ((a.flags | b.flags) & Value::Scalar)
        {
            v = makeScalar(result, scalarCorrection(a) - scalarCorrection(b));
        }
        else
        {
            v.flags = (a.flags | b.flags) & Value::XY;
            v.dx = a.dx - b.dx;
            v.dy = a.dy - b.dy;
        }
        inheritDepth(v, a, b);
        return v;
    }

    Value PGXP::shiftLeft(uint32_t result, const Value &a, uint32_t n) const
    {
        if (n == 0)
            return a;
        if (n == 16)
            return shiftHalfLeft(result, a);

        Value v;
        v.word = result;
        if (!cpuMode || !a.tracked())
            return v;

        if (n > 16 || a.has(Value::Scalar))
        {
            // Upper half of a coordinate pair is shifted out completely
            const double correction = a.has(Value::Scalar) ? scalarCorrection(a) : a.dx;
            v = makeScalar(result, std::ldexp(correction, n));
        }
        else
        {
            const float mul = static_cast<float>(1 << n);
            v.flags = a.flags & Value::XY;
            v.dx = a.dx * mul;
            v.dy = a.dy * mul;
        }
        inheritDepth(v, a, a);
        return v;
    }

    Value PGXP::shiftRight(uint32_t result, const Value &a, uint32_t n, bool arith) const
    {
        if (n == 0)
            return a;
        if (n == 16 && !(cpuMode && a.has(Value::Scalar)))
            return shiftHalfRight(result, a, arith);

        Value v;
        v.word = result;
        if (!cpuMode || !a.tracked())
            return v;

        // Bits that are shifted out become a part of the correction
        const double word = arith ? static_cast<double>(static_cast<int32_t>(a.word)) : static_cast<double>(a.word);
        const double shifted = arith ? static_cast<double>(static_cast<int32_t>(result)) : static_cast<double>(result);

        v = makeScalar(result, std::ldexp(word + scalarCorrection(a), -static_cast<int>(n)) - shifted);
        inheritDepth(v, a, a);
        return v;
    }

    void PGXP::multiply(uint64_t result, const Value &a, const Value &b, bool isSigned)
    {
        hi = lo = {};
        if (!cpuMode || (!a.tracked() && !b.tracked()))
            return;

        auto number = [&](uint32_t v)
        { return isSigned ? static_cast<double>(static_cast<int32_t>(v)) : static_cast<double>(v); };

        const double ca = scalarCorrection(a);
        const double cb = scalarCorrection(b);
        const double correction = number(a.word) * cb + number(b.word) * ca + ca * cb;
        const uint32_t resultLo = static_cast<uint32_t>(result);
        const uint32_t resultHi = static_cast<uint32_t>(result >> 32);

        lo = makeScalar(resultLo, correction);
        hi = makeScalar(resultHi, std::ldexp(resultLo + correction, -32));
        inheritDepth(lo, a, b);
        inheritDepth(hi, a, b);
    }

    void PGXP::divide(uint32_t quotient, uint32_t remainder, const Value &a, const Value &b, bool isSigned)
    {
        UNUSED(remainder);
        hi = lo = {}; // Correction of the remainder has no meaning
        if (!cpuMode || (!a.tracked() && !b.tracked()))
            return;

        auto number = [&](uint32_t v)
        { return isSigned ? static_cast<double>(static_cast<int32_t>(v)) : static_cast<double>(v); };

        const double divisor = number(b.word) + scalarCorrection(b);
        if (b.word == 0 || std::abs(divisor) < 0.5)
            return;

        const double precise = (number(a.word) + scalarCorrection(a)) / divisor;
        lo = makeScalar(quotient, precise - number(quotient));
        inheritDepth(lo, a, b);
    }
} // namespace pgxp
