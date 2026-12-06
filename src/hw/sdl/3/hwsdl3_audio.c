#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>
#include <SDL3_mixer/SDL_mixer.h>

#include "fmt_mus.h"
#include "fmt_sfx.h"
#include "hw.h"
#include "hwsdl_audio.h"
#include "hwsdl_opt.h"
#include "lib.h"
#include "log.h"
#include "options.h"
#include "types.h"

#ifdef HAVE_SDL3MIXER

/* SDL3_mixer uses a completely different object model from SDL2_mixer:
   instead of global music/SFX and channel numbers, it has MIX_Mixer (the
   audio device), MIX_Audio (decoded sound data) and MIX_Track (a playback
   voice). We create one mixer, one track for music and one track for SFX.
   SoundFonts are supported per-decoder: the soundfont path is passed as a
   decoder property when loading MIDI audio.
*/

#define HAVE_SDLMIXER

#define USE_SFX_INIT_THREAD
#define HWSDLX_CreateThread(_func_) SDL_CreateThread(_func_, "SFX init", 0)

static MIX_Mixer *mixer = NULL;
static MIX_Track *music_track = NULL;
static MIX_Track *sfx_track = NULL;
static SDL_AudioDeviceID audio_device = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
static bool audio_initialized = false;
static int audio_rate = 0;

static char *soundfont_path = NULL;

static int mus_num = 0;
static int mus_playing = -1;

struct mus_s {
    mus_type_t type;
    MIX_Audio *audio;
    uint8_t *buf;   /* WAV music files need the data to be kept */
    bool loops;
};

static struct mus_s *mustbl = NULL;

struct sfx_s {
    MIX_Audio *chunk;
    bool pending;
};

static int sfx_num = 0;
static struct sfx_s *sfxtbl = NULL;
static int sfx_playing = -1;

#ifdef USE_SFX_INIT_THREAD

struct sfx_process_sfx_s {
    int sfxi;
    const uint8_t *data;
    uint32_t len;
};

struct sfx_process_s {
    volatile bool working;
    volatile bool busy;
    bool started;
    int num, sfximax, error, errori;
    uint32_t t_start;
    struct sfx_process_sfx_s *tbl;
};
static struct sfx_process_s sfx_process = { false, false, false, 0, 0, 0, 0, 0 };

static SDL_Thread *sfx_process_thread = NULL;

#endif /* USE_SFX_INIT_THREAD */

/* -------------------------------------------------------------------------- */

static int get_slice_size(void)
{
    int limit;
    int n;
    limit = (opt_audiorate * opt_audioslice_ms) / 1000;
    /* Try all powers of two, not exceeding the limit. */
    for (n = 0; ; ++n) {
        /* 2^n <= limit < 2^n+1 ? */
        if ((1 << (n + 1)) > limit) {
            return (1 << n);
        }
    }
    /* Should never happen? */
    return 1024;
}

/* -------------------------------------------------------------------------- */

