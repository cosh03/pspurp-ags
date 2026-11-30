//=============================================================================
//
// Adventure Game Studio (AGS)
//
// Copyright (C) 1999-2011 Chris Jones and 2011-2026 various contributors
// The full list of copyright holders can be found in the Copyright.txt
// file, which is part of this source code distribution.
//
// The AGS source code is provided under the Artistic License 2.0.
// A copy of this license can be found in the file License.txt and at
// https://opensource.org/license/artistic-2-0/
//
//=============================================================================
#include "platform/platform.h"
#if AGS_PLATFORM_OS_PSP
#include "platform/psp/psp_system.h"
#endif
#include "media/audio/audio_core.h"
#include "platform/psp/psp_prof.h"
#include <algorithm>
#include <SDL_sound.h>
#if AGS_PLATFORM_OS_PSP
#include <pspthreadman.h>
#endif
#include <math.h>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include "debug/out.h"
#include "media/audio/audioplayer.h"
#include "media/audio/sdldecoder.h"
#include "media/audio/openalsource.h"
#include "util/memory_compat.h"

using namespace AGS::Common;
using namespace AGS::Engine;

// Global audio core state and resources
static struct 
{
    // Device handle (could be a real hardware, or a service/server)
    ALCdevice *alcDevice = nullptr;
    // Context handle (all OpenAL operations are performed using the current context)
    ALCcontext *alcContext = nullptr;

    // Audio thread: polls sound decoders, feeds OpenAL sources
    std::thread audio_core_thread;
    bool audio_core_thread_running = false;

    // Sound slot id counter
    int nextId = 0;

    // One mutex to lock them all... any operation on individual decoders
    // is done under this only mutex, which means that they are currently
    // polled one by one, any action like pause/resume is also synced.
    std::mutex mixer_mutex_m;
    std::condition_variable mixer_cv;
    std::unordered_map<int, std::unique_ptr<AudioPlayer>> slots_;
} g_acore;

// Prints any OpenAL errors to the log
void dump_al_errors()
{
    auto err = alGetError();
    if (err == AL_NO_ERROR) { return; }
    Debug::Printf(kDbgMsg_Error, "OpenAL Error: %s", alGetString(err));
    assert(err == AL_NO_ERROR);
}

// -------------------------------------------------------------------------------------------------
// INIT / SHUTDOWN
// -------------------------------------------------------------------------------------------------

static void audio_core_entry();

void audio_core_init() 
{
    /* InitAL opens a device and sets up a context using default attributes, making
     * the program ready to call OpenAL functions. */

    /* Open and initialize a device */
    g_acore.alcDevice = alcOpenDevice(nullptr);
    if (!g_acore.alcDevice) { throw std::runtime_error("AudioCore: error opening device"); }

#if AGS_PLATFORM_OS_PSP
    // mix at the PSP's own output rate: mojoAL's default 48 kHz made SDL resample the whole mix to 44.1 kHz
    // (and every 44.1 kHz clip to 48 kHz) with its sinc resampler, on the CPU
    const ALCint ctx_attrs[] = { ALC_FREQUENCY, 44100, 0 };
    g_acore.alcContext = alcCreateContext(g_acore.alcDevice, ctx_attrs);
#else
    g_acore.alcContext = alcCreateContext(g_acore.alcDevice, nullptr);
#endif
    if (!g_acore.alcContext) { throw std::runtime_error("AudioCore: error creating context"); }

    if (alcMakeContextCurrent(g_acore.alcContext) == ALC_FALSE) { throw std::runtime_error("AudioCore: error setting context"); }

    const ALCchar *name = nullptr;
    if (alcIsExtensionPresent(g_acore.alcDevice, "ALC_ENUMERATE_ALL_EXT"))
        name = alcGetString(g_acore.alcDevice, ALC_ALL_DEVICES_SPECIFIER);
    if (!name || alcGetError(g_acore.alcDevice) != AL_NO_ERROR)
        name = alcGetString(g_acore.alcDevice, ALC_DEVICE_SPECIFIER);
    Debug::Printf(kDbgMsg_Info, "AudioCore: opened device \"%s\"", name);

    // SDL_Sound
    Sound_Init();
    Debug::Printf(kDbgMsg_Info, "Supported sound decoders:");
    for (const auto **dec = Sound_AvailableDecoders(); *dec; ++dec)
    {
        String buf;
        for (const auto **ext = (*dec)->extensions; *ext; ++ext)
            buf.AppendFmt("%s,", *ext);
        Debug::Printf(kDbgMsg_Info, " - %s : %s", (*dec)->description, buf.GetCStr());
    }

    g_acore.audio_core_thread_running = true;
#if !defined(AGS_DISABLE_THREADS)
    g_acore.audio_core_thread = std::thread(audio_core_entry);
#endif
}

