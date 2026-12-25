#pragma once

#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/device/controller/controller_type.h"
#include "avocado/device/gpu/rendering_mode.h"
#include "avocado/utils/event.h"

#else

#include "device/controller/controller_type.h"
#include "device/gpu/rendering_mode.h"
#include "utils/event.h"

#endif // TARGET_OS_IPHONE

#include <string>
#include <unordered_map>

namespace avocado
{
    extern std::string PATH_DATA; // Read-only directory, distributed with emulator
    extern std::string PATH_USER; // Writable directory for storing saves, config, etc

    inline std::string assetsPath(const char *file = "") { return PATH_DATA + "assets/" + file; }
    inline std::string shaderPath(const char *file = "") { return PATH_DATA + "shader/" + file; }
    inline std::string biosPath() { return PATH_USER + "bios/"; }
    inline std::string statePath(const char *file = "") { return PATH_USER + "state/" + file; }
    inline std::string memoryPath(const char *file = "") { return PATH_USER + "memory/" + file; }
    inline std::string isoPath(const char *file = "") { return PATH_USER + "iso/" + file; }
}; // namespace avocado

using KeyBindings = std::unordered_map<std::string, std::string>;

namespace DefaultKeyBindings
{
    KeyBindings none();
    KeyBindings keyboard_wadx();
    KeyBindings keyboard_numpad();
    KeyBindings mouse();
    KeyBindings controller(int n);
} // namespace DefaultKeyBindings

namespace DefaultHotkeys
{
    KeyBindings keyboard();
} // namespace DefaultHotkeys

struct avocado_config_t
{
    std::string bios = "";
    std::string extension = "";
    std::string iso = "";

    KeyBindings hotkeys = DefaultHotkeys::keyboard();

    struct
    {
        ControllerType type;
        KeyBindings keys;
    } controller[2]{
        {
            ControllerType::analog,
            DefaultKeyBindings::keyboard_numpad(),
        },
        {
            ControllerType::none,
            DefaultKeyBindings::none(),
        },
    };

    struct
    {
        struct
        {
            RenderingMode renderingMode = RenderingMode::hardware;
            bool widescreen = false;
            bool forceWidescreen = false;
            struct
            {
                unsigned int width = 640;
                unsigned int height = 480;
            } resolution;
            bool vsync = false;
            bool forceNtsc = false;
            bool nativeTextureFormat = true;
            struct
            {
                bool enabled = false;
                bool textureCorrection = true;
                bool colorCorrection = false;
                bool cullingCorrection = true;
                bool preserveProjection = false;
                bool cpuMode = false;
                bool vertexCache = false;
            } pgxp;
        } graphics;

        struct
        {
            bool enabled = true;
        } sound;

        struct
        {
            bool preserveState = true;
            bool timeTravel = false;
        } emulator;

        struct
        {
            bool ram8mb = false;
            bool cachedInterpreter = false;
        } system;

    } options;

    struct
    {
        struct
        {
            int bios = 0;
            int cdrom = 0;
            int controller = 0;
            int dma = 0;
            int gpu = 0;
            int gte = 0;
            int mdec = 0;
            int memoryCard = 0;
            int spu = 0;
            int system = 1;
            int memoryControl = 0;
        } log;
    } debug;

    struct
    {
        std::string path;
    } memoryCard[2]{
        {avocado::memoryPath("card1.mcr")}, //
        {""},                               //
    };

    struct
    {
        std::string lastPath = "";
    } gui;

    struct
    {
        std::string username;
        std::string token;
        bool enabled = true;
        bool hardcore = true;
        bool encore = false;
        bool unofficial = false;
    } retroAchievements;

    // Methods
    bool isEmulatorConfigured() const { return !bios.empty(); }
};

extern avocado_config_t config;
