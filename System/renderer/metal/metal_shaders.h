#pragma once

// Shaders are kept as a string, so the application doesn't have to compile and bundle .metallib file
static const char *const metalShaders = R"METAL(
#include <metal_stdlib>
using namespace metal;

// ---- Structures shared with metal_renderer.mm

// Has to match gpu::Vertex
struct Vertex {
    packed_float2 position;
    packed_int3 color;
    packed_int2 texcoord;
    int bitcount;
    packed_int2 clut;
    packed_int2 texpage;
    uint flags;
    uint textureWindow;
    uint maskSettings;
    float depth;  // PGXP, 1.0 if not used
};

struct RenderUniforms {
    float2 displayAreaPos;
    float2 displayAreaSize;
    uint affineColor;
};

struct BlitUniforms {
    float2 rectPos;   // Of the picture, in the normalized device coordinates (left top corner)
    float2 rectSize;
    float2 visibleX;  // Part of the picture that is visible
    float2 visibleY;
    float offsetX;
    uint mode;
    int2 displayPos;  // In VRAM
    int2 displaySize;
};

constant uint FLAG_SEMI_TRANSPARENCY = 1u << 0u;
constant uint FLAG_RAW_TEXTURE = 1u << 1u;
constant uint FLAG_GOURAUD_SHADING = 1u << 3u;

constant uint TEXELS_ALL = 0u;
constant uint TEXELS_OPAQUE = 1u;
constant uint TEXELS_SEMI_TRANSPARENT = 2u;

constant uint BLIT_RENDERED = 0u;
constant uint BLIT_VRAM_15BIT = 1u;
constant uint BLIT_VRAM_24BIT = 2u;

typedef texture2d<ushort, access::read> VramTexture;

// ---- PS1 GPU simulation

struct RenderVarying {
    float4 position [[position]];
    float4 color;  // xyz - color, w - 1 or depth if affine shading is used
    float2 texcoord;
    float3 flatColor [[flat]];
    int2 clut [[flat]];
    int2 texpage [[flat]];
    uint bitcount [[flat]];
    uint flags [[flat]];
    uint textureWindow [[flat]];
};

vertex RenderVarying renderVertex(uint id [[vertex_id]],
                                  const device Vertex *vertices [[buffer(0)]],
                                  constant RenderUniforms &uniforms [[buffer(1)]]) {
    const device Vertex &v = vertices[id];
    float3 color = float3(int3(v.color)) / 255.0f;
    float2 pos = (float2(v.position) - uniforms.displayAreaPos) / uniforms.displayAreaSize;

    RenderVarying out;
    // Position is already projected, w is there only to enable perspective correct interpolation
    float2 ndc = float2(pos.x * 2.0f - 1.0f, 1.0f - pos.y * 2.0f);
    out.position = float4(ndc.x * v.depth, ndc.y * v.depth, 0.0f, v.depth);
    // Multiply by the depth to cancel out perspective correct interpolation in the fragment shader
    out.color = uniforms.affineColor != 0u ? float4(color * v.depth, v.depth) : float4(color, 1.0f);
    out.texcoord = float2(int2(v.texcoord));
    out.flatColor = color;
    out.clut = int2(v.clut);
    out.texpage = int2(v.texpage);
    out.bitcount = uint(v.bitcount);
    out.flags = v.flags;
    out.textureWindow = v.textureWindow;
    return out;
}

static uint readVram(VramTexture vram, int x, int y) { return uint(vram.read(uint2(uint(x) & 1023u, uint(y) & 511u)).r); }

static float3 unpackColor(uint c) { return float3(float(c & 31u), float((c >> 5u) & 31u), float((c >> 10u) & 31u)) / 31.0f; }

static uint readTexel(VramTexture vram, RenderVarying in) {
    uint u = uint(in.texcoord.x) & 255u;
    uint v = uint(in.texcoord.y) & 255u;

    uint maskU = (in.textureWindow & 31u) * 8u;
    uint maskV = ((in.textureWindow >> 5u) & 31u) * 8u;
    uint offsetU = ((in.textureWindow >> 10u) & 31u) * 8u;
    uint offsetV = ((in.textureWindow >> 15u) & 31u) * 8u;
    u = (u & ~maskU) | (offsetU & maskU);
    v = (v & ~maskV) | (offsetV & maskV);

    int x = in.texpage.x;
    int y = in.texpage.y + int(v);
    if (in.bitcount == 4u) {
        uint index = (readVram(vram, x + int(u / 4u), y) >> ((u & 3u) * 4u)) & 15u;
        return readVram(vram, in.clut.x + int(index), in.clut.y);
    }
    if (in.bitcount == 8u) {
        uint index = (readVram(vram, x + int(u / 2u), y) >> ((u & 1u) * 8u)) & 255u;
        return readVram(vram, in.clut.x + int(index), in.clut.y);
    }
    return readVram(vram, x + int(u), y);
}