int hw_audio_init(void)
{
    if (opt_audio_enabled) {
        SDL_AudioSpec spec;
        int slice = get_slice_size();

        if (!MIX_Init()) {
            log_error("initialising SDL3_mixer: %s\n", SDL_GetError());
            return -1;
        }

        SDL_zero(spec);
        spec.freq = opt_audiorate;
        spec.format = SDL_AUDIO_S16;
        spec.channels = 2;

        mixer = MIX_CreateMixerDevice(audio_device, &spec);
        if (!mixer) {
            log_error("initialising SDL3_mixer (%i Hz, slice %i): %s\n",
                      opt_audiorate, slice, SDL_GetError());
            MIX_Quit();
            return -1;
        }

        SDL_ResumeAudioDevice(audio_device);

        if (!MIX_GetMixerFormat(mixer, &spec)) {
            log_error("Failed to read SDL3_mixer query spec");
            MIX_DestroyMixer(mixer);
            mixer = NULL;
            SDL_PauseAudioDevice(audio_device);
            MIX_Quit();
            return -1;
        }
        if (spec.channels != 2) {
            log_warning("SDL3_mixer gave %i output channels instead of 2\n", spec.channels);
        }
        if (spec.freq != opt_audiorate) {
            log_warning("SDL3_mixer gave %i Hz instead of %i Hz\n", spec.freq, opt_audiorate);
        }
        audio_rate = spec.freq;

        /* Log available audio decoders so missing MIDI support can be diagnosed. */
        {
            int ndec = MIX_GetNumAudioDecoders();
            bool have_midi = false;
            log_message("SDLA: %i audio decoder(s):", ndec);
            for (int i = 0; i < ndec; ++i) {
                const char *name = MIX_GetAudioDecoder(i);
                log_message(" '%s'", name ? name : "?");
                if (name && (strcmp(name, "MIDI") == 0 || strstr(name, "MIDI") != NULL ||
                             strcmp(name, "FLUIDSYNTH") == 0 || strstr(name, "FLUIDSYNTH") != NULL)) {
                    have_midi = true;
                }
            }
            log_message("\n");
            if (!have_midi) {
                log_warning("SDLA: no MIDI decoder found! MIDI music will not play.\n");
                log_warning("SDLA: SDL3_mixer may need to be built with MIDI (e.g. FluidSynth) support.\n");
            }
        }

        music_track = MIX_CreateTrack(mixer);
        sfx_track = MIX_CreateTrack(mixer);

        sfx_playing = -1;
        mus_playing = -1;
        log_message("SDLA: init %i Hz slice %i\n", audio_rate, slice);
        audio_initialized = true;
        {
            int volume;
            volume = opt_sfx_volume;
            opt_sfx_volume = -1;
            hw_audio_sfx_volume(volume);
            volume = opt_music_volume;
            opt_music_volume = -1;
            hw_audio_music_volume(volume);
        }
    }
    return 0;
}

void hw_audio_shutdown_pre(void)
{
#ifdef USE_SFX_INIT_THREAD
    sfx_process.working = false;
#endif /* USE_SFX_INIT_THREAD */
}

void hw_audio_shutdown(void)
{
    if (audio_initialized) {
        log_message("SDLA: shutdown\n");

#ifdef USE_SFX_INIT_THREAD
        sfx_process.working = false;
        if (sfx_process.busy) {
            int timeout = 20;
            while (sfx_process.busy && (--timeout)) {
                SDL_Delay(100);
            }
            if (!timeout) {
                log_warning("SDLA: timeout waiting for sfx process thread\n");
            }
        }
#endif /* USE_SFX_INIT_THREAD */
        for (int i = 0; i < sfx_num; ++i) {
            hw_audio_sfx_release(i);
        }
        lib_free(sfxtbl);
        sfxtbl = NULL;
        sfx_num = 0;
        for (int i = 0; i < mus_num; ++i) {
            hw_audio_music_release(i);
        }
        lib_free(mustbl);
        mustbl = NULL;
        mus_num = 0;
        audio_initialized = false;

        lib_free(soundfont_path);
        soundfont_path = NULL;

        if (music_track) {
            MIX_DestroyTrack(music_track);
            music_track = NULL;
        }
        if (mixer) {
            MIX_DestroyMixer(mixer);
            mixer = NULL;
        }
        SDL_PauseAudioDevice(audio_device);
        MIX_Quit();
    }
}

