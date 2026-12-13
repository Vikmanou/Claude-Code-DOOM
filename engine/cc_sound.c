// Pure-C, zero-header-dependency audio backend for cc-doom.
// Implements DOOM's DG_sound_module (16-channel stereo DMX PCM SFX mixer)
// and DG_music_module (DOOM native MUS 140Hz polyphonic FM/percussion synth).
// Outputs 22050 Hz 16-bit stereo PCM via dlopen("libpulse-simple.so.0")
// (works seamlessly on PipeWire / PulseAudio) and silently disables itself
// when no audio server is reachable.

#include "config.h"
#include "doomtype.h"
#include "i_sound.h"
#include "m_misc.h"
#include "w_wad.h"
#include "z_zone.h"

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define AUDIO_RATE 22050
#define AUDIO_CHUNK 256
#define MAX_SFX_CHANNELS 16
#define MAX_MUS_VOICES 24
#define NUM_MUS_CHANS 16

int use_libsamplerate = 0;
float libsamplerate_scale = 0.65f;

void I_InitTimidityConfig(void) {}

// ---- PulseAudio simple ABI via dlopen --------------------------------------

typedef struct pa_simple pa_simple;

typedef struct {
    int format;
    uint32_t rate;
    uint8_t channels;
} pa_sample_spec_compat;

typedef struct {
    uint32_t maxlength;
    uint32_t tlength;
    uint32_t prebuf;
    uint32_t minreq;
    uint32_t fragsize;
} pa_buffer_attr_compat;

typedef pa_simple *(*fn_pa_simple_new)(
    const char *server,
    const char *name,
    int dir,
    const char *dev,
    const char *stream_name,
    const pa_sample_spec_compat *ss,
    const void *map,
    const pa_buffer_attr_compat *attr,
    int *error);
typedef int (*fn_pa_simple_write)(pa_simple *s, const void *data, size_t bytes, int *error);
typedef void (*fn_pa_simple_free)(pa_simple *s);

static void *pa_lib = NULL;
static fn_pa_simple_new p_pa_simple_new = NULL;
static fn_pa_simple_write p_pa_simple_write = NULL;
static fn_pa_simple_free p_pa_simple_free = NULL;
static pa_simple *pa_handle = NULL;
static FILE *dump_fp = NULL;

static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t audio_thread;
static volatile int audio_running = 0;
static volatile int audio_muted = 0;
static int audio_inited = 0;

int CC_IsMuted(void) { return audio_muted; }

void CC_SetMuted(int muted)
{
    audio_muted = muted ? 1 : 0;
}

int CC_ToggleMute(void)
{
    audio_muted = !audio_muted;
    return audio_muted;
}

// ---- DMX SFX mixer ---------------------------------------------------------

typedef struct {
    int16_t *samples;
    uint32_t length;
    uint32_t rate;
} cached_sfx_t;

typedef struct {
    int active;
    const cached_sfx_t *sfx;
    uint64_t pos_fp;   // 32.32 fixed-point sample position
    uint64_t step_fp;  // 32.32 step per output sample
    int left_vol;      // 0..127
    int right_vol;     // 0..127
} sfx_channel_t;

static sfx_channel_t sfx_ch[MAX_SFX_CHANNELS];
static boolean sfx_use_prefix = true;

static void compute_stereo(int vol, int sep, int *lvol, int *rvol)
{
    if (vol < 0) vol = 0;
    if (vol > 127) vol = 127;
    if (sep < 0) sep = 0;
    if (sep > 254) sep = 254;
    // Authentic DOOM quadratic stereo separation curve
    int sep_r = sep + 1;
    int sep_l = 256 - sep_r;
    *lvol = vol - (vol * sep_r * sep_r) / 65536;
    *rvol = vol - (vol * sep_l * sep_l) / 65536;
}

