#include "snapcast.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <aos/cli.h>
#include <aos/kernel.h>
#include <aos/kv.h>
#include <cJSON.h>
#include <esphome_api/esphome_api.h>
#include <lwip/sockets.h>
#include <output/ao.h>
#include <smart_audio.h>
#include <ulog/ulog.h>

#include "../media/media_player.h"
#include "../player/sound_profile.h"

#define TAG "snapcast"

extern uint64_t csi_tick_get_us(void);

#define PORT        1704
#define RETRY_MS    15000
#define RATE        48000
#define RING_FRAMES (1 << 17) // 2.7 s, mono
#define PAYLOAD_MAX 32768

enum { MSG_CODEC = 1, MSG_CHUNK = 2, MSG_SETTINGS = 3, MSG_TIME = 4, MSG_HELLO = 5, MSG_CLIENT_INFO = 7 };

typedef struct __attribute__((packed)) {
    uint16_t type, id, refers_to;
    int32_t  sent_sec, sent_usec, received_sec, received_usec;
    uint32_t size;
} header_t;

static uint8_t s_mac[6];
static bool s_ready = false;
static aos_mutex_t s_lock; // guards everything up to the next blank line
static int16_t *s_ring;
static int64_t s_first, s_end;   // frames in the ring, on the server's time line
static int64_t s_next;           // next frame to be played
static bool s_locked = false;    // s_next is valid
static int32_t s_buffer_us = 1000000, s_latency_us = 0;
static double s_offset, s_slope; // server time - our time, at s_offset_at
static int64_t s_offset_at;
static bool s_clock_ok = false;

static volatile bool s_format_ok = false;
static volatile bool s_server_muted = false;
static volatile uint32_t s_chunk_ms = 0; // when the last audio arrived
static volatile bool s_have_chunk = false;
static volatile uint32_t s_hold_until = 0;
static volatile bool s_audible = false;  // target of the fade
static volatile bool s_playing = false;
static volatile bool s_volume_changed = false;
static volatile float s_error_us = 0;    // smoothed, + = we are late
static volatile uint32_t s_resyncs = 0;
static volatile float s_ppm = 0;
static volatile int s_rtt_us = 0;

static int64_t now_us(void)
{
    // The two halves of the counter are read separately.
    while (1) {
        int64_t a = (int64_t)csi_tick_get_us();
        int64_t b = (int64_t)csi_tick_get_us();
        if (b >= a && b - a < 1000) {
            return b;
        }
    }
}

static uint32_t now_ms(void)
{
    return (uint32_t)aos_now_ms();
}

/* ---- clock of the server ---- */

#define SAMPLES 64
static struct { int64_t at; double diff; int rtt; } s_samples[SAMPLES];
static int s_sample_count, s_sample_pos;

static void clock_reset(void)
{
    s_sample_count = s_sample_pos = 0;
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    s_clock_ok = false;
    s_locked = false;
    aos_mutex_unlock(&s_lock);
}

// Line through the samples with a short round trip: the others were delayed
// one way by the WiFi and would shift the result.
static void clock_sample(int64_t at, double diff, int rtt)
{
    s_samples[s_sample_pos].at = at;
    s_samples[s_sample_pos].diff = diff;
    s_samples[s_sample_pos].rtt = rtt;
    s_sample_pos = (s_sample_pos + 1) % SAMPLES;
    if (s_sample_count < SAMPLES) {
        s_sample_count++;
    }

    // The better third, so that it goes on when the network gets slower.
    int limit = 0;
    for (int i = 0; i < s_sample_count; i++) {
        int shorter = 0;
        for (int k = 0; k < s_sample_count; k++) {
            shorter += s_samples[k].rtt < s_samples[i].rtt;
        }
        if (shorter <= s_sample_count / 3 && s_samples[i].rtt > limit) {
            limit = s_samples[i].rtt;
        }
    }
    double st = 0, sd = 0, stt = 0, std = 0, tmin = 0;
    int n = 0;
    for (int i = 0; i < s_sample_count; i++) {
        if (s_samples[i].rtt > limit) {
            continue;
        }
        double t = (double)(s_samples[i].at - at), d = s_samples[i].diff - diff;
        st += t;
        sd += d;
        stt += t * t;
        std += t * d;
        tmin = t < tmin ? t : tmin;
        n++;
    }
    double slope = 0, mt = st / n, md = sd / n, var = stt - st * mt;
    if (n >= 8 && tmin < -20e6 && var > 0) {
        slope = (std - st * md) / var;
        slope = slope > 500e-6 ? 500e-6 : slope < -500e-6 ? -500e-6 : slope;
    }
    s_rtt_us = rtt;
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    s_offset = diff + md - slope * mt;
    s_slope = slope;
    s_offset_at = at;
    s_clock_ok = s_sample_count >= 5;
    aos_mutex_unlock(&s_lock);
}