void audio_core_shutdown()
{
    g_acore.audio_core_thread_running = false;
#if !defined(AGS_DISABLE_THREADS)
    if (g_acore.audio_core_thread.joinable())
        g_acore.audio_core_thread.join();
#endif

    // dispose all the active slots
    g_acore.slots_.clear();

    // SDL_Sound
    Sound_Quit();

    alcMakeContextCurrent(nullptr);
    if(g_acore.alcContext) {
        alcDestroyContext(g_acore.alcContext);
        g_acore.alcContext = nullptr;
    }

    if (g_acore.alcDevice) {
        alcCloseDevice(g_acore.alcDevice);
        g_acore.alcDevice = nullptr;
    }
}


// -------------------------------------------------------------------------------------------------
// AUDIO CORE CONFIG
// -------------------------------------------------------------------------------------------------

void audio_core_set_master_volume(float newvol) 
{
    // TODO: review this later; how do we apply master volume
    // if we use alternate audio output (e.g. from plugin)?
    alListenerf(AL_GAIN, newvol);
    dump_al_errors();
}


// -------------------------------------------------------------------------------------------------
// SLOTS
// -------------------------------------------------------------------------------------------------

static int avail_slot_id()
{
    return g_acore.nextId++;
}

static int audio_core_slot_init(std::unique_ptr<SDLDecoder> decoder)
{
    auto handle = avail_slot_id();
    std::lock_guard<std::mutex> lk(g_acore.mixer_mutex_m);
    g_acore.slots_[handle] = std::make_unique<AudioPlayer>(handle, std::move(decoder));
    g_acore.mixer_cv.notify_all();
    return handle;
}

#if AGS_PLATFORM_OS_PSP
// Short compressed clips (footsteps, clicks...) are decoded once into 16-bit PCM and kept as in-memory WAV
// files (LRU, 1.5 MB): opening an Ogg stream costs stb_vorbis up to ~125 ms on the PSP (its setup math is
// double precision, soft-float there), and AGS opens clips on the main thread, so every frame-linked footstep
// dropped a frame. A WAV opens in well under a millisecond.
namespace {
const size_t PcmMaxCompressed = 48 * 1024;   // ~3 s of Ogg
const size_t PcmMaxWav = 512 * 1024;
const size_t PcmBudget = 1536 * 1024;
struct PcmEntry { uint64_t key; std::shared_ptr<std::vector<uint8_t>> wav; unsigned last_use; };
std::vector<PcmEntry> pcm_cache;
size_t pcm_bytes;
unsigned pcm_clock;
}
extern "C" unsigned psp_pcm_cache_kb(void) { return (unsigned)(pcm_bytes / 1024); }

static uint64_t pcm_key(const std::vector<uint8_t> &d)
{
    uint64_t h = 1469598103934665603ULL;
    const size_t n = std::min<size_t>(d.size(), 4096);
    for (size_t i = 0; i < n; ++i) { h ^= d[i]; h *= 1099511628211ULL; }
    return h ^ ((uint64_t)d.size() << 40);
}