static cached_sfx_t *load_sfx(sfxinfo_t *sfxinfo)
{
    if (sfxinfo->driver_data != NULL)
        return (cached_sfx_t *)sfxinfo->driver_data;

    int lumpnum = sfxinfo->lumpnum;
    if (lumpnum < 0 || lumpnum >= (int)numlumps)
        return NULL;

    int lumplen = W_LumpLength(lumpnum);
    if (lumplen < 8)
        return NULL;

    const uint8_t *data = (const uint8_t *)W_CacheLumpNum(lumpnum, PU_STATIC);
    if (!data)
        return NULL;

    uint16_t fmt = (uint16_t)(data[0] | (data[1] << 8));
    uint16_t rate = (uint16_t)(data[2] | (data[3] << 8));
    uint32_t count = (uint32_t)data[4] | ((uint32_t)data[5] << 8) |
                     ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);

    if (fmt != 3 || rate < 4000 || rate > 48000) {
        W_ReleaseLumpNum(lumpnum);
        return NULL;
    }

    if (count > (uint32_t)(lumplen - 8))
        count = (uint32_t)(lumplen - 8);

    // Strip standard 16-byte DMX pre/post padding when present
    uint32_t start = 0;
    uint32_t len = count;
    if (len > 32) {
        start = 16;
        len -= 32;
    }
    if (len == 0) {
        W_ReleaseLumpNum(lumpnum);
        return NULL;
    }

    cached_sfx_t *cs = (cached_sfx_t *)malloc(sizeof(cached_sfx_t));
    if (!cs) {
        W_ReleaseLumpNum(lumpnum);
        return NULL;
    }
    cs->samples = (int16_t *)malloc(len * sizeof(int16_t));
    if (!cs->samples) {
        free(cs);
        W_ReleaseLumpNum(lumpnum);
        return NULL;
    }
    for (uint32_t i = 0; i < len; i++) {
        int s = (int)data[8 + start + i] - 128;
        cs->samples[i] = (int16_t)(s << 8);
    }
    cs->length = len;
    cs->rate = rate;

    W_ReleaseLumpNum(lumpnum);
    sfxinfo->driver_data = cs;
    return cs;
}

// ---- DOOM MUS Music Synthesizer --------------------------------------------

typedef struct {
    uint8_t *data;
    int len;
    int score_start;
    int score_len;
} mus_song_t;

typedef struct {
    int active;
    int chan;
    int note;
    int velocity;
    int program;
    int is_perc;
    double phase;
    double mod_phase;
    double freq;
    double env;
    int releasing;
    double age;
    uint32_t rng;
} mus_voice_t;

static mus_song_t *mus_current = NULL;
static int mus_pos = 0;
static int mus_playing = 0;
static int mus_looping = 0;
static int mus_paused = 0;
static int mus_volume = 64; // 0..127
static double mus_delay_samples = 0.0;
static uint8_t mus_chan_vol[NUM_MUS_CHANS];
static uint8_t mus_chan_pan[NUM_MUS_CHANS];
static uint8_t mus_chan_prog[NUM_MUS_CHANS];
static uint8_t mus_chan_lastvel[NUM_MUS_CHANS];
static double mus_chan_bend[NUM_MUS_CHANS];
static mus_voice_t mus_voices[MAX_MUS_VOICES];

static void mus_reset_state(void)
{
    memset(mus_voices, 0, sizeof(mus_voices));
    for (int i = 0; i < NUM_MUS_CHANS; i++) {
        mus_chan_vol[i] = 100;
        mus_chan_pan[i] = 64;
        mus_chan_prog[i] = 0;
        mus_chan_lastvel[i] = 100;
        mus_chan_bend[i] = 1.0;
    }
    mus_delay_samples = 0.0;
}

static void mus_note_off(int chan, int note)
{
    for (int i = 0; i < MAX_MUS_VOICES; i++) {
        if (mus_voices[i].active && mus_voices[i].chan == chan && mus_voices[i].note == note) {
            mus_voices[i].releasing = 1;
        }
    }
}

static void mus_note_on(int chan, int note, int vel)
{
    int slot = -1;
    double best_age = -1.0;
    for (int i = 0; i < MAX_MUS_VOICES; i++) {
        if (!mus_voices[i].active) {
            slot = i;
            break;
        }
        if (mus_voices[i].releasing && mus_voices[i].age > best_age) {
            best_age = mus_voices[i].age;
            slot = i;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < MAX_MUS_VOICES; i++) {
            if (mus_voices[i].age > best_age) {
                best_age = mus_voices[i].age;
                slot = i;
            }
        }
    }
    if (slot < 0) slot = 0;

    mus_voice_t *v = &mus_voices[slot];
    v->active = 1;
    v->chan = chan;
    v->note = note;
    v->velocity = vel;
    v->program = mus_chan_prog[chan];
    v->is_perc = (chan == 15);
    v->phase = 0.0;
    v->mod_phase = 0.0;
    v->freq = 440.0 * pow(2.0, ((double)note - 69.0) / 12.0);
    v->env = 1.0;
    v->releasing = 0;
    v->age = 0.0;
    v->rng = 0x12345678u ^ (uint32_t)(note * 2654435761u + slot * 97u);
}