int hw_audio_set_sdlmixer_sf(const char *path)
{
    lib_free(soundfont_path);
    soundfont_path = lib_stralloc(path);
    if (!soundfont_path) {
        log_error("SDLA: failed to store soundfont path '%s'\n", path);
        return -1;
    }
    log_message("SDLA: soundfont set to '%s'\n", soundfont_path);
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Music */

int hw_audio_music_init(int mus_index, const uint8_t *data_in, uint32_t len_in)
{
    const uint8_t *data = NULL;
    uint8_t *buf = NULL;
    uint32_t len = 0;
    struct mus_s *m;

    if (!audio_initialized) {
        return 0;
    }

    if (mus_index >= mus_num) {
        int old_mus_num = mus_num;
        mus_num = (mus_index + 1);
        mustbl = lib_realloc(mustbl, mus_num * sizeof(struct mus_s));
        for (int i = old_mus_num; i < mus_num; ++i) {
            mustbl[i].type = MUS_TYPE_UNKNOWN;
            mustbl[i].audio = NULL;
            mustbl[i].buf = NULL;
        }
    }

    m = &mustbl[mus_index];

    if (m->type != MUS_TYPE_UNKNOWN) {
        hw_audio_music_release(mus_index);
    }

    m->type = fmt_mus_detect(data_in, len_in);
    switch (m->type) {
        case MUS_TYPE_LBXXMID:
            if (fmt_mus_convert_xmid(data_in, len_in, &buf, &len, &m->loops)) {
                data = buf;
            } else {
                m->type = MUS_TYPE_UNKNOWN;
            }
            break;
        case MUS_TYPE_WAV:
            if (fmt_sfx_convert(data_in, len_in, &buf, &len, NULL, audio_rate, true)) {
                data = buf;
                m->buf = buf;
                buf = NULL;
            } else {
                m->type = MUS_TYPE_UNKNOWN;
            }
            m->loops = false;
            break;
        case MUS_TYPE_UNKNOWN:
            break;
        default:
            data = data_in;
            len = len_in;
            m->loops = false;
            break;
    }

    if (m->type == MUS_TYPE_UNKNOWN) {
        log_error("SDLA: failed to init music %i\n", mus_index);
        return -1;
    }

    /* SDL3_mixer loads audio via properties.  Pass the IOStream and, when a
       soundfont is configured, pass it as a decoder property so MIDI decoders
       can find it.  closeio=true lets SDL3_mixer close the stream itself. */
    {
        SDL_IOStream *rw = SDL_IOFromConstMem(data, (size_t)len);
        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetPointerProperty(props, MIX_PROP_AUDIO_LOAD_IOSTREAM_POINTER, rw);
        SDL_SetBooleanProperty(props, MIX_PROP_AUDIO_LOAD_CLOSEIO_BOOLEAN, true);
        SDL_SetPointerProperty(props, MIX_PROP_AUDIO_LOAD_PREFERRED_MIXER_POINTER, mixer);
        if (soundfont_path) {
            SDL_SetStringProperty(props, "SDL_mixer.decoder.fluidsynth.soundfont_path",
                                  soundfont_path);
        }
        m->audio = MIX_LoadAudioWithProperties(props);
        SDL_DestroyProperties(props);
    }

    lib_free(buf);
    if (!m->audio) {
        log_error("SDLA: MIX_LoadAudio_IO failed on music %i (type %i): %s\n",
                  mus_index, m->type, SDL_GetError());
        m->type = MUS_TYPE_UNKNOWN;
        return -1;
    }

    return 0;
}

void hw_audio_music_release(int mus_index)
{
    if (mus_index < mus_num) {
        if (mus_playing == mus_index) {
            hw_audio_music_stop();
        }
        if (mustbl[mus_index].audio) {
            MIX_DestroyAudio(mustbl[mus_index].audio);
            mustbl[mus_index].audio = NULL;
        }
        if (mustbl[mus_index].buf) {
            lib_free(mustbl[mus_index].buf);
            mustbl[mus_index].buf = NULL;
        }
        mustbl[mus_index].type = MUS_TYPE_UNKNOWN;
    }
}

void hw_audio_music_play(int mus_index)
{
    if (audio_initialized && opt_music_enabled && (mus_index < mus_num)) {
        SDL_PropertiesID props = SDL_CreateProperties();
        if (mustbl[mus_index].loops) {
            SDL_SetNumberProperty(props, MIX_PROP_PLAY_LOOPS_NUMBER, -1);
        } else {
            SDL_SetNumberProperty(props, MIX_PROP_PLAY_LOOPS_NUMBER, 0);
        }
        if (music_track) {
            MIX_SetTrackAudio(music_track, mustbl[mus_index].audio);
            MIX_PlayTrack(music_track, props);
        }
        SDL_DestroyProperties(props);
        mus_playing = mus_index;
    }
}

void hw_audio_music_fadeout(void)
{
    if (audio_initialized && opt_music_enabled && music_track && MIX_TrackPlaying(music_track)) {
        MIX_StopTrack(music_track, MIX_MSToFrames(audio_rate, 1000));
    }
}

void hw_audio_music_stop(void)
{
    if (audio_initialized && opt_music_enabled) {
        if (music_track) {
            MIX_StopTrack(music_track, 0);
        }
        mus_playing = -1;
    }
}

bool hw_audio_music_volume(int volume/*0..128*/)
{
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 128) {
        volume = 128;
    }
    if (audio_initialized && opt_music_enabled && music_track) {
        MIX_SetTrackGain(music_track, (float)volume / 128.0f);
    }
    if (opt_music_volume != volume) {
        log_message("SDLA: music volume %i\n", volume);
        opt_music_volume = volume;
    }
    return true;
}