// Caller holds s_lock.
static int64_t to_server_us(int64_t us)
{
    return us + (int64_t)(s_offset + s_slope * (double)(us - s_offset_at));
}

/* ---- audio ---- */

// The media player's closed library has a loudness curve of its own (+3 dB at
// 180 Hz, up to +10 dB above 5 kHz), and the equalizer in sound_profile.c was
// tuned by ear on top of it. This is that curve, measured with the UMIK-1, so
// that music sounds the same both ways. b0, b1, b2, a1, a2 at 48 kHz.
static const float CURVE[][5] = {
    { 1.0311034f, -2.0341265f, 1.0035313f, -1.9803080f, 0.9808028f },
    { 1.5853981f, -1.6297145f, 0.3777286f, -0.7867614f, 0.1201735f },
    { 1.1056718f, -1.3424354f, 0.6561283f, -1.3424354f, 0.7618001f },
    { 0.9103388f, -0.6607034f, 0.5644351f, -0.6607034f, 0.4747739f },
    { 1.3061509f, -0.4727662f, 0.2888572f, -0.4727662f, 0.5950081f },
};
#define STAGES        (int)(sizeof(CURVE) / sizeof(CURVE[0]))
#define LIMIT_LEVEL   32000.0f
#define LIMIT_RELEASE 0.9999f // per frame, about 0.2 s

static void shape(float *x, int n, bool reset)
{
    static float z[STAGES][2];
    static float env = 0;
    if (reset) {
        memset(z, 0, sizeof(z));
        env = 0;
    }
    for (int s = 0; s < STAGES; s++) {
        const float *c = CURVE[s];
        float z1 = z[s][0], z2 = z[s][1];
        for (int i = 0; i < n; i++) {
            float in = x[i], out = c[0] * in + z1;
            z1 = c[1] * in - c[3] * out + z2;
            z2 = c[2] * in - c[4] * out;
            x[i] = out;
        }
        z[s][0] = z1;
        z[s][1] = z2;
    }
    for (int i = 0; i < n; i++) {
        float a = x[i] < 0 ? -x[i] : x[i];
        env = a > env ? a : env * LIMIT_RELEASE;
        if (env > LIMIT_LEVEL) {
            x[i] *= LIMIT_LEVEL / env;
        }
    }
}

static void ring_put(int64_t ts_us, const int16_t *pcm, int frames)
{
    static float x[PAYLOAD_MAX / 4];
    static int64_t expected = 0;
    for (int i = 0; i < frames; i++) {
        x[i] = (pcm[2 * i] + pcm[2 * i + 1]) * 0.5f;
    }
    shape(x, frames, ts_us - expected > 100000 || ts_us - expected < -100000);
    expected = ts_us + (int64_t)frames * 1000000 / RATE;
    int64_t at = (ts_us * (RATE / 1000) + 500) / 1000;
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    int64_t gap = at - s_end;
    if (at < s_first || gap > RING_FRAMES / 2) {
        s_first = s_end = at; // a new piece of music
    } else if (gap < -48) {
        s_end = at;
    } else {
        // Up to 1 ms is rounding.
        while (gap > 48 && s_end < at) {
            s_ring[s_end++ & (RING_FRAMES - 1)] = 0;
        }
    }
    for (int i = 0; i < frames; i++) {
        s_ring[s_end++ & (RING_FRAMES - 1)] = (int16_t)x[i];
    }
    if (s_end - s_first > RING_FRAMES) {
        s_first = s_end - RING_FRAMES;
    }
    aos_mutex_unlock(&s_lock);
}