static std::shared_ptr<std::vector<uint8_t>> pcm_make_wav(const std::vector<uint8_t> &data, const String &ext)
{
    Sound_AudioInfo want;
    want.format = AUDIO_S16LSB; want.channels = 0; want.rate = 0; // 0 = keep the clip's channels and rate
    Sound_Sample *s = Sound_NewSampleFromMem(data.data(), (Uint32)data.size(), ext.GetCStr(), &want, 64 * 1024);
    if (!s) return nullptr;
    const Uint32 n = Sound_DecodeAll(s);
    std::shared_ptr<std::vector<uint8_t>> wav;
    if (n > 0 && n + 44 <= PcmMaxWav && !(s->flags & SOUND_SAMPLEFLAG_ERROR))
    {
        wav = std::make_shared<std::vector<uint8_t>>(44 + n);
        uint8_t *w = wav->data();
        const uint32_t ch = s->desired.channels, rate = s->desired.rate;
        auto put32 = [](uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; };
        auto put16 = [](uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; };
        memcpy(w, "RIFF", 4); put32(w + 4, 36 + n); memcpy(w + 8, "WAVEfmt ", 8); put32(w + 16, 16);
        put16(w + 20, 1); put16(w + 22, ch); put32(w + 24, rate); put32(w + 28, rate * ch * 2);
        put16(w + 32, ch * 2); put16(w + 34, 16); memcpy(w + 36, "data", 4); put32(w + 40, n);
        memcpy(w + 44, s->buffer, n);
    }
    Sound_FreeSample(s);
    return wav;
}

// returns a cached / new WAV for a short Ogg/MP3 clip, or nullptr to play the data as it is
static std::shared_ptr<std::vector<uint8_t>> pcm_lookup(const std::vector<uint8_t> &data, const String &ext)
{
    if (data.size() > PcmMaxCompressed || ext.CompareNoCase("wav") == 0 || ext.CompareNoCase("voc") == 0)
        return nullptr;
    const uint64_t key = pcm_key(data);
    for (auto &e : pcm_cache)
        if (e.key == key) { e.last_use = ++pcm_clock; return e.wav; }
    auto wav = pcm_make_wav(data, ext);
    if (!wav) return nullptr;
    while (!pcm_cache.empty() && pcm_bytes + wav->size() > PcmBudget)
    {
        auto lru = std::min_element(pcm_cache.begin(), pcm_cache.end(),
            [](const PcmEntry &a, const PcmEntry &b) { return a.last_use < b.last_use; });
        pcm_bytes -= lru->wav->size();
        pcm_cache.erase(lru);
    }
    pcm_cache.push_back({ key, wav, ++pcm_clock });
    pcm_bytes += wav->size();
    return wav;
}
#endif

int audio_core_slot_init(std::shared_ptr<std::vector<uint8_t>> &data, const String &extension_hint, bool repeat)
{
#if AGS_PLATFORM_OS_PSP
    {
        const unsigned prof_t = psp_prof_now();
        auto wav = pcm_lookup(*data, extension_hint);
        psp_prof_add(PSP_PROF_SNDOPEN, prof_t);
        if (wav)
        {
            auto wav_dec = std::make_unique<SDLDecoder>(wav, "wav", repeat);
            if (wav_dec->Open())
                return audio_core_slot_init(std::move(wav_dec));
        }
    }
#endif
    auto decoder = std::make_unique<SDLDecoder>(data, extension_hint, repeat);
#if AGS_PLATFORM_OS_PSP
    const unsigned prof_t = psp_prof_now();
    const bool opened = decoder->Open();
    psp_prof_add(PSP_PROF_SNDOPEN, prof_t);
    if (!opened)
        return -1;
#else
    if (!decoder->Open())
        return -1;
#endif
    return audio_core_slot_init(std::move(decoder));
}

int audio_core_slot_init(std::unique_ptr<Stream> in, const String &extension_hint, bool repeat)
{
    auto decoder = std::make_unique<SDLDecoder>(std::move(in), extension_hint, repeat);
#if AGS_PLATFORM_OS_PSP
    const unsigned prof_t = psp_prof_now();
    const bool opened = decoder->Open();
    psp_prof_add(PSP_PROF_SNDOPEN, prof_t);
    if (!opened)
        return -1;
#else
    if (!decoder->Open())
        return -1;
#endif
    return audio_core_slot_init(std::move(decoder));
}

