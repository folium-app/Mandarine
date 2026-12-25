#include <TargetConditionals.h>

#if TARGET_OS_IPHONE

#include "avocado/config.h"
#include "avocado/device/gpu/gpu.h"
#include "avocado/renderer/metal/metal_renderer.h"

#else

#include "config.h"
#include "device/gpu/gpu.h"
#include "renderer/metal/metal_renderer.h"

#endif // TARGET_OS_IPHONE

#include "metal_shaders.h"

#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#include <fmt/core.h>
#include <simd/simd.h>

#if !__has_feature(objc_arc)
#error "This file has to be compiled with ARC enabled (-fobjc-arc)"
#endif

namespace
{
    // See Vertex in metal_shaders.h
    static_assert(std::is_standard_layout_v<gpu::Vertex>);
    static_assert(sizeof(gpu::Vertex) == 64);
    static_assert(offsetof(gpu::Vertex, color) == 8);
    static_assert(offsetof(gpu::Vertex, texcoord) == 20);
    static_assert(offsetof(gpu::Vertex, clut) == 32);
    static_assert(offsetof(gpu::Vertex, flags) == 48);
    static_assert(offsetof(gpu::Vertex, textureWindow) == 52);
    static_assert(offsetof(gpu::Vertex, w) == 60);

    struct RenderUniforms
    {
        simd_float2 displayAreaPos;
        simd_float2 displayAreaSize;
        uint32_t affineColor;
    };

    struct BlitUniforms
    {
        simd_float2 rectPos;
        simd_float2 rectSize;
        simd_float2 visibleX;
        simd_float2 visibleY;
        float offsetX;
        uint32_t mode;
        simd_int2 displayPos;
        simd_int2 displaySize;
    };

    enum Texels : uint32_t
    {
        TexelsAll,
        TexelsOpaque,
        TexelsSemiTransparent
    };

    enum BlitMode : uint32_t
    {
        BlitRendered,
        BlitVram15bit,
        BlitVram24bit
    };

    enum Blending
    {
        BlendingOpaque,
        BlendingAdd,
        BlendingSubtract,
        BlendingCount
    };

    const NSUInteger FRAMES_IN_FLIGHT = 3;
    const NSUInteger VRAM_BYTES_PER_ROW = gpu::VRAM_WIDTH * sizeof(uint16_t);
    const NSUInteger VRAM_BYTES = VRAM_BYTES_PER_ROW * gpu::VRAM_HEIGHT;
    const int COUNT = 3; // Vertices per triangle
} // namespace

struct MetalRenderer::Impl
{
    CAMetalLayer *layer = nil;
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;

    id<MTLRenderPipelineState> renderPipelines[BlendingCount] = {};
    id<MTLRenderPipelineState> blitPipeline = nil;

    // Written by the CPU, there is one for every frame that might be still processed by the GPU
    id<MTLBuffer> vertexBuffers[FRAMES_IN_FLIGHT] = {};
    id<MTLBuffer> vramBuffers[FRAMES_IN_FLIGHT] = {};
    NSUInteger frame = 0;
    dispatch_semaphore_t semaphore = nil;

    id<MTLTexture> vramTexture = nil;
    id<MTLTexture> renderTexture = nil; // Content is preserved between frames
    bool clearRenderTexture = true;
    simd_float2 lastDisplayPos = {0.f, 0.f};

    bool valid = false;

    bool setup(MTKView *view);
    bool createPipelines(MTLPixelFormat viewFormat);
    bool resizeRenderTexture();
    id<MTLBuffer> uploadVertices(const std::vector<gpu::Vertex> &vertices);
    void renderVertices(id<MTLCommandBuffer> commands, gpu::GPU *gpu);
    void blit(id<MTLCommandBuffer> commands, id<MTLTexture> target, gpu::GPU *gpu, BlitMode mode);
    void render(gpu::GPU *gpu);
};