#define RESYNC_US   5000  // more than this is not steered but jumped
#define FADE_FRAMES 1440.0f

// Called by the sound driver for everything on its way to the DAC, see
// bl606p_drv.c. play_us: when the first frame will be heard, in our time. The
// driver may take less than offered, so nothing is kept unless commit is set.
int snd_out_mix(const int16_t *in, int16_t *out, int frames, int channels, int64_t play_us, int commit)
{
    static float gain = 0;
    static int64_t start;
    static int off;
    static bool audible;

    if (!s_playing) {
        gain = 0;
        return 0;
    }
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    if (!commit) {
        audible = s_audible; // must not change until the commit
        start = s_next;
        if (!s_clock_ok) {
            start = s_end;
        } else {
            int64_t want_us = to_server_us(play_us) - s_buffer_us + s_latency_us;
            int64_t want = want_us * (RATE / 1000) / 1000;
            float late = (float)(want - s_next) * (1e6f / RATE);
            if (!s_locked) {
                off = 99;
            } else if (late > RESYNC_US || late < -RESYNC_US) {
                off++;
            } else {
                off = 0;
                s_error_us += (late - s_error_us) * 0.05f;
            }
            if (off > 3) {
                start = want;
                s_next = want;
                s_locked = true;
                s_error_us = 0;
                s_resyncs++;
                off = 0;
            }
        }
    }
    const float step = (audible ? 1.0f : -1.0f) / FADE_FRAMES;
    float g = gain;
    for (int i = 0; i < frames; i++) {
        int64_t k = start + i;
        g += step;
        g = g > 1.0f ? 1.0f : g < 0.0f ? 0.0f : g;
        int v = k >= s_first && k < s_end ? (int)(s_ring[k & (RING_FRAMES - 1)] * g) : 0;
        for (int c = 0; c < channels; c++) {
            int s = in[i * channels + c] + v;
            out[i * channels + c] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
        }
    }
    if (commit) {
        gain = g;
        s_next = start + frames;
        start = s_next;
    }
    aos_mutex_unlock(&s_lock);
    return 1;
}

/* ---- speed of the audio clock ---- */

// Fraction of the audio PLL: one step is 11 ppm. It drives the DAC and the
// microphones alike.
#define PLL_REG     (*(volatile uint32_t *)0x20008768)
#define PLL_MASK    0x7ffffu
#define PLL_NOMINAL 90597
#define PPM_MAX     400.0f
#define KP          0.1f    // ppm per us: an error is gone after some 10 s
#define KI          0.0025f

static void set_ppm(float ppm)
{
    static float rest = 0; // steps are coarse, the average has to be right
    float want = PLL_NOMINAL * ppm / 1e6f + rest;
    int step = (int)(want + (want < 0 ? -0.5f : 0.5f));
    rest = want - step;
    uint32_t v = (PLL_REG & ~PLL_MASK) | (uint32_t)(PLL_NOMINAL + step);
    if (v != PLL_REG) {
        PLL_REG = v;
    }
}

static void steer(float dt)
{
    static float learned = 0; // difference of the crystals, kept between songs
    float e = s_error_us;
    learned += KI * e * dt;
    learned = learned > PPM_MAX ? PPM_MAX : learned < -PPM_MAX ? -PPM_MAX : learned;
    float ppm = learned + KP * e;
    ppm = ppm > PPM_MAX ? PPM_MAX : ppm < -PPM_MAX ? -PPM_MAX : ppm;
    s_ppm = ppm;
    set_ppm(ppm);
}

bool snapcast_is_playing(void)
{
    return s_playing;
}