static void mus_step_events(void)
{
    if (!mus_current || !mus_playing || mus_paused)
        return;

    const uint8_t *buf = mus_current->data;
    int end = mus_current->score_start + mus_current->score_len;
    if (end > mus_current->len) end = mus_current->len;

    int guard = 0;
    while (mus_playing && mus_delay_samples <= 0.0 && guard++ < 512) {
        if (mus_pos >= end) {
            if (mus_looping) {
                mus_pos = mus_current->score_start;
                mus_reset_state();
            } else {
                mus_playing = 0;
            }
            return;
        }

        uint8_t ev = buf[mus_pos++];
        int last = (ev & 0x80) != 0;
        int type = (ev >> 4) & 0x07;
        int chan = ev & 0x0F;

        switch (type) {
        case 0: // Release note
            if (mus_pos < end) {
                int note = buf[mus_pos++] & 0x7F;
                mus_note_off(chan, note);
            }
            break;
        case 1: // Play note
            if (mus_pos < end) {
                uint8_t d = buf[mus_pos++];
                int note = d & 0x7F;
                int vel = mus_chan_lastvel[chan];
                if ((d & 0x80) && mus_pos < end) {
                    vel = buf[mus_pos++] & 0x7F;
                    mus_chan_lastvel[chan] = (uint8_t)vel;
                }
                mus_note_on(chan, note, vel);
            }
            break;
        case 2: // Pitch bend
            if (mus_pos < end) {
                int bend = buf[mus_pos++];
                double semis = ((double)(bend - 128) / 128.0) * 2.0;
                mus_chan_bend[chan] = pow(2.0, semis / 12.0);
            }
            break;
        case 3: // System event
            if (mus_pos < end) {
                int sys = buf[mus_pos++] & 0x7F;
                if (sys == 10 || sys == 11 || sys == 14) {
                    for (int i = 0; i < MAX_MUS_VOICES; i++)
                        if (mus_voices[i].chan == chan) mus_voices[i].active = 0;
                }
            }
            break;
        case 4: // Controller
            if (mus_pos + 1 < end) {
                int ctrl = buf[mus_pos++] & 0x7F;
                int val = buf[mus_pos++] & 0x7F;
                if (ctrl == 0) mus_chan_prog[chan] = (uint8_t)val;
                else if (ctrl == 3) mus_chan_vol[chan] = (uint8_t)val;
                else if (ctrl == 4) mus_chan_pan[chan] = (uint8_t)val;
            }
            break;
        case 6: // Score end
            if (mus_looping) {
                mus_pos = mus_current->score_start;
                mus_reset_state();
            } else {
                mus_playing = 0;
            }
            return;
        default:
            break;
        }

        if (last) {
            uint32_t ticks = 0;
            uint8_t b;
            int shift_guard = 0;
            do {
                if (mus_pos >= end) break;
                b = buf[mus_pos++];
                ticks = (ticks << 7) | (b & 0x7F);
            } while ((b & 0x80) && shift_guard++ < 4);
            // MUS timing is 140 ticks per second
            mus_delay_samples += (double)ticks * ((double)AUDIO_RATE / 140.0);
        }
    }
}