bool MetalRenderer::Impl::setup(MTKView *view)
{
    if (view == nil)
        return false;

    if (view.device == nil)
        view.device = MTLCreateSystemDefaultDevice();
    device = view.device;
    if (device == nil)
    {
        fmt::print("[Metal] Metal is not supported on this device\n");
        return false;
    }

    view.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
    view.depthStencilPixelFormat = MTLPixelFormatInvalid;
    view.sampleCount = 1;

    // View gives the next drawable only inside of its own draw method, ask the layer to not depend on that
    layer = (CAMetalLayer *)view.layer;

    queue = [device newCommandQueue];
    if (queue == nil || !createPipelines(view.colorPixelFormat))
        return false;

    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Uint
                                                                                          width:gpu::VRAM_WIDTH
                                                                                         height:gpu::VRAM_HEIGHT
                                                                                      mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModePrivate;
    vramTexture = [device newTextureWithDescriptor:descriptor];
    if (vramTexture == nil)
        return false;

    for (auto &buffer : vramBuffers)
    {
        buffer = [device newBufferWithLength:VRAM_BYTES options:MTLResourceStorageModeShared];
        if (buffer == nil)
            return false;
    }

    // Starts from 0, because it's not allowed to destroy a semaphore with a value lower than the initial one
    semaphore = dispatch_semaphore_create(0);
    for (NSUInteger i = 0; i < FRAMES_IN_FLIGHT; i++)
        dispatch_semaphore_signal(semaphore);

    return resizeRenderTexture();
}

bool MetalRenderer::Impl::createPipelines(MTLPixelFormat viewFormat)
{
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:metalShaders] options:nil error:&error];
    if (library == nil)
    {
        fmt::print("[Metal] Cannot compile shaders: {}\n", error.localizedDescription.UTF8String);
        return false;
    }

    auto createPipeline = [&](NSString *vertexName, NSString *fragmentName, MTLPixelFormat format, Blending blending) -> id<MTLRenderPipelineState>
    {
        MTLRenderPipelineDescriptor *descriptor = [[MTLRenderPipelineDescriptor alloc] init];
        descriptor.vertexFunction = [library newFunctionWithName:vertexName];
        descriptor.fragmentFunction = [library newFunctionWithName:fragmentName];

        MTLRenderPipelineColorAttachmentDescriptor *attachment = descriptor.colorAttachments[0];
        attachment.pixelFormat = format;
        if (blending != BlendingOpaque)
        {
            // Shader returns factor for the background in the alpha channel
            attachment.blendingEnabled = YES;
            attachment.rgbBlendOperation = blending == BlendingSubtract ? MTLBlendOperationReverseSubtract : MTLBlendOperationAdd;
            attachment.sourceRGBBlendFactor = MTLBlendFactorOne;
            attachment.destinationRGBBlendFactor = MTLBlendFactorSourceAlpha;
            attachment.alphaBlendOperation = MTLBlendOperationAdd;
            attachment.sourceAlphaBlendFactor = MTLBlendFactorOne;
            attachment.destinationAlphaBlendFactor = MTLBlendFactorZero;
        }

        NSError *pipelineError = nil;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&pipelineError];
        if (pipeline == nil)
        {
            fmt::print("[Metal] Cannot create {} pipeline: {}\n", vertexName.UTF8String, pipelineError.localizedDescription.UTF8String);
        }
        return pipeline;
    };

    for (int i = 0; i < BlendingCount; i++)
    {
        renderPipelines[i] = createPipeline(@"renderVertex", @"renderFragment", MTLPixelFormatRGBA8Unorm, static_cast<Blending>(i));
        if (renderPipelines[i] == nil)
            return false;
    }
    blitPipeline = createPipeline(@"blitVertex", @"blitFragment", viewFormat, BlendingOpaque);
    return blitPipeline != nil;
}

// Follows internal resolution from the config
bool MetalRenderer::Impl::resizeRenderTexture()
{
    const NSUInteger MAX_SIZE = 8192; // Supported by every device
    const auto &resolution = config.options.graphics.resolution;
    const NSUInteger width = std::clamp<NSUInteger>(resolution.width, 1, MAX_SIZE);
    const NSUInteger height = std::clamp<NSUInteger>(resolution.height, 1, MAX_SIZE);

    if (renderTexture != nil && renderTexture.width == width && renderTexture.height == height)
        return true;

    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:width
                                                                                         height:height
                                                                                      mipmapped:NO];
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
    if (texture == nil)
    {
        fmt::print("[Metal] Cannot create {}x{} render texture\n", static_cast<int>(width), static_cast<int>(height));
        return renderTexture != nil; // Keep the old one
    }
    renderTexture = texture;
    clearRenderTexture = true;
    return true;
}

id<MTLBuffer> MetalRenderer::Impl::uploadVertices(const std::vector<gpu::Vertex> &vertices)
{
    const NSUInteger size = vertices.size() * sizeof(gpu::Vertex);
    __strong id<MTLBuffer> &buffer = vertexBuffers[frame];
    if (buffer == nil || buffer.length < size)
    {
        // Leave some space to not do it every frame
        const NSUInteger length = std::max<NSUInteger>(size * 2, 10000 * sizeof(gpu::Vertex));
        buffer = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
        if (buffer == nil)
            return nil;
    }
    std::memcpy(buffer.contents, vertices.data(), size);
    return buffer;
}

