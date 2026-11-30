/*
 * Ogg Vorbis decoder for SDL_sound on the PSP: Tremor (libvorbisidec, integer, signed 16-bit output, the default)
 * or SDL_sound's stb_vorbis (float) with [sound] vorbis=stb in the game's psp.cfg. PPSSPP, IOAWN4T: stb decodes
 * ~20% cheaper, but opening a stream costs it up to ~125 ms against ~5 ms for Tremor, and AGS opens every clip on
 * the main thread. Copied over SDL_sound's src/SDL_sound_vorbis.c by CMake/FetchSDL_Sound.cmake for PSP builds
 * only; the original is kept as SDL_sound_vorbis_stb.c.
 */
#define __SDL_SOUND_INTERNAL__
#include "SDL_sound_internal.h"

#if SOUND_SUPPORTS_VORBIS

/* SDL_sound's own stb_vorbis decoder under another name, for [sound] vorbis=stb; Tremor is the default */
#define __Sound_DecoderFunctions_VORBIS __Sound_DecoderFunctions_VORBIS_STB
#include "SDL_sound_vorbis_stb.c"
#undef __Sound_DecoderFunctions_VORBIS

int psp_vorbis_use_stb; /* set by the player from psp.cfg before audio starts */

#include <tremor/ivorbisfile.h>

static size_t rw_read(void *ptr, size_t size, size_t nmemb, void *ds)
{
    return SDL_RWread((SDL_RWops *) ds, ptr, size, nmemb);
}

static int rw_seek(void *ds, ogg_int64_t offset, int whence)
{
    const int w = (whence == SEEK_SET) ? RW_SEEK_SET : (whence == SEEK_CUR) ? RW_SEEK_CUR : RW_SEEK_END;
    return SDL_RWseek((SDL_RWops *) ds, (Sint64) offset, w) < 0 ? -1 : 0;
}

static int rw_close(void *ds)
{
    (void) ds;
    return 0; /* SDL_sound closes the RWops itself */
}

static long rw_tell(void *ds)
{
    return (long) SDL_RWtell((SDL_RWops *) ds);
}

static SDL_bool TVORBIS_init(void) { return SDL_TRUE; }
static void TVORBIS_quit(void) {}

static int TVORBIS_open(Sound_Sample *sample, const char *ext)
{
    Sound_SampleInternal *internal = (Sound_SampleInternal *) sample->opaque;
    ov_callbacks cb = { rw_read, rw_seek, rw_close, rw_tell };
    OggVorbis_File *vf = (OggVorbis_File *) SDL_calloc(1, sizeof (OggVorbis_File));
    vorbis_info *vi;
    ogg_int64_t ms;
    (void) ext;
    BAIL_IF_MACRO(!vf, ERR_OUT_OF_MEMORY, 0);
    if (ov_open_callbacks(internal->rw, vf, NULL, 0, cb) != 0)
    {
        SDL_free(vf);
        BAIL_MACRO("VORBIS: not a valid Ogg Vorbis stream", 0);
    }
    vi = ov_info(vf, -1);
    if (!vi)
    {
        ov_clear(vf);
        SDL_free(vf);
        BAIL_MACRO("VORBIS: no stream info", 0);
    }
    internal->decoder_private = vf;
    sample->flags = SOUND_SAMPLEFLAG_CANSEEK;
    sample->actual.format = AUDIO_S16LSB;
    sample->actual.channels = (Uint8) vi->channels;
    sample->actual.rate = (Uint32) vi->rate;
    ms = ov_time_total(vf, -1); /* Tremor: milliseconds */
    internal->total_time = ms > 0 ? (Sint32) ms : -1;
    return 1;
}

static void TVORBIS_close(Sound_Sample *sample)
{
    Sound_SampleInternal *internal = (Sound_SampleInternal *) sample->opaque;
    OggVorbis_File *vf = (OggVorbis_File *) internal->decoder_private;
    ov_clear(vf);
    SDL_free(vf);
}

static Uint32 TVORBIS_read(Sound_Sample *sample)
{
    Sound_SampleInternal *internal = (Sound_SampleInternal *) sample->opaque;
    OggVorbis_File *vf = (OggVorbis_File *) internal->decoder_private;
    char *buf = (char *) internal->buffer;
    Uint32 got = 0;
    int section;
    while (got < internal->buffer_size)
    {
        long rc = ov_read(vf, buf + got, (int) (internal->buffer_size - got), &section);
        if (rc == OV_HOLE)
            continue; /* a gap in the data: keep going */
        if (rc < 0)
        {
            sample->flags |= SOUND_SAMPLEFLAG_ERROR;
            break;
        }
        if (rc == 0)
        {
            sample->flags |= SOUND_SAMPLEFLAG_EOF;
            break;
        }
        got += (Uint32) rc;
    }
    return got;
}

static int TVORBIS_rewind(Sound_Sample *sample)
{
    Sound_SampleInternal *internal = (Sound_SampleInternal *) sample->opaque;
    BAIL_IF_MACRO(ov_raw_seek((OggVorbis_File *) internal->decoder_private, 0) != 0, "VORBIS: rewind failed", 0);
    return 1;
}

static int TVORBIS_seek(Sound_Sample *sample, Uint32 ms)
{
    Sound_SampleInternal *internal = (Sound_SampleInternal *) sample->opaque;
    BAIL_IF_MACRO(ov_time_seek((OggVorbis_File *) internal->decoder_private, (ogg_int64_t) ms) != 0,
        "VORBIS: seek failed", 0);
    return 1;
}

static const char *extensions_vorbis_t[] = { "OGG", NULL };
#define STB (&__Sound_DecoderFunctions_VORBIS_STB)
static SDL_bool DVORBIS_init(void) { STB->init(); return TVORBIS_init(); }
static void DVORBIS_quit(void) { STB->quit(); TVORBIS_quit(); }
static int DVORBIS_open(Sound_Sample *s, const char *e) { return psp_vorbis_use_stb ? STB->open(s, e) : TVORBIS_open(s, e); }
static void DVORBIS_close(Sound_Sample *s) { if (psp_vorbis_use_stb) STB->close(s); else TVORBIS_close(s); }
static Uint32 DVORBIS_read(Sound_Sample *s) { return psp_vorbis_use_stb ? STB->read(s) : TVORBIS_read(s); }
static int DVORBIS_rewind(Sound_Sample *s) { return psp_vorbis_use_stb ? STB->rewind(s) : TVORBIS_rewind(s); }
static int DVORBIS_seek(Sound_Sample *s, Uint32 ms) { return psp_vorbis_use_stb ? STB->seek(s, ms) : TVORBIS_seek(s, ms); }

const Sound_DecoderFunctions __Sound_DecoderFunctions_VORBIS =
{
    {
        extensions_vorbis_t,
        "Ogg Vorbis audio (stb_vorbis; Tremor with [sound] vorbis=tremor)",
        "PSPURP AGS player",
        "https://xiph.org/vorbis/"
    },
    DVORBIS_init,
    DVORBIS_quit,
    DVORBIS_open,
    DVORBIS_close,
    DVORBIS_read,
    DVORBIS_rewind,
    DVORBIS_seek
};

#endif /* SOUND_SUPPORTS_VORBIS */
