#pragma once

#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/device/gpu/psx_color.h"
#include "avocado/device/gpu/semi_transparency.h"
#include "avocado/utils/vector.h"

#else

#include "device/gpu/psx_color.h"
#include "device/gpu/semi_transparency.h"
#include "utils/vector.h"

#endif // TARGET_OS_IPHONE

#include <cmath>
#include <utility>

namespace primitive
{
    struct Rect
    {
        ivec2 pos;
        ivec2 size;
        RGB color;

        // Flags
        int bits;
        bool isSemiTransparent;
        bool isRawTexture;

        // Texture, valid if bits != 0
        ivec2 uv;
        ivec2 texpage; // Texture page position in VRAM (from GP0_E1)
        ivec2 clut;    // Texture palette position in VRAM
    };

    struct Line
    {
        ivec2 pos[2];
        RGB color[2];
        vec2 correction[2] = {{0.f, 0.f}, {0.f, 0.f}}; // PGXP, see Triangle::Vertex
        bool isPrecise = false;                        // Any correction is known

        // Flags
        bool isSemiTransparent;
        bool gouraudShading;
    };

    struct Triangle
    {
        struct Vertex
        {
            ivec2 pos;
            RGB color; // Valid if bits == 0 or !isRawTexture
            ivec2 uv;  // Valid if bits != 0

            // PGXP
            vec2 correction = {0.f, 0.f}; // Add to the pos to get the precise position
            float w = 1.f;                // Relative depth, 1 - affine
        };
        Vertex v[3];

        // Flags
        int bits = 0;
        gpu::SemiTransparency transparency; // Valid if isSemiTransparent
        bool isSemiTransparent = false;
        bool isRawTexture = false;
        bool gouraudShading = false;
        bool isPrecise = false;        // PGXP values are known for at least one of the vertices
        bool perspectiveColor = false; // Use perspective correction (if there is any) also for the gouraud shading

        // Texture, valid if bits != 0
        ivec2 texpage; // Texture page position in VRAM
        ivec2 clut;    // Texture palette position in VRAM

        void assureCcw()
        {
            if (isCw())
            {
                std::swap(v[1], v[2]);
            }
        }

    private:
        bool isCw() const
        {
            auto ab = v[1].pos - v[0].pos;
            auto ac = v[2].pos - v[0].pos;
            auto cross = ab.x * ac.y - ab.y * ac.x;

            return cross < 0;
        }
    };
} // namespace primitive