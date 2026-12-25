#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/device/gpu/psx_color.h"
#include "avocado/device/gpu/render/dither.h"
#include "avocado/device/gpu/render/render.h"
#include "avocado/device/gpu/render/texture_utils.h"
#include "avocado/utils/macros.h"

#else

#include "device/gpu/psx_color.h"
#include "device/gpu/render/dither.h"
#include "device/gpu/render/render.h"
#include "device/gpu/render/texture_utils.h"
#include "utils/macros.h"

#endif // TARGET_OS_IPHONE

#include <algorithm>
#include <array>
#include <cmath>
#include <tuple>
#include <utility>

#undef VRAM
#define VRAM ((uint16_t (*)[gpu::VRAM_WIDTH])gpu->vram.data())

int orient2d(const ivec2 &a, const ivec2 &b, const ivec2 &c)
{ //
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

static bool isTopLeft(const ivec2 e) { return e.y < 0 || (e.y == 0 && e.x < 0); }

void calculateFillRuleBias(int bias[3], const ivec2 pos[3])
{
    // Delta constants
    const ivec2 D01(pos[1].x - pos[0].x, pos[0].y - pos[1].y);
    const ivec2 D12(pos[2].x - pos[1].x, pos[1].y - pos[2].y);
    const ivec2 D20(pos[0].x - pos[2].x, pos[2].y - pos[0].y);

    // Fill rule
    bias[0] = isTopLeft(D12) ? -1 : 0;
    bias[1] = isTopLeft(D20) ? -1 : 0;
    bias[2] = isTopLeft(D01) ? -1 : 0;
}

// TODO: Fixed point has some rounding issue, need more investigation
// #define USE_FIXED_POINT

#ifdef USE_FIXED_POINT
#define FP_PRECISION 12
#define FP_PADDING 12

using delta_t = int32_t;
#define TO_FP(x) ((x) * (1 << FP_PRECISION))
#define FROM_FP(x) ((x) >> (FP_PRECISION + FP_PADDING))
#define ADD_PADDING(x) ((delta_t)(x) << FP_PADDING)
#else

using delta_t = float;
#define TO_FP(x) (x)
#define FROM_FP(x) (x)
#define ADD_PADDING(x) (x)
#endif

struct Attributes
{
    delta_t r, g, b;
    delta_t u, v;
};

struct AttributeDeltas
{
    struct Delta
    {
        delta_t x, y;
    };

    Delta r, g, b;
    Delta u, v;
};

/**
 * p - vertex position
 * a - attribute values per vertex
 */
delta_t calculateXDelta(const ivec2 p[3], const int a[3])
{
    return (p[1].y - p[2].y) * a[0] + (p[2].y - p[0].y) * a[1] + (p[0].y - p[1].y) * a[2];
}

delta_t calculateYDelta(const ivec2 p[3], const int a[3])
{
    return (p[2].x - p[1].x) * a[0] + (p[0].x - p[2].x) * a[1] + (p[1].x - p[0].x) * a[2];
}

AttributeDeltas::Delta calculateDelta(const int area, const ivec2 p[3], const int a[3])
{
    delta_t x = ADD_PADDING(TO_FP(calculateXDelta(p, a)) / area);
    delta_t y = ADD_PADDING(TO_FP(calculateYDelta(p, a)) / area);

    return {x, y};
}

delta_t calculateStartAttribute(const int area, const ivec2 p[3], const int bias[3], const int a[3])
{
    float A = (p[1].x * p[2].y - p[2].x * p[1].y) * a[0] - bias[0];
    float B = (p[2].x * p[0].y - p[0].x * p[2].y) * a[1] - bias[1];
    float C = (p[0].x * p[1].y - p[1].x * p[0].y) * a[2] - bias[2];

#ifdef USE_FIXED_POINT
    auto half = (1 << (FP_PRECISION - 1));
#else
    auto half = 0.5f;
#endif
    return ADD_PADDING((TO_FP(A + B + C) / static_cast<float>(area)) + half);
}

template <bool isGouraudShaded, bool isTextured>
Attributes calculateStartAttributes(const primitive::Triangle &triangle)
{
    ivec2 p[3] = {triangle.v[0].pos, triangle.v[1].pos, triangle.v[2].pos};

    const int area = orient2d(p[0], p[1], p[2]);
    if (area == 0)
        return {};

    int bias[3];
    calculateFillRuleBias(bias, p);

    Attributes attrs = {};
    if constexpr (isGouraudShaded)
    {
        int r[3] = {triangle.v[0].color.r, triangle.v[1].color.r, triangle.v[2].color.r};
        int g[3] = {triangle.v[0].color.g, triangle.v[1].color.g, triangle.v[2].color.g};
        int b[3] = {triangle.v[0].color.b, triangle.v[1].color.b, triangle.v[2].color.b};

        attrs.r = calculateStartAttribute(area, p, bias, r);
        attrs.g = calculateStartAttribute(area, p, bias, g);
        attrs.b = calculateStartAttribute(area, p, bias, b);
    }

    if constexpr (isTextured)
    {
        int u[3] = {triangle.v[0].uv.x, triangle.v[1].uv.x, triangle.v[2].uv.x};
        int v[3] = {triangle.v[0].uv.y, triangle.v[1].uv.y, triangle.v[2].uv.y};

        attrs.u = calculateStartAttribute(area, p, bias, u);
        attrs.v = calculateStartAttribute(area, p, bias, v);
    }

    return attrs;
}

template <bool isGouraudShaded, bool isTextured>
AttributeDeltas calculateDeltas(const primitive::Triangle &triangle)
{
    ivec2 p[3] = {triangle.v[0].pos, triangle.v[1].pos, triangle.v[2].pos};

    const int area = orient2d(p[0], p[1], p[2]);
    if (area == 0)
        return {};

    AttributeDeltas deltas = {};
    if constexpr (isGouraudShaded)
    {
        int r[3] = {triangle.v[0].color.r, triangle.v[1].color.r, triangle.v[2].color.r};
        int g[3] = {triangle.v[0].color.g, triangle.v[1].color.g, triangle.v[2].color.g};
        int b[3] = {triangle.v[0].color.b, triangle.v[1].color.b, triangle.v[2].color.b};

        deltas.r = calculateDelta(area, p, r);
        deltas.g = calculateDelta(area, p, g);
        deltas.b = calculateDelta(area, p, b);
    }

    if constexpr (isTextured)
    {
        int u[3] = {triangle.v[0].uv.x, triangle.v[1].uv.x, triangle.v[2].uv.x};
        int v[3] = {triangle.v[0].uv.y, triangle.v[1].uv.y, triangle.v[2].uv.y};

        deltas.u = calculateDelta(area, p, u);
        deltas.v = calculateDelta(area, p, v);
    }

    return deltas;
}

template <bool isGouraudShaded, bool isTextured>
void addXDeltas(Attributes &attrib, AttributeDeltas &deltas, int count = 1)
{
    if constexpr (isGouraudShaded)
    {
        attrib.r += deltas.r.x * count;
        attrib.g += deltas.g.x * count;
        attrib.b += deltas.b.x * count;
    }
    if constexpr (isTextured)
    {
        attrib.u += deltas.u.x * count;
        attrib.v += deltas.v.x * count;
    }
}

template <bool isGouraudShaded, bool isTextured>
void addYDeltas(Attributes &attrib, AttributeDeltas &deltas, int count = 1)
{
    if constexpr (isGouraudShaded)
    {
        attrib.r += deltas.r.y * count;
        attrib.g += deltas.g.y * count;
        attrib.b += deltas.b.y * count;
    }
    if constexpr (isTextured)
    {
        attrib.u += deltas.u.y * count;
        attrib.v += deltas.v.y * count;
    }
}

RGB dither(const RGB color, const ivec2 p)
{
    uint8_t r = ditherLUT[p.y & 3u][p.x & 3u][color.r];
    uint8_t g = ditherLUT[p.y & 3u][p.x & 3u][color.g];
    uint8_t b = ditherLUT[p.y & 3u][p.x & 3u][color.b];
    return RGB(r, g, b);
}

/**
 * Final part of the pipeline, common for all rasterizers: texturing, blending, dithering and masking
 * colorInterpolated - valid if isGouraudShaded
 * uv - valid if isTextured
 */
template <ColorDepth bits, bool isSemiTransparent, bool isGouraudShaded, bool isBlended, bool checkMaskBeforeDraw, bool dithering>
INLINE inline void drawPixel(gpu::GPU *gpu, const primitive::Triangle &triangle, const ivec2 p, RGB colorInterpolated, const ivec2 uv,
                             const gpu::GP0_E2 textureWindow, const bool setMaskWhileDrawing)
{
    constexpr bool isTextured = bits != ColorDepth::NONE;
    constexpr bool isDithered = dithering && isBlended;
    const auto transparency = triangle.transparency;
    const RGB colorFlat = triangle.v[0].color;

    const PSXColor bg = VRAM[p.y][p.x];
    if constexpr (checkMaskBeforeDraw)
    {
        if (bg.k)
            return;
    }

    if constexpr (isDithered)
    {
        colorInterpolated = dither(colorInterpolated, p);
    }

    PSXColor c;
    if constexpr (bits == ColorDepth::NONE)
    {
        if constexpr (!isGouraudShaded)
        {
            c = colorFlat;
        }
        else
        {
            c = colorInterpolated;
        }
    }
    else
    {
        const ivec2 texel = maskTexel(uv, textureWindow);
        c = fetchTex<bits>(gpu, texel, triangle.texpage);
        if (c.raw == 0x0000)
            return;

        if constexpr (isBlended)
        {
            if constexpr (isGouraudShaded)
            {
                c = c * colorInterpolated;
            }
            else
            {
                c = c * colorFlat;
            }

            if constexpr (dithering)
            {
                // Handle dither for Blended-flat
            }
        }
    }

    if constexpr (isSemiTransparent)
    {
        if (!isTextured || c.k)
        {
            c = PSXColor::blend(bg, c, transparency);
        }
    }

    c.k |= setMaskWhileDrawing;

    VRAM[p.y][p.x] = c.raw;
}

template <ColorDepth bits, bool isSemiTransparent, bool isGouraudShaded, bool isBlended, bool checkMaskBeforeDraw, bool dithering>
void rasterizeTriangle(gpu::GPU *gpu, const primitive::Triangle &triangle)
{
    // Extract common GPU state
    const bool setMaskWhileDrawing = gpu->gp0_e6.setMaskWhileDrawing;
    const auto textureWindow = gpu->gp0_e2;
    constexpr bool isTextured = bits != ColorDepth::NONE;

    const ivec2 pos[3] = {triangle.v[0].pos, triangle.v[1].pos, triangle.v[2].pos};

    const int area = orient2d(pos[0], pos[1], pos[2]);
    if (area == 0)
        return;

    loadClutCacheIfRequired<bits>(gpu, triangle.clut);

    ivec2 min(                                    //
        std::min({pos[0].x, pos[1].x, pos[2].x}), //
        std::min({pos[0].y, pos[1].y, pos[2].y})  //
    );
    ivec2 max(                                    //
        std::max({pos[0].x, pos[1].x, pos[2].x}), //
        std::max({pos[0].y, pos[1].y, pos[2].y})  //
    );

    // Skip rendering when distance between vertices is bigger than 1023x511
    const ivec2 size = max - min;
    if (size.x >= 1024 || size.y >= 512)
        return;

    min = ivec2(                 //
        gpu->minDrawingX(min.x), //
        gpu->minDrawingY(min.y)  //
    );
    max = ivec2(                 //
        gpu->maxDrawingX(max.x), //
        gpu->maxDrawingY(max.y)  //
    );

    // https://fgiesen.wordpress.com/2013/02/10/optimizing-the-basic-rasterizer/

    // Delta constants
    const ivec2 D01(pos[1].x - pos[0].x, pos[0].y - pos[1].y);
    const ivec2 D12(pos[2].x - pos[1].x, pos[1].y - pos[2].y);
    const ivec2 D20(pos[0].x - pos[2].x, pos[2].y - pos[0].y);

    // Fill rule
    int bias[3];
    calculateFillRuleBias(bias, pos);

    // Calculate half-space values for first pixel
    int CY[3] = {
        orient2d(pos[1], pos[2], min) + bias[0], //
        orient2d(pos[2], pos[0], min) + bias[1], //
        orient2d(pos[0], pos[1], min) + bias[2]  //
    };

    Attributes startAttributes = calculateStartAttributes<isGouraudShaded, isTextured>(triangle);
    AttributeDeltas deltas = calculateDeltas<isGouraudShaded, isTextured>(triangle);

    addYDeltas<isGouraudShaded, isTextured>(startAttributes, deltas, min.y);
    addXDeltas<isGouraudShaded, isTextured>(startAttributes, deltas, min.x);

    ivec2 p;
    for (p.y = min.y; p.y <= max.y; p.y++)
    {
        Attributes attrib = startAttributes;
        int CX[3] = {CY[0], CY[1], CY[2]};

        for (p.x = min.x; p.x <= max.x; p.x++)
        {
            if ((CX[0] | CX[1] | CX[2]) > 0)
            {
                const RGB color(       //
                    FROM_FP(attrib.r), //
                    FROM_FP(attrib.g), //
                    FROM_FP(attrib.b)  //
                );
                const ivec2 uv(FROM_FP(attrib.u), FROM_FP(attrib.v));

                drawPixel<bits, isSemiTransparent, isGouraudShaded, isBlended, checkMaskBeforeDraw, dithering>(
                    gpu, triangle, p, color, uv, textureWindow, setMaskWhileDrawing);
            }

            CX[0] += D12.y;
            CX[1] += D20.y;
            CX[2] += D01.y;
            addXDeltas<isGouraudShaded, isTextured>(attrib, deltas);
        }
        CY[0] += D12.x;
        CY[1] += D20.x;
        CY[2] += D01.x;
        addYDeltas<isGouraudShaded, isTextured>(startAttributes, deltas);
    }
}

/**
 * Rasterizer for triangles processed by PGXP
 *
 * Differences from the regular one:
 * - vertices are placed with a subpixel precision
 * - pixels are sampled in the center, same as in the hardware renderer. For vertices without a fractional part
 *   it covers the same area as sampling the corner of a pixel, but truncated and precise coordinates stay next to each other
 * - attributes might be perspective correct
 */
template <ColorDepth bits, bool isSemiTransparent, bool isGouraudShaded, bool isBlended, bool checkMaskBeforeDraw, bool dithering>
void rasterizePreciseTriangle(gpu::GPU *gpu, const primitive::Triangle &triangle)
{
    constexpr bool isTextured = bits != ColorDepth::NONE;
    constexpr int64_t ONE = 256; // Fixed point is used for coverage, so there are no gaps or overlaps between polygons
    constexpr int64_t HALF = ONE / 2;

    const bool setMaskWhileDrawing = gpu->gp0_e6.setMaskWhileDrawing;
    const auto textureWindow = gpu->gp0_e2;

    // Skip rendering when distance between vertices is bigger than 1023x511
    // Integer coordinates are used, because that is what the game expects
    {
        const auto [minX, maxX] = std::minmax({triangle.v[0].pos.x, triangle.v[1].pos.x, triangle.v[2].pos.x});
        const auto [minY, maxY] = std::minmax({triangle.v[0].pos.y, triangle.v[1].pos.y, triangle.v[2].pos.y});
        if (maxX - minX >= 1024 || maxY - minY >= 512)
            return;
    }

    primitive::Triangle::Vertex v[3] = {triangle.v[0], triangle.v[1], triangle.v[2]};
    int64_t x[3], y[3];
    auto calculatePositions = [&]
    {
        for (int i = 0; i < 3; i++)
        {
            x[i] = v[i].pos.x * ONE + std::lround(v[i].correction.x * ONE);
            y[i] = v[i].pos.y * ONE + std::lround(v[i].correction.y * ONE);
        }
        return (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
    };

    int64_t area = calculatePositions();
    if (area < 0) // Triangle::assureCcw knows only about integer coordinates
    {
        std::swap(v[1], v[2]);
        area = calculatePositions();
    }
    if (area == 0)
        return;

    loadClutCacheIfRequired<bits>(gpu, triangle.clut);

    // First and last pixel with the center inside of the bounding box
    const auto [minX, maxX] = std::minmax({x[0], x[1], x[2]});
    const auto [minY, maxY] = std::minmax({y[0], y[1], y[2]});
    const ivec2 min(                                                          //
        gpu->minDrawingX(static_cast<int>((minX - HALF + ONE - 1) >> 8)),     //
        gpu->minDrawingY(static_cast<int>((minY - HALF + ONE - 1) >> 8))      //
    );
    const ivec2 max(                                                                             //
        std::min(gpu->maxDrawingX(static_cast<int>((maxX - HALF) >> 8)), gpu::VRAM_WIDTH - 1),   //
        std::min(gpu->maxDrawingY(static_cast<int>((maxY - HALF) >> 8)), gpu::VRAM_HEIGHT - 1)   //
    );
    if (min.x > max.x || min.y > max.y)
        return;

    // Edge functions, edge i is on the opposite side of the vertex i
    int64_t row[3];   // Value for the first pixel in the row
    int64_t stepX[3]; // Change per pixel
    int64_t stepY[3];
    int64_t bias[3]; // Fill rule
    for (int i = 0; i < 3; i++)
    {
        const int a = (i + 1) % 3;
        const int b = (i + 2) % 3;
        const int64_t dx = x[b] - x[a];
        const int64_t dy = y[b] - y[a];

        row[i] = dx * (min.y * ONE + HALF - y[a]) - dy * (min.x * ONE + HALF - x[a]);
        stepX[i] = -dy * ONE;
        stepY[i] = dx * ONE;

        const bool isTopLeft = dy < 0 || (dy == 0 && dx > 0);
        bias[i] = isTopLeft ? 0 : -1;
    }

    // Attributes, as a function of the position relative to the min
    struct Plane
    {
        double start = 0, x = 0, y = 0;
        double at(int px, int py) const { return start + x * px + y * py; }
    };
    auto makePlane = [&](double a0, double a1, double a2) -> Plane
    {
        const double a[3] = {a0 / area, a1 / area, a2 / area};
        return {
            row[0] * a[0] + row[1] * a[1] + row[2] * a[2],
            stepX[0] * a[0] + stepX[1] * a[1] + stepX[2] * a[2],
            stepY[0] * a[0] + stepY[1] * a[1] + stepY[2] * a[2],
        };
    };

    // Attribute divided by the depth is linear in the screen space
    const bool isPerspective = v[0].w != v[1].w || v[1].w != v[2].w;
    const bool isColorPerspective = isPerspective && triangle.perspectiveColor;
    const double q[3] = {1.0 / v[0].w, 1.0 / v[1].w, 1.0 / v[2].w};
    const double qc[3] = {isColorPerspective ? q[0] : 1.0, isColorPerspective ? q[1] : 1.0, isColorPerspective ? q[2] : 1.0};

    Plane planeQ, planeU, planeV, planeR, planeG, planeB;
    if (isPerspective)
        planeQ = makePlane(q[0], q[1], q[2]);

    // Prevents reading texels from outside of the polygon because of rounding errors
    int minU = 0, maxU = 0, minV = 0, maxV = 0;
    if constexpr (isTextured)
    {
        const double qt[3] = {isPerspective ? q[0] : 1.0, isPerspective ? q[1] : 1.0, isPerspective ? q[2] : 1.0};
        planeU = makePlane(v[0].uv.x * qt[0], v[1].uv.x * qt[1], v[2].uv.x * qt[2]);
        planeV = makePlane(v[0].uv.y * qt[0], v[1].uv.y * qt[1], v[2].uv.y * qt[2]);
        std::tie(minU, maxU) = std::minmax({v[0].uv.x, v[1].uv.x, v[2].uv.x});
        std::tie(minV, maxV) = std::minmax({v[0].uv.y, v[1].uv.y, v[2].uv.y});
    }
    if constexpr (isGouraudShaded)
    {
        planeR = makePlane(v[0].color.r * qc[0], v[1].color.r * qc[1], v[2].color.r * qc[2]);
        planeG = makePlane(v[0].color.g * qc[0], v[1].color.g * qc[1], v[2].color.g * qc[2]);
        planeB = makePlane(v[0].color.b * qc[0], v[1].color.b * qc[1], v[2].color.b * qc[2]);
    }

    const double EPSILON = 1.0 / 512.0; // Texel boundaries often are exactly in the center of a pixel
    auto toColor = [](double c)
    { return std::clamp(static_cast<int>(c + 0.5), 0, 255); };

    ivec2 p;
    for (p.y = min.y; p.y <= max.y; p.y++)
    {
        int64_t e[3] = {row[0] + bias[0], row[1] + bias[1], row[2] + bias[2]};
        bool wasInside = false;

        for (p.x = min.x; p.x <= max.x; p.x++)
        {
            if ((e[0] | e[1] | e[2]) >= 0)
            {
                wasInside = true;

                const int px = p.x - min.x;
                const int py = p.y - min.y;
                const double depth = isPerspective ? 1.0 / planeQ.at(px, py) : 1.0;

                RGB color;
                if constexpr (isGouraudShaded)
                {
                    const double m = isColorPerspective ? depth : 1.0;
                    color = RGB(toColor(planeR.at(px, py) * m), toColor(planeG.at(px, py) * m), toColor(planeB.at(px, py) * m));
                }

                ivec2 uv(0, 0);
                if constexpr (isTextured)
                {
                    uv.x = std::clamp(static_cast<int>(planeU.at(px, py) * depth + EPSILON), minU, maxU);
                    uv.y = std::clamp(static_cast<int>(planeV.at(px, py) * depth + EPSILON), minV, maxV);
                }

                drawPixel<bits, isSemiTransparent, isGouraudShaded, isBlended, checkMaskBeforeDraw, dithering>(
                    gpu, triangle, p, color, uv, textureWindow, setMaskWhileDrawing);
            }
            else if (wasInside)
            {
                break; // Triangle is convex, there is nothing more in this row
            }

            for (int i : {0, 1, 2})
                e[i] += stepX[i];
        }

        for (int i : {0, 1, 2})
            row[i] += stepY[i];
    }
}

// Generate all permutations of rasterizeTriangle so that compiler can provide optimized versions of the function (no ifs in loop)
using rasterizeTriangle_t = void(gpu::GPU *gpu, const primitive::Triangle &triangle);

#define E(bits, isSemiTransparent, isGouraudShaded, isBlended, checkMaskBit, dithering) \
    &rasterizeTriangle<bitsToDepth<bits>(), isSemiTransparent, isGouraudShaded, isBlended, checkMaskBit, dithering>

/* Kotlin script for lookup array generation:

    fun Iterable<Int>.wrap(f: (Int) -> String): String =
        "{" + joinToString(",", transform = f) + "}"

    fun generateTable(): String =
        setOf(0, 4, 8, 16).wrap { bits ->
        (0..1).wrap { isSemiTransparent ->
        (0..1).wrap { isGouraudShaded ->
        (0..1).wrap { isBlended ->
        (0..1).wrap { checkMaskBit ->
        (0..1).wrap { dithering ->
            "E($bits, $isSemiTransparent, $isGouraudShaded, $isBlended, $checkMaskBit, $dithering)"
        }}}}}}

    generateTable()
*/

static constexpr rasterizeTriangle_t *rasterizeTriangleDispatchTable[4][2][2][2][2][2] = //
    {{{{{{E(0, 0, 0, 0, 0, 0), E(0, 0, 0, 0, 0, 1)}, {E(0, 0, 0, 0, 1, 0), E(0, 0, 0, 0, 1, 1)}},
        {{E(0, 0, 0, 1, 0, 0), E(0, 0, 0, 1, 0, 1)}, {E(0, 0, 0, 1, 1, 0), E(0, 0, 0, 1, 1, 1)}}},
       {{{E(0, 0, 1, 0, 0, 0), E(0, 0, 1, 0, 0, 1)}, {E(0, 0, 1, 0, 1, 0), E(0, 0, 1, 0, 1, 1)}},
        {{E(0, 0, 1, 1, 0, 0), E(0, 0, 1, 1, 0, 1)}, {E(0, 0, 1, 1, 1, 0), E(0, 0, 1, 1, 1, 1)}}}},
      {{{{E(0, 1, 0, 0, 0, 0), E(0, 1, 0, 0, 0, 1)}, {E(0, 1, 0, 0, 1, 0), E(0, 1, 0, 0, 1, 1)}},
        {{E(0, 1, 0, 1, 0, 0), E(0, 1, 0, 1, 0, 1)}, {E(0, 1, 0, 1, 1, 0), E(0, 1, 0, 1, 1, 1)}}},
       {{{E(0, 1, 1, 0, 0, 0), E(0, 1, 1, 0, 0, 1)}, {E(0, 1, 1, 0, 1, 0), E(0, 1, 1, 0, 1, 1)}},
        {{E(0, 1, 1, 1, 0, 0), E(0, 1, 1, 1, 0, 1)}, {E(0, 1, 1, 1, 1, 0), E(0, 1, 1, 1, 1, 1)}}}}},
     {{{{{E(4, 0, 0, 0, 0, 0), E(4, 0, 0, 0, 0, 1)}, {E(4, 0, 0, 0, 1, 0), E(4, 0, 0, 0, 1, 1)}},
        {{E(4, 0, 0, 1, 0, 0), E(4, 0, 0, 1, 0, 1)}, {E(4, 0, 0, 1, 1, 0), E(4, 0, 0, 1, 1, 1)}}},
       {{{E(4, 0, 1, 0, 0, 0), E(4, 0, 1, 0, 0, 1)}, {E(4, 0, 1, 0, 1, 0), E(4, 0, 1, 0, 1, 1)}},
        {{E(4, 0, 1, 1, 0, 0), E(4, 0, 1, 1, 0, 1)}, {E(4, 0, 1, 1, 1, 0), E(4, 0, 1, 1, 1, 1)}}}},
      {{{{E(4, 1, 0, 0, 0, 0), E(4, 1, 0, 0, 0, 1)}, {E(4, 1, 0, 0, 1, 0), E(4, 1, 0, 0, 1, 1)}},
        {{E(4, 1, 0, 1, 0, 0), E(4, 1, 0, 1, 0, 1)}, {E(4, 1, 0, 1, 1, 0), E(4, 1, 0, 1, 1, 1)}}},
       {{{E(4, 1, 1, 0, 0, 0), E(4, 1, 1, 0, 0, 1)}, {E(4, 1, 1, 0, 1, 0), E(4, 1, 1, 0, 1, 1)}},
        {{E(4, 1, 1, 1, 0, 0), E(4, 1, 1, 1, 0, 1)}, {E(4, 1, 1, 1, 1, 0), E(4, 1, 1, 1, 1, 1)}}}}},
     {{{{{E(8, 0, 0, 0, 0, 0), E(8, 0, 0, 0, 0, 1)}, {E(8, 0, 0, 0, 1, 0), E(8, 0, 0, 0, 1, 1)}},
        {{E(8, 0, 0, 1, 0, 0), E(8, 0, 0, 1, 0, 1)}, {E(8, 0, 0, 1, 1, 0), E(8, 0, 0, 1, 1, 1)}}},
       {{{E(8, 0, 1, 0, 0, 0), E(8, 0, 1, 0, 0, 1)}, {E(8, 0, 1, 0, 1, 0), E(8, 0, 1, 0, 1, 1)}},
        {{E(8, 0, 1, 1, 0, 0), E(8, 0, 1, 1, 0, 1)}, {E(8, 0, 1, 1, 1, 0), E(8, 0, 1, 1, 1, 1)}}}},
      {{{{E(8, 1, 0, 0, 0, 0), E(8, 1, 0, 0, 0, 1)}, {E(8, 1, 0, 0, 1, 0), E(8, 1, 0, 0, 1, 1)}},
        {{E(8, 1, 0, 1, 0, 0), E(8, 1, 0, 1, 0, 1)}, {E(8, 1, 0, 1, 1, 0), E(8, 1, 0, 1, 1, 1)}}},
       {{{E(8, 1, 1, 0, 0, 0), E(8, 1, 1, 0, 0, 1)}, {E(8, 1, 1, 0, 1, 0), E(8, 1, 1, 0, 1, 1)}},
        {{E(8, 1, 1, 1, 0, 0), E(8, 1, 1, 1, 0, 1)}, {E(8, 1, 1, 1, 1, 0), E(8, 1, 1, 1, 1, 1)}}}}},
     {{{{{E(16, 0, 0, 0, 0, 0), E(16, 0, 0, 0, 0, 1)}, {E(16, 0, 0, 0, 1, 0), E(16, 0, 0, 0, 1, 1)}},
        {{E(16, 0, 0, 1, 0, 0), E(16, 0, 0, 1, 0, 1)}, {E(16, 0, 0, 1, 1, 0), E(16, 0, 0, 1, 1, 1)}}},
       {{{E(16, 0, 1, 0, 0, 0), E(16, 0, 1, 0, 0, 1)}, {E(16, 0, 1, 0, 1, 0), E(16, 0, 1, 0, 1, 1)}},
        {{E(16, 0, 1, 1, 0, 0), E(16, 0, 1, 1, 0, 1)}, {E(16, 0, 1, 1, 1, 0), E(16, 0, 1, 1, 1, 1)}}}},
      {{{{E(16, 1, 0, 0, 0, 0), E(16, 1, 0, 0, 0, 1)}, {E(16, 1, 0, 0, 1, 0), E(16, 1, 0, 0, 1, 1)}},
        {{E(16, 1, 0, 1, 0, 0), E(16, 1, 0, 1, 0, 1)}, {E(16, 1, 0, 1, 1, 0), E(16, 1, 0, 1, 1, 1)}}},
       {{{E(16, 1, 1, 0, 0, 0), E(16, 1, 1, 0, 0, 1)}, {E(16, 1, 1, 0, 1, 0), E(16, 1, 1, 0, 1, 1)}},
        {{E(16, 1, 1, 1, 0, 0), E(16, 1, 1, 1, 0, 1)}, {E(16, 1, 1, 1, 1, 0), E(16, 1, 1, 1, 1, 1)}}}}}};
#undef E

// Same for the rasterizePreciseTriangle, index is a combination of all parameters
template <size_t... I>
static constexpr std::array<rasterizeTriangle_t *, sizeof...(I)> generatePreciseDispatchTable(std::index_sequence<I...>)
{
    return {&rasterizePreciseTriangle<static_cast<ColorDepth>(I >> 5), (I & 16) != 0, (I & 8) != 0, (I & 4) != 0, (I & 2) != 0, (I & 1) != 0>...};
}
static constexpr auto rasterizePreciseTriangleDispatchTable = generatePreciseDispatchTable(std::make_index_sequence<4 * 32>());

void Render::drawTriangle(gpu::GPU *gpu, const primitive::Triangle &triangle)
{
    auto bits = (int)bitsToDepth(triangle.bits);
    auto isSemiTransparent = triangle.isSemiTransparent;
    auto isGouraudShaded = triangle.gouraudShading;
    auto isBlended = !triangle.isRawTexture;
    auto checkMaskBit = gpu->gp0_e6.checkMaskBeforeDraw;
    auto dithering = gpu->gp0_e1.dither24to15;

    if (triangle.isPrecise)
    {
        const int index = bits << 5 | isSemiTransparent << 4 | isGouraudShaded << 3 | isBlended << 2 | (checkMaskBit ? 2 : 0) | (dithering ? 1 : 0);
        rasterizePreciseTriangleDispatchTable[index](gpu, triangle);
        return;
    }

    auto rasterize = rasterizeTriangleDispatchTable[bits][isSemiTransparent][isGouraudShaded][isBlended][checkMaskBit][dithering];

    rasterize(gpu, triangle);
}