static inline double render_mus_voice(mus_voice_t *v)
{
    const double dt = 1.0 / (double)AUDIO_RATE;
    const double two_pi = 6.283185307179586;
    v->age += dt;

    if (v->is_perc) {
        v->rng = v->rng * 1664525u + 1013904223u;
        double noise = ((double)((int32_t)(v->rng >> 16) - 32768)) / 32768.0;
        double out = 0.0;
        if (v->note == 35 || v->note == 36) { // Bass kick
            double f = 55.0 + 110.0 * exp(-v->age * 35.0);
            v->phase += two_pi * f * dt;
            out = sin(v->phase) * exp(-v->age * 16.0) * 1.4;
            if (v->age > 0.25) v->active = 0;
        } else if (v->note == 38 || v->note == 40) { // Snare
            v->phase += two_pi * 185.0 * dt;
            out = (sin(v->phase) * 0.45 + noise * 0.65) * exp(-v->age * 18.0);
            if (v->age > 0.22) v->active = 0;
        } else if (v->note == 42 || v->note == 44) { // Closed hi-hat
            out = noise * exp(-v->age * 45.0) * 0.45;
            if (v->age > 0.08) v->active = 0;
        } else if (v->note == 46 || v->note == 49 || v->note == 51 || v->note == 57) { // Cymbal/open hat
            out = noise * exp(-v->age * 7.5) * 0.4;
            if (v->age > 0.45) v->active = 0;
        } else { // Toms / misc perc
            double f = 90.0 + (double)(v->note % 24) * 8.0;
            v->phase += two_pi * f * exp(-v->age * 5.0) * dt;
            out = (sin(v->phase) * 0.7 + noise * 0.2) * exp(-v->age * 14.0);
            if (v->age > 0.25) v->active = 0;
        }
        return out;
    }

    // 2-operator FM voice tuned by GM instrument family (AdLib/OPL2 vibe)
    double f = v->freq * mus_chan_bend[v->chan];
    int prog = v->program;
    double mod_ratio = 2.0;
    double mod_index = 1.4;
    double decay_rate = 1.8;
    double release_rate = 14.0;

    if (prog >= 32 && prog <= 39) { // Bass
        mod_ratio = 1.0; mod_index = 2.2; decay_rate = 3.2;
    } else if (prog >= 24 && prog <= 31) { // Guitar (DOOM metal!)
        mod_ratio = 2.0; mod_index = 2.8; decay_rate = 2.4;
    } else if (prog >= 56 && prog <= 71) { // Brass / Reeds
        mod_ratio = 1.0; mod_index = 2.0; decay_rate = 0.8;
    } else if ((prog >= 40 && prog <= 55) || (prog >= 80 && prog <= 95)) { // Strings / Synth pad
        mod_ratio = 1.0; mod_index = 1.1; decay_rate = 0.4; release_rate = 6.0;
    } else { // Piano / Organ / Keys
        mod_ratio = 2.0; mod_index = 1.3; decay_rate = 2.0;
    }

    if (v->releasing) {
        v->env *= (1.0 - release_rate * dt);
        if (v->env < 0.004) {
            v->active = 0;
            return 0.0;
        }
    } else {
        double target = (decay_rate < 1.0) ? 0.65 : 0.22;
        v->env = target + (v->env - target) * (1.0 - decay_rate * dt);
        if (v->age > 4.0) v->releasing = 1;
    }

    double attack = v->age < 0.008 ? (v->age / 0.008) : 1.0;
    v->phase += two_pi * f * dt;
    v->mod_phase += two_pi * (f * mod_ratio) * dt;
    if (v->phase > two_pi) v->phase -= two_pi;
    if (v->mod_phase > two_pi) v->mod_phase -= two_pi;

    double mod = sin(v->mod_phase) * mod_index * v->env;
    return sin(v->phase + mod) * v->env * attack;
}

// ---- Audio mixer thread ----------------------------------------------------

