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
#include "media/audio/sdldecoder.h"
#include "platform/platform.h"
#include "util/sdl2_util.h"
#if AGS_PLATFORM_OS_PSP
extern "C" int psp_sw_resampler; // psp.cfg switch (platform/psp/psp_system.cpp)
#elif defined(AGS_TEST_RESAMPLER) // host test builds: run the PSP resampler (sanitizer runs)
static int psp_sw_resampler = 1;
#endif

namespace AGS
{
namespace Engine
{

//-----------------------------------------------------------------------------
// SDLResampler
//-----------------------------------------------------------------------------
bool SDLResampler::Setup(SDL_AudioFormat src_fmt, int src_chans, int src_rate,
    SDL_AudioFormat dst_fmt, int dst_chans, int dst_rate)
{
    SDL_zero(_cvt);
    return SDL_BuildAudioCVT(&_cvt, src_fmt, static_cast<uint8_t>(src_chans), src_rate,
        dst_fmt, static_cast<uint8_t>(dst_chans), dst_rate) >= 0;
}

const void *SDLResampler::Convert(const void *data, size_t sz, size_t &out_sz)
{
    if (_cvt.needed == 0)
    { // no conversion necessary, return the input pointer
        out_sz = sz;
        return data;
    }
    // Reallocate if necessary and perform the conversion
    if (_buf.size() < sz * _cvt.len_mult)
    {
        size_t len = sz * _cvt.len_mult;
        _buf.resize(len);
    }
    _cvt.buf = _buf.data();
    _cvt.len = _cvt.len_cvt = sz;
    SDL_memcpy(_cvt.buf, data, sz);
    if (SDL_ConvertAudio(&_cvt) < 0)
        return nullptr;
    out_sz = _cvt.len_cvt;
    return _buf.data();
}

//-----------------------------------------------------------------------------
// SDLDecoder
//-----------------------------------------------------------------------------
#if AGS_PLATFORM_OS_PSP
// 16 KB per decode: the audio thread runs above the game's priority, and a 64 KB Ogg decode (20-25 ms in
// one go) held up a frame every few seconds (a regular hitch); four times as many short bursts do not
const auto SampleDefaultBufferSize = 16 * 1024;
#else
const auto SampleDefaultBufferSize = 64 * 1024;
#endif

SDLDecoder::SDLDecoder(std::shared_ptr<std::vector<uint8_t>> &data,
    const AGS::Common::String &ext_hint, bool repeat)
    : _sampleData(data)
    , _sampleExt(ext_hint)
    , _repeat(repeat)
{
}

SDLDecoder::SDLDecoder(std::unique_ptr<Stream> in,
    const AGS::Common::String &ext_hint, bool repeat)
    : _rwops(SDL2Util::OpenRWops(std::move(in)))
    , _sampleExt(ext_hint)
    , _repeat(repeat)
{
}

SDLDecoder::SDLDecoder(SDLDecoder &&dec)
{
    _sampleData = (std::move(dec._sampleData));
    _rwops = std::move(dec._rwops);
    dec._rwops = nullptr;
    _sampleExt = std::move(dec._sampleExt);
    _repeat = dec._repeat;
}

bool SDLDecoder::Open(float pos_ms)
{
    // Prevent from "reopening" twice
    assert(!_sample);
    if (_sample && pos_ms > 0.f)
    {
        Seek(pos_ms);
        return true;
    }

    SoundSampleUniquePtr sample{};
#if AGS_PLATFORM_OS_PSP || defined(AGS_TEST_RESAMPLER)
    // 16-bit samples (24-bit WAVs etc. converted by SDL_sound), own channel count and rate
    Sound_AudioInfo want_info;
    want_info.format = AUDIO_S16SYS; want_info.channels = 0; want_info.rate = 0;
    Sound_AudioInfo *want = psp_sw_resampler ? &want_info : nullptr; // psp_resampler=0: as before (d61f8a2)
#else
    Sound_AudioInfo *want = nullptr;
#endif
    if (_rwops)
    {
#if AGS_PLATFORM_OS_PSP
        // streamed uncompressed PCM (a 100 MB title-music WAV): decoding is a plain read, so read 32 KB at a time:
        // half the memory stick requests and twice the queued time (12 buffers = 2.2 s at 44.1 kHz stereo), so a
        // slow card read during sprite / room loading no longer runs the music dry
        const bool pcm = _sampleExt.CompareNoCase("wav") == 0 || _sampleExt.CompareNoCase("aiff") == 0 ||
            _sampleExt.CompareNoCase("aif") == 0 || _sampleExt.CompareNoCase("voc") == 0 || _sampleExt.CompareNoCase("raw") == 0;
        sample = SoundSampleUniquePtr(Sound_NewSample(_rwops,
            _sampleExt.GetCStr(), want, pcm ? 2 * SampleDefaultBufferSize : SampleDefaultBufferSize));
#else
        sample = SoundSampleUniquePtr(Sound_NewSample(_rwops,
            _sampleExt.GetCStr(), want, SampleDefaultBufferSize));
#endif
    }
    else
    {
        sample = SoundSampleUniquePtr(Sound_NewSampleFromMem(
            _sampleData->data(), _sampleData->size(), _sampleExt.GetCStr(), want, SampleDefaultBufferSize));
    }
    if (!sample)
    {
        _rwops = nullptr; // rwops was closed by the Sound_NewSample
        _sampleData = nullptr;
        return false;
    }

    _sample = std::move(sample);
#if AGS_PLATFORM_OS_PSP || defined(AGS_TEST_RESAMPLER)
    _rsActive = psp_sw_resampler && _sample->desired.format == AUDIO_S16SYS && (_sample->desired.channels == 1 || _sample->desired.channels == 2)
        && _sample->desired.rate > 0 && _sample->desired.rate != (Uint32)PspMixRate;
    _rsStep = _rsActive ? (uint32_t)((((uint64_t)_sample->desired.rate << 16) + PspMixRate / 2) / PspMixRate) : 0;
    _rsPos = 1u << 16; _rsPrev[0] = _rsPrev[1] = 0;
#endif
    int dur = Sound_GetDuration(_sample.get()); // may return -1 for unknown
    _durationMs = dur > 0 ? static_cast<float>(dur) : 0.f;
    _posBytes = 0u;
    _posMs = 0.f;
    if (pos_ms > 0.f) {
        Seek(pos_ms);
    }
    return true;
}

void SDLDecoder::Close()
{
    _sample.reset();
    _rwops = nullptr; // rwops was closed by the Sound_NewSample
    _sampleData = nullptr;
}

float SDLDecoder::Seek(float pos_ms)
{
    if (!_sample || pos_ms < 0.f)
        return _posMs;
    if (Sound_Seek(_sample.get(), static_cast<uint32_t>(pos_ms)) == 0)
        return _posMs; // old pos on failure (CHECKME?)
    _posMs = pos_ms;
    _posBytes = SoundHelper::BytesPerMs(_posMs,
        _sample->desired.format, _sample->desired.channels, _sample->desired.rate);
    return pos_ms; // new pos on success
}

SoundBufferPtr SDLDecoder::GetData()
{
    if (!_sample || _EOS)
        return SoundBufferPtr();
    float old_pos = _posMs;
    size_t sz = 0;
    do
    {
        sz = Sound_Decode(_sample.get());
        _posBytes += sz;
        _posMs = SoundHelper::MillisecondsFromBytes(_posBytes,
            _sample->desired.format, _sample->desired.channels, _sample->desired.rate);
        // If we reached end of stream, or read less than the buffer size
        // (in which case it may also be decode error), then finish playing
        if ((_sample->flags & SOUND_SAMPLEFLAG_EOF) || (sz < _sample->buffer_size))
        {
            _EOS = true;
            if ((_sample->flags & SOUND_SAMPLEFLAG_ERROR) != 0)
                return SoundBufferPtr();
            // if repeat, then seek to start.
            else if (_repeat) {
                _EOS = Sound_Rewind(_sample.get()) == 0;
                _posBytes = 0u;
                _posMs = 0.f;
            }
        }
    } while (!_EOS && (sz == 0));
    const float dur_ms = SoundHelper::MillisecondsFromBytes(sz, _sample->desired.format, _sample->desired.channels, _sample->desired.rate);
    if (_rsActive && sz > 0)
    {
        const size_t out_frames = Resample((const int16_t *)_sample->buffer, sz / (2 * _sample->desired.channels));
        return SoundBufferPtr(_rsOut.data(), out_frames * 2 * _sample->desired.channels, old_pos, dur_ms);
    }
    return SoundBufferPtr(_sample->buffer, sz, old_pos, dur_ms);
}

// linear interpolation between source frames; frame 0 is the last frame of the previous chunk (_rsPrev)
size_t SDLDecoder::Resample(const int16_t *in, size_t frames)
{
    const int ch = _sample->desired.channels;
    _rsOut.resize(((uint64_t)frames << 16) / _rsStep * ch + 4 * ch);
    int16_t *out = _rsOut.data();
    size_t n = 0;
    const size_t cap = _rsOut.size() / ch;
    uint32_t pos = _rsPos;
    while (n < cap)
    {
        const uint32_t ip = pos >> 16;
        if (ip + 1 > frames) break; // needs frame ip and ip + 1 (ip + 1 <= frames)
        const int32_t f = pos & 0xFFFF;
        for (int c = 0; c < ch; ++c)
        {
            const int32_t a = ip == 0 ? _rsPrev[c] : in[(ip - 1) * ch + c];
            const int32_t b = in[ip * ch + c];
            out[n * ch + c] = (int16_t)(a + (((b - a) * (f >> 1)) >> 15));
        }
        n++;
        pos += _rsStep;
    }
    _rsPos = pos - ((uint32_t)frames << 16);
    for (int c = 0; c < ch; ++c) _rsPrev[c] = in[(frames - 1) * ch + c];
    return n;
}

} // namespace Engine
} // namespace AGS
