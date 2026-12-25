#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/device/gpu/render/dither.h"
#include "avocado/device/gpu/render/render.h"
#include "avocado/utils/macros.h"

#else

#include "device/gpu/render/dither.h"
#include "device/gpu/render/render.h"
#include "utils/macros.h"

#endif // TARGET_OS_IPHONE

#include <algorithm>
#include <cmath>

#undef VRAM
#define VRAM ((uint16_t (*)[gpu::VRAM_WIDTH])gpu->vram.data())

void Render::drawLine(gpu::GPU *gpu, const primitive::Line &line)
{
    const auto transparency = gpu->gp0_e1.semiTransparency;
    const bool checkMaskBeforeDraw = gpu->gp0_e6.checkMaskBeforeDraw;
    const bool setMaskWhileDrawing = gpu->gp0_e6.setMaskWhileDrawing;
    const bool dithering = gpu->gp0_e1.dither24to15;

    int x0 = line.pos[0].x;
    int y0 = line.pos[0].y;
    int x1 = line.pos[1].x;
    int y1 = line.pos[1].y;
    RGB c0 = line.color[0];
    RGB c1 = line.color[1];

    // TODO: Clip line in drawRectangle

    // Skip rendering when distance between vertices is bigger than 1023x511
    if (abs(x0 - x1) >= 1024)
        return;
    if (abs(y0 - y1) >= 512)
        return;

    bool steep = false;
    if (std::abs(x0 - x1) < std::abs(y0 - y1))
    {
        std::swap(x0, y0);
        std::swap(x1, y1);
        steep = true;
    }
    if (x0 > x1)
    {
        std::swap(x0, x1);
        std::swap(y0, y1);
        std::swap(c0, c1);
    }

    int dx = x1 - x0;
    int dy = y1 - y0;
    int derror = std::abs(dy) * 2;
    int error = !steep;
    int y = y0;

    float length = sqrtf(powf(x1 - x0, 2) + powf(y1 - y0, 2));
    if (length == 0)
    {
        length = 1.f; // Prevent NaN in getColor
    }

    // TODO: Precalculate color stepping
    auto getColor = [&](int x, int y) -> RGB
    {
        if (!line.gouraudShading)
        {
            return c0;
        }
        float relPos = sqrtf(powf(x0 - x, 2) + powf(y0 - y, 2));

        float progress = relPos / length;

        return c0 * (1.f - progress) + c1 * progress;
    };

    auto putPixel = [&](int x, int y, RGB fullColor)
    {
        PSXColor bg = VRAM[y][x];
        if (unlikely(checkMaskBeforeDraw))
        {
            if (bg.k)
                return;
        }

        PSXColor c(fullColor.r, fullColor.g, fullColor.b);
        if (dithering)
        {
            c = PSXColor(                               //
                ditherLUT[y & 3u][x & 3u][fullColor.r], //
                ditherLUT[y & 3u][x & 3u][fullColor.g], //
                ditherLUT[y & 3u][x & 3u][fullColor.b]  //
            );
        }

        if (line.isSemiTransparent)
        {
            c = PSXColor::blend(bg, c, transparency);
        }

        c.k |= setMaskWhileDrawing;

        VRAM[y][x] = c.raw;
    };

    if (line.isPrecise)
    {
        // PGXP - same as below, but endpoints are placed with a subpixel precision
        vec2 a = vec2(line.pos[0]) + line.correction[0];
        vec2 b = vec2(line.pos[1]) + line.correction[1];
        const bool isSteep = std::abs(a.x - b.x) < std::abs(a.y - b.y);
        if (isSteep)
        {
            std::swap(a.x, a.y);
            std::swap(b.x, b.y);
        }
        c0 = line.color[0];
        c1 = line.color[1];
        if (a.x > b.x)
        {
            std::swap(a, b);
            std::swap(c0, c1);
        }

        const float lineLength = b.x - a.x;
        const int last = static_cast<int>(std::floor(b.x));
        for (int major = static_cast<int>(std::floor(a.x)); major <= last; major++)
        {
            // Position of the pixel center on the line
            const float progress = lineLength > 0.f ? std::clamp((major + 0.5f - a.x) / lineLength, 0.f, 1.f) : 0.f;
            const int minor = static_cast<int>(std::floor(a.y + (b.y - a.y) * progress));
            const ivec2 p = isSteep ? ivec2(minor, major) : ivec2(major, minor);

            if (gpu->insideDrawingArea(p.x, p.y))
                putPixel(p.x, p.y, line.gouraudShading ? c0 * (1.f - progress) + c1 * progress : c0);
        }
        return;
    }

    for (int x = x0; x <= x1; x++)
    {
        if (steep)
        {
            // TODO: Remove insideDrawingArea calls
            if (gpu->insideDrawingArea(y, x))
                putPixel(y, x, getColor(x, y));
        }
        else
        {
            if (gpu->insideDrawingArea(x, y))
                putPixel(x, y, getColor(x, y));
        }
        error += derror;
        if (error > dx)
        {
            y += (y1 > y0 ? 1 : -1);
            error -= dx * 2;
        }
    }
}