AudioPlayerLock audio_core_get_player(int slot_handle)
{
    std::unique_lock<std::mutex> ulk(g_acore.mixer_mutex_m);
    auto it = g_acore.slots_.find(slot_handle);
    if (it == g_acore.slots_.end())
        return AudioPlayerLock(nullptr, std::move(ulk), &g_acore.mixer_cv);
    return AudioPlayerLock(it->second.get(), std::move(ulk), &g_acore.mixer_cv);
}

void audio_core_slot_stop(int slot_handle)
{
    std::lock_guard<std::mutex> lk(g_acore.mixer_mutex_m);
    auto it = g_acore.slots_.find(slot_handle);
    if (it == g_acore.slots_.end())
        return;
#if AGS_PLATFORM_OS_PSP
    // the decoder thread may be decoding for this player outside the global lock: wait for it
    std::lock_guard<std::mutex> dl(it->second->DecoderMutex());
#endif
    it->second->Stop();
    g_acore.slots_.erase(slot_handle);
    g_acore.mixer_cv.notify_all();
}

// -------------------------------------------------------------------------------------------------
// AUDIO PROCESSING
// -------------------------------------------------------------------------------------------------

#if AGS_PLATFORM_OS_PSP
// Decode the next buffer of every playing slot with the global lock released (stb_vorbis: tens of ms per
// 64 KB on the PSP), so the main thread's per-frame volume / position calls and new sounds never wait for it.
static void audio_core_decode_unlocked(std::unique_lock<std::mutex> &lk)
{
    struct Job { int handle; AudioPlayer *player; unsigned gen; };
    std::vector<Job> jobs;
    for (auto &e : g_acore.slots_)
        if (e.second->NeedsDecode())
            jobs.push_back({ e.first, e.second.get(), e.second->DecodeGen() });
    static std::vector<uint8_t> data;
    for (const auto &j : jobs)
    {
        std::unique_lock<std::mutex> dl(j.player->DecoderMutex()); // player alive: global lock still held
        lk.unlock();
        float ts = -1.f;
        const bool ok = j.player->DecodeInto(data, ts);
        dl.unlock();
        lk.lock();
        auto it = g_acore.slots_.find(j.handle);
        if (ok && it != g_acore.slots_.end() && it->second.get() == j.player)
            j.player->SetDecoded(data, ts, j.gen);
    }
}
#endif

void audio_core_entry_poll()
{
    // burn off any errors for new loop
    dump_al_errors();

    for (auto &entry : g_acore.slots_) {
        auto &slot = entry.second;

        try {
            slot->Poll();
        } catch (const std::exception& e) {
            Debug::Printf(kDbgMsg_Error, "AudioCore poll exception: %s", e.what());
        }
    }
}

#if !defined(AGS_DISABLE_THREADS)
static void audio_core_entry()
{
#if AGS_PLATFORM_OS_PSP
    psp_thread_init();
    // PSP threads of equal priority do not time-slice: at the main thread's priority this thread only ran when
    // the main loop blocked, so a busy frame starved the decoder (stuttering music). It sleeps most of the time.
    sceKernelChangeThreadPriority(0, 0x18);
#endif
    std::unique_lock<std::mutex> lk(g_acore.mixer_mutex_m);

    while (g_acore.audio_core_thread_running) {

#if AGS_PLATFORM_OS_PSP
        const unsigned prof_a = psp_prof_now();
        audio_core_decode_unlocked(lk);
        audio_core_entry_poll();
        psp_prof_add(PSP_PROF_AUDIO, prof_a);
#else
        audio_core_entry_poll();
#endif

        g_acore.mixer_cv.wait_for(lk, std::chrono::milliseconds(50));
    }
}
#endif