void MetalRenderer::Impl::renderVertices(id<MTLCommandBuffer> commands, gpu::GPU *gpu)
{
    const auto &vertices = gpu->vertices;
    id<MTLBuffer> buffer = vertices.empty() ? nil : uploadVertices(vertices);
    if (buffer == nil && !clearRenderTexture)
        return;

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = renderTexture;
    pass.colorAttachments[0].loadAction = clearRenderTexture ? MTLLoadActionClear : MTLLoadActionLoad;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (encoder == nil)
        return;
    clearRenderTexture = false;

    if (buffer != nil)
    {
        // Primitives were drawn to the buffer that is going to be displayed in the next frame
        RenderUniforms uniforms{};
        uniforms.displayAreaPos = lastDisplayPos;
        uniforms.displayAreaSize = simd_make_float2(gpu->gp1_08.getHorizontalResoulution(), gpu->gp1_08.getVerticalResoulution());
        uniforms.affineColor = !config.options.graphics.pgxp.colorCorrection;

        [encoder setVertexBuffer:buffer offset:0 atIndex:0];
        [encoder setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
        [encoder setFragmentTexture:vramTexture atIndex:0];

        int currentBlending = -1;
        int currentTexels = -1;
        auto draw = [&](size_t start, size_t count, Blending blending, Texels texels)
        {
            if (currentBlending != blending)
            {
                currentBlending = blending;
                [encoder setRenderPipelineState:renderPipelines[blending]];
            }
            if (currentTexels != static_cast<int>(texels))
            {
                currentTexels = static_cast<int>(texels);
                const uint32_t value = texels;
                [encoder setFragmentBytes:&value length:sizeof(value) atIndex:0];
            }
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:start vertexCount:count];
        };

        // Consecutive triangles with the same blending are drawn together
        size_t batchStart = 0;
        size_t batchCount = 0;
        Blending batchBlending = BlendingOpaque;
        auto flush = [&]
        {
            if (batchCount > 0)
                draw(batchStart, batchCount, batchBlending, TexelsAll);
            batchCount = 0;
        };

        for (size_t i = 0; i + COUNT <= vertices.size(); i += COUNT)
        {
            // Skip rendering when distance between vertices is bigger than 1023x511
            bool skipRender = false;
            for (int j = 0; j < COUNT; j++)
            {
                const auto &v0 = vertices[i + j];
                const auto &v1 = vertices[i + (j + 1) % COUNT];
                if (std::abs(v0.position[0] - v1.position[0]) >= 1024.f || std::abs(v0.position[1] - v1.position[1]) >= 512.f)
                    skipRender = true;
            }
            if (skipRender)
            {
                flush();
                continue;
            }

            const auto &v = vertices[i];
            Blending blending = BlendingOpaque;
            if (v.flags & gpu::Vertex::SemiTransparency)
            {
                const auto transparency = static_cast<gpu::SemiTransparency>((v.flags >> 5) & 3);
                blending = transparency == gpu::SemiTransparency::BminusF ? BlendingSubtract : BlendingAdd;

                if (blending == BlendingSubtract && v.bitcount != 0)
                {
                    // Opaque and semi transparent texels need different blending operations
                    flush();
                    draw(i, COUNT, BlendingOpaque, TexelsOpaque);
                    draw(i, COUNT, BlendingSubtract, TexelsSemiTransparent);
                    continue;
                }
            }

            if (batchCount > 0 && blending != batchBlending)
                flush();
            if (batchCount == 0)
            {
                batchStart = i;
                batchBlending = blending;
            }
            batchCount += COUNT;
        }
        flush();
    }
    [encoder endEncoding];
}