static void *audio_thread_fn(void *arg)
{
    (void)arg;
    int16_t out[AUDIO_CHUNK * 2];

    while (audio_running) {
        memset(out, 0, sizeof(out));

        pthread_mutex_lock(&audio_lock);
        if (!audio_muted) {
            double mus_gain = ((double)mus_volume / 127.0) * 2600.0;

            for (int i = 0; i < AUDIO_CHUNK; i++) {
                int32_t mix_l = 0;
                int32_t mix_r = 0;

                // Mix DMX SFX channels
                for (int c = 0; c < MAX_SFX_CHANNELS; c++) {
                    sfx_channel_t *ch = &sfx_ch[c];
                    if (!ch->active) continue;
                    uint32_t idx = (uint32_t)(ch->pos_fp >> 32);
                    if (idx >= ch->sfx->length) {
                        ch->active = 0;
                        continue;
                    }
                    int32_t s0 = ch->sfx->samples[idx];
                    int32_t s1 = (idx + 1 < ch->sfx->length) ? ch->sfx->samples[idx + 1] : 0;
                    uint32_t frac = (uint32_t)((ch->pos_fp >> 16) & 0xFFFF);
                    int32_t s = s0 + (((s1 - s0) * (int32_t)frac) >> 16);

                    mix_l += (s * ch->left_vol) >> 8;
                    mix_r += (s * ch->right_vol) >> 8;
                    ch->pos_fp += ch->step_fp;
                }

                // Step & mix MUS music
                if (mus_playing && !mus_paused && mus_volume > 0) {
                    if (mus_delay_samples <= 0.0)
                        mus_step_events();
                    mus_delay_samples -= 1.0;

                    double ml = 0.0, mr = 0.0;
                    for (int v = 0; v < MAX_MUS_VOICES; v++) {
                        if (!mus_voices[v].active) continue;
                        double sample = render_mus_voice(&mus_voices[v]);
                        int ch = mus_voices[v].chan;
                        double amp = ((double)mus_voices[v].velocity / 127.0) *
                                     ((double)mus_chan_vol[ch] / 127.0);
                        double pan = (double)mus_chan_pan[ch] / 127.0;
                        ml += sample * amp * (1.0 - pan * 0.5);
                        mr += sample * amp * (0.5 + pan * 0.5);
                    }
                    mix_l += (int32_t)(ml * mus_gain);
                    mix_r += (int32_t)(mr * mus_gain);
                }

                // Soft-clamp to 16-bit signed
                if (mix_l > 32767) mix_l = 32767;
                else if (mix_l < -32768) mix_l = -32768;
                if (mix_r > 32767) mix_r = 32767;
                else if (mix_r < -32768) mix_r = -32768;

                out[i * 2] = (int16_t)mix_l;
                out[i * 2 + 1] = (int16_t)mix_r;
            }
        }
        pthread_mutex_unlock(&audio_lock);

        if (dump_fp) {
            fwrite(out, 1, sizeof(out), dump_fp);
        }
        if (pa_handle) {
            int err = 0;
            if (p_pa_simple_write(pa_handle, out, sizeof(out), &err) < 0) {
                break;
            }
        } else if (dump_fp) {
            // Pace real-time when recording audio without an audio server
            usleep((useconds_t)((AUDIO_CHUNK * 1000000ULL) / AUDIO_RATE));
        } else {
            break;
        }
    }
    return NULL;
}

static int ensure_audio_started(void)
{
    if (audio_inited)
        return (pa_handle != NULL || dump_fp != NULL);
    audio_inited = 1;

    const char *dump_path = getenv("CC_DOOM_AUDIO_DUMP");
    if (dump_path && dump_path[0]) {
        dump_fp = fopen(dump_path, "wb");
    }

    pa_lib = dlopen("libpulse-simple.so.0", RTLD_LAZY);
    if (pa_lib) {
        p_pa_simple_new = (fn_pa_simple_new)dlsym(pa_lib, "pa_simple_new");
        p_pa_simple_write = (fn_pa_simple_write)dlsym(pa_lib, "pa_simple_write");
        p_pa_simple_free = (fn_pa_simple_free)dlsym(pa_lib, "pa_simple_free");
        if (p_pa_simple_new && p_pa_simple_write && p_pa_simple_free) {
            pa_sample_spec_compat ss = { 3 /* PA_SAMPLE_S16LE */, AUDIO_RATE, 2 };
            pa_buffer_attr_compat attr = {
                (uint32_t)-1,
                AUDIO_CHUNK * 4 * 4, // ~46 ms low-latency buffer
                (uint32_t)-1,
                (uint32_t)-1,
                (uint32_t)-1
            };
            int err = 0;
            pa_handle = p_pa_simple_new(NULL, "DOOM", 1 /* PA_STREAM_PLAYBACK */,
                                        NULL, "cc-doom", &ss, NULL, &attr, &err);
        }
        if (!pa_handle) {
            dlclose(pa_lib);
            pa_lib = NULL;
        }
    }

    if (!pa_handle && !dump_fp) {
        return 0;
    }

    audio_running = 1;
    if (pthread_create(&audio_thread, NULL, audio_thread_fn, NULL) != 0) {
        audio_running = 0;
        if (pa_handle && p_pa_simple_free) {
            p_pa_simple_free(pa_handle);
            pa_handle = NULL;
        }
        if (dump_fp) {
            fclose(dump_fp);
            dump_fp = NULL;
        }
        return 0;
    }
    return 1;
}