void snapcast_hold(void)
{
    if (s_playing) {
        s_hold_until = now_ms() + 700;
        s_audible = false;
    }
}

// The music itself is added in snd_out_mix(). This task keeps the output
// running with silence and decides whether the music may be heard.
static void play_task(void *arg)
{
    static int16_t silence[RATE / 100 * 2];
    ao_cls_t *ao = NULL;
    uint32_t steered = 0;

    while (1) {
        uint32_t now = now_ms();
        bool fresh = s_have_chunk && (int32_t)(now - s_chunk_ms) < (s_buffer_us - s_latency_us) / 1000 + 300;
        if (!fresh && (int32_t)(now_ms() - s_chunk_ms) > 10000) {
            s_have_chunk = false;
        }
        bool want = fresh && !media_player_is_active();
        if (want && !ao) {
            ao_conf_t cnf;
            ao_conf_init(&cnf);
            cnf.resample_rate = RATE;
            ao = ao_open(sf_make_channel(2) | sf_make_rate(RATE) | sf_make_bit(16) | sf_make_signed(1), &cnf);
            if (!ao) {
                LOGE(TAG, "no audio output");
                aos_msleep(2000);
                continue;
            }
            ao_start(ao);
            aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
            s_locked = false;
            aos_mutex_unlock(&s_lock);
            s_hold_until = now;
            steered = now;
            s_playing = true;
            LOGI(TAG, "playing");
        } else if (!want && ao) {
            s_audible = false;
            aos_msleep(60);
            s_playing = false;
            sound_profile_set_music(false);
            ao_stop(ao);
            ao_close(ao);
            ao = NULL;
            set_ppm(0);
            LOGI(TAG, "stopped");
        }
        if (!ao) {
            aos_msleep(50);
            continue;
        }
        if (media_player_speaker_busy()) {
            s_hold_until = now + 700;
        }
        bool audible = (int32_t)(now - s_hold_until) >= 0;
        if (audible != s_audible || audible) {
            // Another player may have switched the equalizer off meanwhile.
            sound_profile_set_music(audible);
        }
        s_audible = audible && !s_server_muted;
        if (now - steered >= 100) {
            steer((now - steered) / 1000.0f);
            steered = now;
        }
        ao_write(ao, (const uint8_t *)silence, sizeof(silence));
    }
}

/* ---- connection ---- */