void MetalRenderer::Impl::blit(id<MTLCommandBuffer> commands, id<MTLTexture> target, gpu::GPU *gpu, BlitMode mode)
{
    const float width = target.width;
    const float height = target.height;
    const float aspect = config.options.graphics.widescreen ? 16.f / 9.f : 4.f / 3.f;

    // Fit the picture in the view
    float w = width;
    float h = height;
    if (width > height * aspect)
        w = std::floor(height * aspect);
    else
        h = std::floor(width / aspect);
    float x = std::floor((width - w) / 2.f);
    const float y = std::floor((height - h) / 2.f);

    const float horizontalResolution = gpu->gp1_08.getHorizontalResoulution();
    const float verticalResolution = gpu->isNtsc() ? 240 : 256;
    const int cyclesPerPixel = std::ceil(640 * 4 / horizontalResolution);
    const float displayOffsetX = (gpu->displayRangeX1 - 0x260) / cyclesPerPixel / horizontalResolution;

    // Move display to the right by offset
    x += std::trunc(displayOffsetX * w);

    BlitUniforms uniforms{};
    uniforms.rectPos = simd_make_float2(x / width * 2.f - 1.f, 1.f - y / height * 2.f);
    uniforms.rectSize = simd_make_float2(w / width * 2.f, h / height * 2.f);
    uniforms.visibleX = simd_make_float2(0.f, (gpu->displayRangeX2 - gpu->displayRangeX1) / cyclesPerPixel / horizontalResolution);
    uniforms.visibleY = simd_make_float2(0.f, (gpu->displayRangeY2 - gpu->displayRangeY1) / verticalResolution);
    uniforms.offsetX = displayOffsetX;
    uniforms.mode = mode;
    uniforms.displayPos = simd_make_int2(gpu->displayAreaStartX, gpu->displayAreaStartY);
    uniforms.displaySize = simd_make_int2(gpu->gp1_08.getHorizontalResoulution(), gpu->gp1_08.getVerticalResoulution());

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (encoder == nil)
        return;
    if (!gpu->displayDisable)
    {
        [encoder setRenderPipelineState:blitPipeline];
        [encoder setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:0];
        [encoder setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:0];
        [encoder setFragmentTexture:renderTexture atIndex:0];
        [encoder setFragmentTexture:vramTexture atIndex:1];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    [encoder endEncoding];
}

void MetalRenderer::Impl::render(gpu::GPU *gpu)
{
    resizeRenderTexture();
#if TARGET_OS_OSX
    if (layer.displaySyncEnabled != config.options.graphics.vsync)
        layer.displaySyncEnabled = config.options.graphics.vsync;
#endif

    dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
    frame = (frame + 1) % FRAMES_IN_FLIGHT;

    id<MTLCommandBuffer> commands = [queue commandBuffer];
    if (commands == nil)
    {
        dispatch_semaphore_signal(semaphore);
        return;
    }
    dispatch_semaphore_t frameSemaphore = semaphore; // Renderer might be already destroyed when the handler is called
    [commands addCompletedHandler:^(id<MTLCommandBuffer>) {
        dispatch_semaphore_signal(frameSemaphore);
    }];

    std::memcpy(vramBuffers[frame].contents, gpu->vram.data(), VRAM_BYTES);
    id<MTLBlitCommandEncoder> upload = [commands blitCommandEncoder];
    [upload copyFromBuffer:vramBuffers[frame]
               sourceOffset:0
          sourceBytesPerRow:VRAM_BYTES_PER_ROW
        sourceBytesPerImage:VRAM_BYTES
                 sourceSize:MTLSizeMake(gpu::VRAM_WIDTH, gpu::VRAM_HEIGHT, 1)
                  toTexture:vramTexture
           destinationSlice:0
           destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
    [upload endEncoding];

    BlitMode mode = BlitVram15bit;
    if (gpu->gp1_08.colorDepth == gpu::GP1_08::ColorDepth::bit24)
    {
        mode = BlitVram24bit; // Movies are never drawn using primitives
    }
    else if (config.options.graphics.renderingMode & RenderingMode::hardware)
    {
        mode = BlitRendered;
        renderVertices(commands, gpu);
    }
    lastDisplayPos = simd_make_float2(gpu->displayAreaStartX, gpu->displayAreaStartY);
    gpu->clear();

    // Drawables are a limited resource, take it as late as possible. Not available if the view isn't visible
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (drawable != nil)
    {
        blit(commands, drawable.texture, gpu, mode);
        [commands presentDrawable:drawable];
    }
    [commands commit];
}

MetalRenderer::MetalRenderer(void *view) : impl(std::make_unique<Impl>())
{
    @autoreleasepool
    {
        impl->valid = impl->setup((__bridge MTKView *)view);
    }
}

MetalRenderer::~MetalRenderer() = default;

bool MetalRenderer::isValid() const { return impl->valid; }

void MetalRenderer::render(gpu::GPU *gpu)
{
    if (!impl->valid || gpu == nullptr)
        return;

    // Called every frame, possibly from a thread without an autorelease pool
    @autoreleasepool
    {
        impl->render(gpu);
    }
}