// Blending is configured to: output.rgb +- framebuffer.rgb * output.a
fragment float4 renderFragment(RenderVarying in [[stage_in]],
                               VramTexture vram [[texture(0)]],
                               constant uint &texels [[buffer(0)]]) {
    float3 gouraud = in.color.xyz / in.color.w;
    bool isTextured = in.bitcount != 0u;
    bool isSemiTransparent = (in.flags & FLAG_SEMI_TRANSPARENCY) != 0u;
    float3 color = gouraud;

    if (isTextured) {
        uint texel = readTexel(vram, in);
        if (texel == 0u) discard_fragment();

        // Highest bit decides if the texel is semi transparent
        isSemiTransparent = isSemiTransparent && (texel & 0x8000u) != 0u;
        color = unpackColor(texel);

        if ((in.flags & FLAG_RAW_TEXTURE) == 0u) {
            float3 brightness = (in.flags & FLAG_GOURAUD_SHADING) != 0u ? gouraud : in.flatColor;
            color = clamp(color * brightness * (255.0f / 128.0f), 0.0f, 1.0f);
        }
    }

    if (texels == TEXELS_OPAQUE && isSemiTransparent) discard_fragment();
    if (texels == TEXELS_SEMI_TRANSPARENT && !isSemiTransparent) discard_fragment();
    if (!isSemiTransparent) return float4(color, 0.0f);

    uint mode = (in.flags >> 5u) & 3u;
    if (mode == 0u) return float4(color * 0.5f, 0.5f);   // B/2 + F/2
    if (mode == 3u) return float4(color * 0.25f, 1.0f);  // B + F/4
    return float4(color, 1.0f);                          // B + F, B - F
}

// ---- Drawing the picture on the screen

struct BlitVarying {
    float4 position [[position]];
    float2 pos;  // Relative to the picture
};

vertex BlitVarying blitVertex(uint id [[vertex_id]], constant BlitUniforms &uniforms [[buffer(0)]]) {
    float2 pos = float2(float(id & 1u), float(id >> 1u));
    BlitVarying out;
    out.position = float4(uniforms.rectPos.x + pos.x * uniforms.rectSize.x, uniforms.rectPos.y - pos.y * uniforms.rectSize.y, 0.0f, 1.0f);
    out.pos = pos;
    return out;
}

fragment float4 blitFragment(BlitVarying in [[stage_in]],
                             constant BlitUniforms &uniforms [[buffer(0)]],
                             texture2d<float> rendered [[texture(0)]],
                             VramTexture vram [[texture(1)]]) {
    float2 visible = float2(in.pos.x + uniforms.offsetX, in.pos.y);
    if (visible.x < uniforms.visibleX.x || visible.x >= uniforms.visibleX.y || visible.y < uniforms.visibleY.x || visible.y >= uniforms.visibleY.y) {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }

    if (uniforms.mode == BLIT_RENDERED) {
        constexpr sampler linearSampler(filter::linear, address::clamp_to_edge);
        return float4(rendered.sample(linearSampler, in.pos).rgb, 1.0f);
    }

    int x = int(in.pos.x * float(uniforms.displaySize.x));
    int y = uniforms.displayPos.y + int(in.pos.y * float(uniforms.displaySize.y));
    if (uniforms.mode == BLIT_VRAM_24BIT) {
        // 3 bytes per pixel, might start in the middle of a halfword
        int offset = x * 3;
        uint low = readVram(vram, uniforms.displayPos.x + offset / 2, y);
        uint high = readVram(vram, uniforms.displayPos.x + offset / 2 + 1, y);
        uint c = (low | (high << 16u)) >> ((uint(offset) & 1u) * 8u);
        return float4(float(c & 255u) / 255.0f, float((c >> 8u) & 255u) / 255.0f, float((c >> 16u) & 255u) / 255.0f, 1.0f);
    }
    return float4(unpackColor(readVram(vram, uniforms.displayPos.x + x, y)), 1.0f);
}
)METAL";