static bool send_all(int fd, const void *data, int len)
{
    const uint8_t *p = data;
    while (len > 0) {
        int n = send(fd, p, len, 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= n;
    }
    return true;
}

static bool send_msg(int fd, uint16_t type, const void *payload, int len)
{
    static uint16_t id = 0;
    static uint8_t buf[600];
    header_t h = { .type = type, .id = ++id, .size = (uint32_t)len };
    if (len > (int)(sizeof(buf) - sizeof(h))) {
        return false;
    }
    int64_t t = now_us();
    h.sent_sec = (int32_t)(t / 1000000);
    h.sent_usec = (int32_t)(t % 1000000);
    memcpy(buf, &h, sizeof(h));
    memcpy(buf + sizeof(h), payload, len);
    return send_all(fd, buf, sizeof(h) + len);
}

static bool send_json(int fd, uint16_t type, const char *json)
{
    uint8_t buf[512];
    uint32_t n = strlen(json);
    memcpy(buf, &n, 4);
    memcpy(buf + 4, json, n);
    return send_msg(fd, type, buf, 4 + n);
}

static bool send_volume(int fd)
{
    char json[64];
    snprintf(json, sizeof(json), "{\"volume\":%d,\"muted\":%s}", media_player_get_volume(), s_server_muted ? "true" : "false");
    return send_json(fd, MSG_CLIENT_INFO, json);
}

static bool send_hello(int fd)
{
    char json[400], mac[18];
    snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", s_mac[0], s_mac[1], s_mac[2], s_mac[3], s_mac[4], s_mac[5]);
    snprintf(json, sizeof(json),
             "{\"Arch\":\"riscv32\",\"ClientName\":\"PineVoice\",\"HostName\":\"PineVoice-%02x%02x%02x\",\"ID\":\"%s\","
             "\"Instance\":1,\"MAC\":\"%s\",\"OS\":\"PineVoice\",\"SnapStreamProtocolVersion\":2,\"Version\":\"0.32.0\"}",
             s_mac[3], s_mac[4], s_mac[5], mac, mac);
    return send_json(fd, MSG_HELLO, json);
}

// Returns 1, 0 on a timeout before the first byte, -1 on failure.
static int recv_all(int fd, void *data, int len)
{
    uint8_t *p = data;
    int got = 0, waits = 0;
    while (got < len) {
        int n = recv(fd, p + got, len - got, 0);
        if (n > 0) {
            got += n;
            waits = 0;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (got == 0) {
                return 0;
            }
            if (++waits > 50) {
                return -1;
            }
        } else {
            return -1;
        }
    }
    return 1;
}

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static void on_codec(const uint8_t *p, uint32_t len)
{
    s_format_ok = false;
    uint32_t n = len >= 4 ? rd32(p) : 0;
    if (n > 16 || len < 4 + n + 4 + 44) {
        LOGE(TAG, "unknown codec header");
        return;
    }
    const uint8_t *wav = p + 4 + n + 4;
    uint32_t rate = rd32(wav + 24), fmt = rd32(wav + 32); // block align | bits << 16
    uint16_t channels = (uint16_t)(rd32(wav + 20) >> 16);
    if (n != 3 || memcmp(p + 4, "pcm", 3) != 0 || rate != RATE || channels != 2 || (fmt >> 16) != 16) {
        LOGE(TAG, "only PCM 48000:16:2 is supported, set it in the server (got %.*s)", (int)n, (const char *)p + 4);
        return;
    }
    s_format_ok = true;
}

static void on_settings(const uint8_t *p, uint32_t len, bool use_volume)
{
    static char json[512];
    uint32_t n = len >= 4 ? rd32(p) : 0;
    if (n == 0 || n > len - 4 || n >= sizeof(json)) {
        return;
    }
    memcpy(json, p + 4, n);
    json[n] = '\0';
    LOGI(TAG, "settings %s", json);
    cJSON *j = cJSON_Parse(json);
    cJSON *buffer = cJSON_GetObjectItem(j, "bufferMs"), *latency = cJSON_GetObjectItem(j, "latency");
    cJSON *volume = cJSON_GetObjectItem(j, "volume"), *muted = cJSON_GetObjectItem(j, "muted");
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    if (cJSON_IsNumber(buffer) && buffer->valueint > 0 && buffer->valueint <= 2500) {
        s_buffer_us = buffer->valueint * 1000;
    }
    if (cJSON_IsNumber(latency)) {
        s_latency_us = latency->valueint * 1000;
    }
    aos_mutex_unlock(&s_lock);
    s_server_muted = cJSON_IsTrue(muted);
    if (use_volume && cJSON_IsNumber(volume) && volume->valueint != media_player_get_volume()) {
        media_player_set_volume(volume->valueint);
    }
    cJSON_Delete(j);
}

static void run_connection(int fd)
{
    static uint8_t payload[PAYLOAD_MAX] __attribute__((aligned(4)));
    header_t h;
    uint32_t connected = now_ms(), time_at = 0, heard = connected;
    int asked = 0;

    if (!send_hello(fd) || !send_volume(fd)) {
        return;
    }
    s_volume_changed = false;
    while (1) {
        uint32_t now = now_ms();
        if (now - time_at >= (asked < 10 ? 100 : 1000)) {
            const int32_t zero[2] = { 0, 0 };
            if (!send_msg(fd, MSG_TIME, zero, sizeof(zero))) {
                return;
            }
            time_at = now;
            asked++;
        }
        if (s_volume_changed) {
            s_volume_changed = false;
            if (!send_volume(fd)) {
                return;
            }
        }
        if (now - heard > 6000) {
            LOGW(TAG, "server is silent");
            return;
        }
        int r = recv_all(fd, &h, sizeof(h));
        int64_t at = now_us();
        if (r == 0) {
            continue;
        }
        if (r < 0 || h.size > sizeof(payload) || (h.size && recv_all(fd, payload, h.size) != 1)) {
            return;
        }
        heard = now_ms();
        if (h.type == MSG_CHUNK && s_format_ok && h.size >= 12) {
            uint32_t n = rd32(payload + 8);
            if (n <= h.size - 12) {
                ring_put((int64_t)(int32_t)rd32(payload) * 1000000 + (int32_t)rd32(payload + 4), (const int16_t *)(payload + 12), n / 4);
                s_chunk_ms = heard;
                s_have_chunk = true;
            }
        } else if (h.type == MSG_TIME && h.size >= 8) {
            // latency = received by the server - sent by us, in both clocks
            double there = (int32_t)rd32(payload) * 1e6 + (int32_t)rd32(payload + 4);
            double back = (double)at - ((double)h.sent_sec * 1e6 + h.sent_usec);
            double rtt = there + back;
            if (rtt >= 0 && rtt < 500000) {
                clock_sample(at, (there - back) / 2, (int)rtt);
            }
        } else if (h.type == MSG_SETTINGS) {
            // At first the server sends the volume it remembers, ours counts.
            on_settings(payload, h.size, now_ms() - connected > 2000);
        } else if (h.type == MSG_CODEC) {
            on_codec(payload, h.size);
        }
    }
}

static void net_task(void *arg)
{
    bool told = false;
    while (1) {
        uint32_t addr = esphome_api_get_peer_addr();
        if (addr == 0) {
            aos_msleep(2000);
            continue;
        }
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_in to;
            memset(&to, 0, sizeof(to));
            to.sin_family = AF_INET;
            to.sin_port = htons(PORT);
            to.sin_addr.s_addr = addr;
            struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 }, stv = { .tv_sec = 5, .tv_usec = 0 };
            int one = 1;
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            if (connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0) {
                LOGI(TAG, "connected");
                told = false;
                clock_reset();
                s_format_ok = false;
                run_connection(fd);
                LOGW(TAG, "connection lost");
            } else if (!told) {
                told = true;
                LOGI(TAG, "no Snapcast server on the Home Assistant host");
            }
            lwip_close(fd);
        }
        aos_msleep(told ? RETRY_MS : 2000);
    }
}

