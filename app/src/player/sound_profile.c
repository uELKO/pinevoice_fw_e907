#include "sound_profile.h"

#include <math.h>
#include <stdint.h>
#include <aos/kernel.h>
#include <board.h>

extern int volume2db2regval(int val);

// Biquads for the DAC's hardware equalizer at 48 kHz: b0, b1, b2, -a1, -a2,
// signed 20 bit, 1.0 = 0x20000. Fitted to a calibrated measurement (UMIK-1,
// 30 cm on axis) and tuned by ear: high pass 75 Hz, bass shelf +5.9 dB at
// 155 Hz, cuts around 450 Hz and above 2 kHz.
// The first stage also takes away 5.2 dB: without that headroom music with a
// lot of bass clips inside the equalizer. Cuts come first, the boost last.
static const uint32_t s_music_eq[] = {
    0x117a4, 0xdd0b7, 0x117a4, 0x3f9b5, 0xe063f,
    0x092a8, 0xfccb2, 0x001ae, 0x236f9, 0xf6800,
    0x1ca3d, 0xcb913, 0x1a15e, 0x346ed, 0xe9465,
    0x1c5a3, 0xd3eb7, 0x17e09, 0x2c149, 0xebc54,
    0x1f392, 0xc2ba0, 0x1e27b, 0x3d460, 0xe29f4,
    0x1d0c2, 0xdf6c9, 0x17f7f, 0x20937, 0xeafbf,
    0x1f9c1, 0xc23cf, 0x1e2fc, 0x3dc31, 0xe2343,
    0x2062d, 0xc21e0, 0x1e4b6, 0x3de20, 0xe151d,
    0x20149, 0xc0667, 0x1f89c, 0x3f9ac, 0xe062e,
};

static const uint32_t s_flat_eq[] = { 0x20000, 0, 0, 0, 0 };

// The equalizer costs about 14 dB of loudness, a volume step is 0.5 dB. Above
// the knee the rest of the range is squeezed in, there is no more to add.
#define MUSIC_VOL_OFFSET 28
#define MUSIC_VOL_KNEE   50

// Above the knee the hardware has little left, so music is also driven into a
// limiter, up to this much at full volume.
#define MUSIC_DRIVE_DB   8.0f
#define LIMIT_LEVEL      32000.0f
#define LIMIT_RELEASE    0.99990f // per frame at 48 kHz, about 0.2 s

static aos_mutex_t s_lock;
static volatile float s_drive = 1.0f; // 1 = effect off
static bool s_music = false;
static int s_vol = 0;

static void lock(void)
{
    if (!aos_mutex_is_valid(&s_lock)) {
        aos_mutex_new(&s_lock); // first call comes from the main task at boot
    }
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
}

static void apply_volume(void)
{
    int v = s_vol;
    if (s_music && v > 0) {
        const int knee_out = MUSIC_VOL_KNEE + MUSIC_VOL_OFFSET;
        v = v <= MUSIC_VOL_KNEE ? v + MUSIC_VOL_OFFSET
                                : knee_out + (v - MUSIC_VOL_KNEE) * (100 - knee_out) / (100 - MUSIC_VOL_KNEE);
    }
    float over = s_vol > MUSIC_VOL_KNEE ? (float)(s_vol - MUSIC_VOL_KNEE) / (100 - MUSIC_VOL_KNEE) : 0;
    s_drive = s_music ? powf(10.0f, over * MUSIC_DRIVE_DB / 20.0f) : 1.0f;
    volume2db2regval(v);
}

static volatile uint32_t s_last_audio_ms = 0; // 32 bit: read and written in one go

long long sound_profile_last_audio_ms(void)
{
    long long now = aos_now_ms();
    return now - (uint32_t)((uint32_t)now - s_last_audio_ms);
}

// Called by the sound driver for everything that is played, see bl606p_drv.c.
// Peak limiter: comes down at once and recovers slowly.
int snd_out_effect(const int16_t *in, int16_t *out, int frames, int channels, int commit)
{
    static float s_env = 0;
    static float drive = 1.0f;

    if (!commit) {
        s_last_audio_ms = (uint32_t)aos_now_ms();
        // Both passes over the same audio must agree.
        drive = s_drive;
        if (drive <= 1.001f) {
            s_env = 0;
            return 0;
        }
    }
    float env = s_env;
    for (int i = 0; i < frames; i++) {
        float peak = 0;
        for (int c = 0; c < channels; c++) {
            float a = fabsf(in[i * channels + c] * drive);
            peak = a > peak ? a : peak;
        }
        env = peak > env ? peak : env * LIMIT_RELEASE;
        float gain = env > LIMIT_LEVEL ? drive * LIMIT_LEVEL / env : drive;
        for (int c = 0; c < channels; c++) {
            out[i * channels + c] = (int16_t)(in[i * channels + c] * gain);
        }
    }
    if (commit) {
        s_env = env;
    }
    return 1;
}

void sound_profile_set_volume(int vol)
{
    lock();
    s_vol = vol < 0 ? 0 : vol > 100 ? 100 : vol;
    apply_volume();
    aos_mutex_unlock(&s_lock);
}

void sound_profile_set_music(bool music)
{
    lock();
    if (music != s_music) {
        s_music = music;
        // Never loud and unfiltered at the same time.
        if (music) {
            board_eq_set_param((void *)s_music_eq, sizeof(s_music_eq));
            apply_volume();
        } else {
            apply_volume();
            board_eq_set_param((void *)s_flat_eq, sizeof(s_flat_eq));
        }
    }
    aos_mutex_unlock(&s_lock);
}