/* -------------------------------------------------------------------------- */

static void hw_audio_sfx_init_alloc(int sfx_index)
{
    if (sfx_index >= sfx_num) {
        int old_sfx_num = sfx_num;
        sfx_num = (sfx_index + 1);
        sfxtbl = lib_realloc(sfxtbl, sfx_num * sizeof(struct sfx_s));
        for (int i = old_sfx_num; i < sfx_num; ++i) {
            sfxtbl[i].chunk = NULL;
            sfxtbl[i].pending = false;
        }
    }
}

static int hw_audio_sfx_init_do(int sfx_index, const uint8_t *data_in, uint32_t len_in)
{
    uint8_t *data = NULL;
    uint32_t len = 0;

    hw_audio_sfx_init_alloc(sfx_index);

    if (sfxtbl[sfx_index].chunk) {
        hw_audio_sfx_release(sfx_index);
    }

    if (fmt_sfx_convert(data_in, len_in, &data, &len, NULL, audio_rate, true)) {
        SDL_IOStream *rw = SDL_IOFromMem(data, (size_t)len);
        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetPointerProperty(props, MIX_PROP_AUDIO_LOAD_IOSTREAM_POINTER, rw);
        SDL_SetBooleanProperty(props, MIX_PROP_AUDIO_LOAD_CLOSEIO_BOOLEAN, true);
        SDL_SetPointerProperty(props, MIX_PROP_AUDIO_LOAD_PREFERRED_MIXER_POINTER, mixer);
        sfxtbl[sfx_index].chunk = MIX_LoadAudioWithProperties(props);
        SDL_DestroyProperties(props);
        lib_free(data);
        sfxtbl[sfx_index].pending = false;
        if (!sfxtbl[sfx_index].chunk) {
            log_error("SDLA: failed to load sfx %i: %s\n", sfx_index, SDL_GetError());
        }
    } else {
        sfxtbl[sfx_index].pending = false;
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------------------- */

#ifdef USE_SFX_INIT_THREAD

static int hw_audio_sfx_init_thread(void *data)
{
    int i, res = 0;
    for (i = 0; (i < sfx_process.num) && sfx_process.working; ++i) {
        int sfxi;
        sfxi = sfx_process.tbl[i].sfxi;
        if (hw_audio_sfx_init_do(sfxi, sfx_process.tbl[i].data, sfx_process.tbl[i].len)) {
            sfx_process.error = 1;
            sfx_process.errori = sfxi;
            res = -1;
            break;
        }
    }
    for (; i < sfx_process.num; ++i) {
        int sfxi;
        sfxi = sfx_process.tbl[i].sfxi;
        sfxtbl[sfxi].pending = false;
    }
    lib_free(sfx_process.tbl);
    sfx_process.tbl = NULL;
    sfx_process.busy = false;
    sfx_process.working = false;
    sfx_process_thread = NULL;
    return res;
}

int hw_audio_sfx_batch_start(int sfx_index_max)
{
    if ((!audio_initialized) || (!opt_sfx_init_parallel)) {
        return 0;
    }
    if (sfx_process.working) {
        while (sfx_process.busy) {
            SDL_Delay(100);
            hw_audio_check_process();
        }
    }
    sfx_process.t_start = ((int64_t)SDL_GetTicks() * 1000);
    hw_audio_sfx_init_alloc(sfx_index_max);
    if (sfx_process.tbl) {
        lib_free(sfx_process.tbl);
        sfx_process.tbl = NULL;
    }
    sfx_process.tbl = lib_malloc(sfx_index_max * sizeof(struct sfx_process_sfx_s));
    sfx_process.num = 0;
    sfx_process.sfximax = sfx_index_max;
    sfx_process.error = 0;
    sfx_process.errori = 0;
    hw_audio_sfx_init_alloc(sfx_index_max);
    sfx_process.started = true;
    sfx_process.working = false;
    sfx_process.busy = false;
    return 1;
}

int hw_audio_sfx_batch_end(void)
{
    int res;
    if ((!audio_initialized) || (!opt_sfx_init_parallel)) {
        return 0;
    }
    sfx_process.busy = true;
    sfx_process.working = true;
    for (int i = 0; i < sfx_process.num; i++) {
        sfxtbl[sfx_process.tbl[i].sfxi].pending = true;
    }
    sfx_process_thread = HWSDLX_CreateThread(hw_audio_sfx_init_thread);
    if (sfx_process_thread == NULL) {
        log_error("SDLA: Couldn't create thread: %s\n", SDL_GetError());
        hw_audio_sfx_init_thread(0);
        res = 0;
    } else {
        log_message("SDLA: created sfx processing thread\n");
        res = 1;
    }
    return res;
}

int hw_audio_sfx_init(int sfx_index, const uint8_t *data_in, uint32_t len_in)
{
    if (!audio_initialized) {
        return 0;
    }
    if (!sfx_process.started) {
        if (hw_audio_sfx_init_do(sfx_index, data_in, len_in)) {
            log_error("SDLA: failed to init sound %i\n", sfx_index);
            return -1;
        }
    } else {
        if (sfx_index >= sfx_num) {
            log_error("SDLA: BUG: sfx %i >= max %i\n", sfx_index, sfx_num);
            return -1;
        }
        for (int i = 0; i < sfx_process.num; i++) {
            if (sfx_process.tbl[i].sfxi == sfx_index) {
                log_warning("SDLA: BUG: sfx %i already selected for init\n", sfx_index);
                return 0;
            }
        }
        if (sfxtbl[sfx_index].chunk) {
            hw_audio_sfx_release(sfx_index);
        }
        sfx_process.tbl[sfx_process.num].sfxi = sfx_index;
        sfx_process.tbl[sfx_process.num].data = data_in;
        sfx_process.tbl[sfx_process.num].len = len_in;
        ++sfx_process.num;
    }
    return 0;
}

int hw_audio_check_process(void)
{
    if (sfx_process.started) {
        if (!sfx_process.busy) {
            int64_t t_end = ((int64_t)SDL_GetTicks() * 1000);
            sfx_process.started = false;
            if (sfx_process.error) {
                log_error("SDLA: failed to init sound %i\n", sfx_process.errori);
                return -1;
            } else {
                log_message("SDLA: sfx processing took %i ms\n",
                            (int)((t_end - sfx_process.t_start) / 1000));
            }
        }
    }
    return 0;
}

#else /* !USE_SFX_INIT_THREAD */

int hw_audio_sfx_batch_start(int sfx_index_max)
{
    return 0;
}

int hw_audio_sfx_batch_end(void)
{
    return 0;
}

int hw_audio_sfx_init(int sfx_index, const uint8_t *data_in, uint32_t len_in)
{
    if (!audio_initialized) {
        return 0;
    }
    if (hw_audio_sfx_init_do(sfx_index, data_in, len_in)) {
        log_error("SDLA: failed to init sound %i\n", sfx_index);
        return -1;
    }
    return 0;
}

int hw_audio_check_process(void)
{
    return 0;
}

#endif /* USE_SFX_INIT_THREAD */

void hw_audio_sfx_release(int sfx_index)
{
    if (sfx_index < sfx_num) {
#ifdef USE_SFX_INIT_THREAD
        while (sfxtbl[sfx_index].pending) {
            SDL_Delay(10);
        }
#endif /* USE_SFX_INIT_THREAD */
        if (sfxtbl[sfx_index].chunk) {
            MIX_DestroyAudio(sfxtbl[sfx_index].chunk);
            sfxtbl[sfx_index].chunk = NULL;
        }
    }
}

void hw_audio_sfx_play(int sfx_index)
{
    if (audio_initialized && opt_sfx_enabled && (sfx_index < sfx_num)) {
#ifdef USE_SFX_INIT_THREAD
        while (sfxtbl[sfx_index].pending) {
            SDL_Delay(10);
        }
#endif /* USE_SFX_INIT_THREAD */
        if (sfxtbl[sfx_index].chunk) {
            if (sfx_track) {
                if (!MIX_SetTrackAudio(sfx_track, sfxtbl[sfx_index].chunk)) {
                    log_error("SDLA: sfx_play() couldn't set audio track: %s", SDL_GetError());
                }
                if (!MIX_PlayTrack (sfx_track, 0)) {
                    log_error("SDLA: sfx_play() couldn't play track: %s", SDL_GetError());
                }
            }
        }
    }
}

void hw_audio_sfx_stop(void)
{
    /* MIX_PlayAudio does not provide a way to stop individual sounds. */
    (void)audio_initialized;
}

bool hw_audio_sfx_volume(int volume/*0..128*/)
{
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 128) {
        volume = 128;
    }
    if (audio_initialized && opt_sfx_enabled && sfx_track) {
        MIX_SetTrackGain(sfx_track, (float)volume / 128.0f);
    }

    if (opt_sfx_volume != volume) {
        log_message("SDLA: sfx volume %i\n", volume);
        opt_sfx_volume = volume;
    }
    return true;
}

#else /* !HAVE_SDL3MIXER */

int hw_audio_init(void)
{
    if (opt_audio_enabled) {
        log_warning("SDLA: no audio since this build was made with SDL3_mixer explicitly disabled!\n");
    }
    return 0;
}

void hw_audio_shutdown_pre(void)
{
}
void hw_audio_shutdown(void)
{
}
int hw_audio_set_sdlmixer_sf(const char *path)
{
    return 0;
}
int hw_audio_music_init(int mus_index, const uint8_t *data, uint32_t len)
{
    return 0;
}
void hw_audio_music_release(int mus_index)
{
}
void hw_audio_music_play(int mus_index)
{
}
void hw_audio_music_fadeout(void)
{
}
void hw_audio_music_stop(void)
{
}
bool hw_audio_music_volume(int volume/*0..128*/)
{
    return true;
}
int hw_audio_sfx_batch_start(int sfx_index_max)
{
    return 0;
}
int hw_audio_sfx_batch_end(void)
{
    return 0;
}
int hw_audio_sfx_init(int sfx_index, const uint8_t *data, uint32_t len)
{
    return 0;
}
int hw_audio_check_process(void)
{
    return 0;
}
void hw_audio_sfx_release(int sfx_index)
{
}
void hw_audio_sfx_play(int sfx_index)
{
}
void hw_audio_sfx_stop(void)
{
}
bool hw_audio_sfx_volume(int volume/*0..128*/)
{
    return true;
}
#endif /* HAVE_SDL3MIXER */