void snapcast_notify_volume(void)
{
    s_volume_changed = true;
}

static void cmd_snapcast(char *buf, int len, int argc, char **argv)
{
    int64_t ahead;
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    ahead = s_end - s_next;
    aos_mutex_unlock(&s_lock);
    printf("snapcast playing=%d audible=%d clock=%d late_us=%d ppm=%d resyncs=%u rtt_us=%d drift_ppm=%d ahead_ms=%d\r\n",
           s_playing, s_audible, s_clock_ok, (int)s_error_us, (int)s_ppm, (unsigned)s_resyncs, s_rtt_us,
           (int)(s_slope * 1e6), s_locked ? (int)(ahead / 48) : 0);
}

void snapcast_init(const uint8_t mac[6])
{
    static const struct cli_command cmd = { "snapcast", "state of the synchronized music", cmd_snapcast };
    int on = 1;
    aos_kv_getint("snapcast", &on);
    if (!on || s_ready) {
        return;
    }
    memcpy(s_mac, mac, 6);
    s_ring = aos_zalloc(RING_FRAMES * sizeof(int16_t));
    if (!s_ring || aos_mutex_new(&s_lock) != 0) {
        LOGE(TAG, "init failed");
        return;
    }
    aos_task_t task;
    aos_task_new_ext(&task, "snap_play", play_task, NULL, 4096, AOS_DEFAULT_APP_PRI - 6);
    aos_task_new_ext(&task, "snap_net", net_task, NULL, 6144, AOS_DEFAULT_APP_PRI - 4);
    aos_cli_register_command(&cmd);
    s_ready = true;
}