void CC_ShutdownAudio(void)
{
    if (audio_running) {
        audio_running = 0;
        pthread_join(audio_thread, NULL);
    }
    if (pa_handle && p_pa_simple_free) {
        p_pa_simple_free(pa_handle);
        pa_handle = NULL;
    }
    if (pa_lib) {
        dlclose(pa_lib);
        pa_lib = NULL;
    }
    if (dump_fp) {
        fclose(dump_fp);
        dump_fp = NULL;
    }
}

// ---- DG_sound_module callbacks ---------------------------------------------

static snddevice_t cc_sound_devices[] = {
    SNDDEVICE_SB,
    SNDDEVICE_PAS,
    SNDDEVICE_GUS,
    SNDDEVICE_WAVEBLASTER,
    SNDDEVICE_SOUNDCANVAS,
    SNDDEVICE_AWE32,
};

static boolean CC_SfxInit(boolean use_sfx_prefix)
{
    sfx_use_prefix = use_sfx_prefix;
    memset(sfx_ch, 0, sizeof(sfx_ch));
    ensure_audio_started();
    return true;
}

static void CC_SfxShutdown(void)
{
    CC_ShutdownAudio();
}

static int CC_GetSfxLumpNum(sfxinfo_t *sfx)
{
    char namebuf[16];
    if (sfx->link != NULL)
        sfx = sfx->link;
    if (sfx_use_prefix)
        M_snprintf(namebuf, sizeof(namebuf), "ds%s", sfx->name);
    else
        M_StringCopy(namebuf, sfx->name, sizeof(namebuf));
    int num = W_CheckNumForName(namebuf);
    if (num < 0)
        num = W_CheckNumForName("dspistol");
    return num;
}

static void CC_SfxUpdate(void) {}

static void CC_SfxUpdateParams(int channel, int vol, int sep)
{
    if (channel < 0 || channel >= MAX_SFX_CHANNELS) return;
    pthread_mutex_lock(&audio_lock);
    if (sfx_ch[channel].active) {
        compute_stereo(vol, sep, &sfx_ch[channel].left_vol, &sfx_ch[channel].right_vol);
    }
    pthread_mutex_unlock(&audio_lock);
}

static int CC_SfxStart(sfxinfo_t *sfxinfo, int channel, int vol, int sep)
{
    if (channel < 0 || channel >= MAX_SFX_CHANNELS) return -1;
    cached_sfx_t *cs = load_sfx(sfxinfo);
    if (!cs) return -1;

    int lvol, rvol;
    compute_stereo(vol, sep, &lvol, &rvol);
    uint64_t step = (((uint64_t)cs->rate) << 32) / AUDIO_RATE;

    pthread_mutex_lock(&audio_lock);
    sfx_ch[channel].sfx = cs;
    sfx_ch[channel].pos_fp = 0;
    sfx_ch[channel].step_fp = step;
    sfx_ch[channel].left_vol = lvol;
    sfx_ch[channel].right_vol = rvol;
    sfx_ch[channel].active = 1;
    pthread_mutex_unlock(&audio_lock);
    return channel;
}

static void CC_SfxStop(int channel)
{
    if (channel < 0 || channel >= MAX_SFX_CHANNELS) return;
    pthread_mutex_lock(&audio_lock);
    sfx_ch[channel].active = 0;
    pthread_mutex_unlock(&audio_lock);
}

static boolean CC_SfxIsPlaying(int channel)
{
    if (channel < 0 || channel >= MAX_SFX_CHANNELS) return false;
    pthread_mutex_lock(&audio_lock);
    boolean playing = sfx_ch[channel].active ? true : false;
    pthread_mutex_unlock(&audio_lock);
    return playing;
}

static void CC_SfxCache(sfxinfo_t *sounds, int num_sounds)
{
    (void)sounds; (void)num_sounds;
}

