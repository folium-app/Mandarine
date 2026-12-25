#pragma once

#include <memory>

#ifdef __OBJC__
@class MTKView;
#endif

namespace gpu
{
    class GPU;
}

/**
 * Metal renderer for macOS, iOS and iPadOS. Counterpart of the OpenGL class, supports the same config.options.graphics settings
 * (rendering mode, internal resolution, widescreen, vsync, PGXP) and follows their changes automatically.
 *
 * The only thing it needs is a view:
 *
 *     MetalRenderer renderer(view);     // Once, on the main thread
 *
 *     sys->emulateFrame();              // Every frame
 *     renderer.render(sys->gpu.get());
 *
 * There are no other files or resources to add to the application, shaders are compiled at runtime.
 *
 * View is configured by the constructor (device, if it doesn't have any, and pixel format). It doesn't matter who drives the
 * rendering - render might be called from the drawInMTKView of the view delegate, CADisplayLink or a separate emulation
 * thread, as long as it isn't called by multiple threads at once. Size and rotation changes are handled by the view.
 *
 * This header might be included in regular C++ files.
 */
class MetalRenderer
{
public:
#ifdef __OBJC__
    explicit MetalRenderer(MTKView *view) : MetalRenderer((__bridge void *)view) {}
#endif
    explicit MetalRenderer(void *view); // MTKView *, for C++ code
    ~MetalRenderer();
    MetalRenderer(const MetalRenderer &) = delete;
    MetalRenderer &operator=(const MetalRenderer &) = delete;

    // False if Metal is not available, render does nothing in such case
    bool isValid() const;

    // Draws a frame and presents it in the view. Takes all primitives from the GPU, so there is no need to call gpu->clear()
    void render(gpu::GPU *gpu);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
