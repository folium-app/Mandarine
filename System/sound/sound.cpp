#if __APPLE__
#include <TargetConditionals.h>
#endif

#if TARGET_OS_IPHONE

#include "avocado/sound/sound.h"

#else

#include "sound/sound.h"

#endif // TARGET_OS_IPHONE

#include <fmt/core.h>
#include <SDL3/SDL_audio.h>

namespace Sound
{
    std::deque<uint16_t> buffer;
    std::mutex mutex;

#if TARGET_OS_IPHONE
    SDL_AudioDeviceID deviceID;
    SDL_AudioStream* stream;
#endif
}; // namespace Sound

namespace
{
    SDL_AudioDeviceID dev = 0;

#if TARGET_OS_IPHONE
static void audioCallback(void* userdata, SDL_AudioStream* stream, int additional_amount, int total_amount) {
    (void)userdata;
    
    if (additional_amount <= 0)
        return;
    
    std::vector<uint8_t> data(additional_amount);
    
    std::unique_lock<std::mutex> lock(Sound::mutex);
    
    size_t samples_available = Sound::buffer.size();
    size_t samples_needed = additional_amount / sizeof(int16_t);
    
    size_t samples_to_copy = std::min(samples_available, samples_needed);
    
    for (size_t i = 0; i < samples_to_copy; i++) {
        int16_t sample = Sound::buffer.front();
        Sound::buffer.pop_front();
        
        data.at(i * 2) = (uint8_t)sample & 0xFF;
        data.at(i * 2 + 1) = (uint8_t)(sample >> 8) & 0xFF;
    }
    
    SDL_PutAudioStreamData(stream, data.data(), additional_amount);
};
#else
void audioCallback(void *userdata, Uint8 *raw_stream, int len)
{
    (void)userdata;
    
    for (int i = 0; i < len; i++)
        raw_stream[i] = 0;
    
    std::unique_lock<std::mutex> lock(Sound::mutex);
    size_t bufSize = Sound::buffer.size();
    for (size_t i = 0; i < (size_t)len; i += 2)
    {
        if (i / 2 >= bufSize)
            break;
        
        int16_t sample = Sound::buffer.front();
        Sound::buffer.pop_front();
        raw_stream[i] = sample & 0xff;
        raw_stream[i + 1] = (sample >> 8) & 0xff;
    }
}
#endif
} // namespace

void Sound::init()
{
#if TARGET_OS_IPHONE
    SDL_AudioSpec spec{};
    spec.channels = 2;
    spec.freq = 44100;
    spec.format = SDL_AUDIO_S16;

    deviceID = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
    stream = SDL_OpenAudioDeviceStream(deviceID, &spec, &audioCallback, nullptr);

    SDL_ResumeAudioStreamDevice(stream);
#else
    SDL_AudioSpec desired = {}, obtained;
    desired.freq = 44100;
    desired.format = AUDIO_S16;
    desired.channels = 2;
    desired.samples = 512;
    desired.callback = audioCallback;

    dev = SDL_OpenAudioDevice(NULL, 0, &desired, &obtained, 0);

    if (dev == 0)
    {
        fmt::print("SDL_OpenAudioDevice error: {}\n", SDL_GetError());
        return;
    }

    if (obtained.freq != desired.freq || obtained.format != desired.format || obtained.channels != desired.channels || obtained.samples != desired.samples)
    {
        fmt::print("SDL_OpenAudio obtained audio spec is different from desired, audio might sound wrong.\n");
        return;
    }
#endif
}

void Sound::play() {
#if TARGET_OS_IPHONE
    SDL_ResumeAudioStreamDevice(stream);
#else
    SDL_PauseAudioDevice(dev, false);
#endif
}

void Sound::stop() {
#if TARGET_OS_IPHONE
    SDL_PauseAudioStreamDevice(stream);
#else
    SDL_PauseAudioDevice(dev, true);
#endif
}

void Sound::close() {
#if TARGET_OS_IPHONE
    SDL_DestroyAudioStream(stream);
#else
    SDL_CloseAudioDevice(dev);
#endif
}

void Sound::clear() { buffer.clear(); }