sound_module_t DG_sound_module = {
    cc_sound_devices,
    arrlen(cc_sound_devices),
    CC_SfxInit,
    CC_SfxShutdown,
    CC_GetSfxLumpNum,
    CC_SfxUpdate,
    CC_SfxUpdateParams,
    CC_SfxStart,
    CC_SfxStop,
    CC_SfxIsPlaying,
    CC_SfxCache,
};

// ---- DG_music_module callbacks ---------------------------------------------

static snddevice_t cc_music_devices[] = {
    SNDDEVICE_SB,
    SNDDEVICE_ADLIB,
    SNDDEVICE_GENMIDI,
    SNDDEVICE_GUS,
    SNDDEVICE_SOUNDCANVAS,
};

static boolean CC_MusInit(void)
{
    ensure_audio_started();
    pthread_mutex_lock(&audio_lock);
    mus_reset_state();
    pthread_mutex_unlock(&audio_lock);
    return true;
}

static void CC_MusShutdown(void)
{
    pthread_mutex_lock(&audio_lock);
    mus_playing = 0;
    mus_current = NULL;
    pthread_mutex_unlock(&audio_lock);
}

static void CC_MusSetVolume(int volume)
{
    if (volume < 0) volume = 0;
    if (volume > 127) volume = 127;
    pthread_mutex_lock(&audio_lock);
    mus_volume = volume;
    pthread_mutex_unlock(&audio_lock);
}

static void CC_MusPause(void)
{
    pthread_mutex_lock(&audio_lock);
    mus_paused = 1;
    pthread_mutex_unlock(&audio_lock);
}

static void CC_MusResume(void)
{
    pthread_mutex_lock(&audio_lock);
    mus_paused = 0;
    pthread_mutex_unlock(&audio_lock);
}

static void *CC_MusRegister(void *data, int len)
{
    if (!data || len < 16) return NULL;
    const uint8_t *b = (const uint8_t *)data;
    if (b[0] != 'M' || b[1] != 'U' || b[2] != 'S' || b[3] != 0x1A)
        return NULL;

    int score_len = (int)(b[4] | (b[5] << 8));
    int score_start = (int)(b[6] | (b[7] << 8));
    if (score_start >= len || score_len <= 0)
        return NULL;

    mus_song_t *song = (mus_song_t *)malloc(sizeof(mus_song_t));
    if (!song) return NULL;
    song->data = (uint8_t *)malloc((size_t)len);
    if (!song->data) {
        free(song);
        return NULL;
    }
    memcpy(song->data, data, (size_t)len);
    song->len = len;
    song->score_start = score_start;
    song->score_len = score_len;
    return song;
}

static void CC_MusUnRegister(void *handle)
{
    mus_song_t *song = (mus_song_t *)handle;
    if (!song) return;
    pthread_mutex_lock(&audio_lock);
    if (mus_current == song) {
        mus_playing = 0;
        mus_current = NULL;
    }
    pthread_mutex_unlock(&audio_lock);
    free(song->data);
    free(song);
}

static void CC_MusPlay(void *handle, boolean looping)
{
    mus_song_t *song = (mus_song_t *)handle;
    pthread_mutex_lock(&audio_lock);
    mus_current = song;
    mus_looping = looping ? 1 : 0;
    mus_paused = 0;
    mus_reset_state();
    if (song) {
        mus_pos = song->score_start;
        mus_playing = 1;
    } else {
        mus_playing = 0;
    }
    pthread_mutex_unlock(&audio_lock);
}

static void CC_MusStop(void)
{
    pthread_mutex_lock(&audio_lock);
    mus_playing = 0;
    mus_reset_state();
    pthread_mutex_unlock(&audio_lock);
}

static boolean CC_MusIsPlaying(void)
{
    pthread_mutex_lock(&audio_lock);
    boolean p = mus_playing ? true : false;
    pthread_mutex_unlock(&audio_lock);
    return p;
}

static void CC_MusPoll(void) {}

music_module_t DG_music_module = {
    cc_music_devices,
    arrlen(cc_music_devices),
    CC_MusInit,
    CC_MusShutdown,
    CC_MusSetVolume,
    CC_MusPause,
    CC_MusResume,
    CC_MusRegister,
    CC_MusUnRegister,
    CC_MusPlay,
    CC_MusStop,
    CC_MusIsPlaying,
    CC_MusPoll,
};
