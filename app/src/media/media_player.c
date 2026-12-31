#include "media_player.h"

#include <stdio.h>
#include <string.h>
#include <aos/kernel.h>
#include <aos/kv.h>
#include <ulog/ulog.h>
#include <player.h>
#include <smart_audio.h>
#include <esphome_api/esphome_api.h>
#include <esphome_api/esphome_proto.h>

#include "../player/auto_volume.h"
#include "../player/sound_profile.h"
#include "../mqtt/mqtt_client.h"
#include "../timers/timers.h"
#include "../wyoming/wyoming.h"

#define TAG "media"

// Silence between the end of an answer and the music coming back. Also covers
// the short gap between the wake sound and the listening state.
#define RESUME_DELAY_MS 700
#define VOLUME_STEP     10
#define URL_MAX_LEN     1024

typedef enum { DEV_STOPPED, DEV_PLAYING, DEV_HELD } dev_state_t;

static player_t *s_player;
static aos_sem_t s_sem;
static aos_mutex_t s_lock;     // guards the player and everything below
static bool s_ready = false;

static uint32_t s_want = ESPB_MEDIA_STATE_IDLE; // what Home Assistant asked for
static volatile dev_state_t s_dev = DEV_STOPPED; // what the player does
static bool s_start_pending = false;             // s_url must be (re)started
static char s_url[URL_MAX_LEN];
static long long s_hold_until = 0;
static bool s_muted = false;

// Set from the player's own task, which must not take s_lock.
static volatile uint8_t s_ended = 0;
static volatile bool s_volume_changed = false;

static int saved_volume(void)
{
    int vol = SMART_AUDIO_DEFAULT_VOLUME;
    aos_kv_getint(VOLUME_SAVE_KV_NAME, &vol);
    return vol;
}

static void report(void)
{
    esphome_api_set_media_player_state(s_want, saved_volume() / 100.0f, s_muted);
}

static void player_event(void *user, uint8_t type, const void *data, uint32_t len)
{
    if (type == PLAYER_EVENT_ERROR || type == PLAYER_EVENT_FINISH) {
        LOGD(TAG, "player event %u", (unsigned)type);
        s_ended = type;
        aos_sem_signal(&s_sem);
    }
}

// Something else needs the speaker or the microphone.
static bool speaker_busy(void)
{
    return wyoming_is_voice_busy() || timers_ringing() || smtaudio_get_state() == SMTAUDIO_STATE_PLAYING;
}

static void stop_locked(void)
{
    if (s_dev != DEV_STOPPED) {
        player_stop(s_player);
        s_dev = DEV_STOPPED;
        sound_profile_set_music(false);
    }
    s_ended = 0;
}

static void pause_locked(void)
{
    if (s_dev != DEV_PLAYING) {
        return;
    }
    if (player_pause(s_player) == 0) {
        s_dev = DEV_HELD;
        sound_profile_set_music(false);
    } else {
        // Still connecting: start over later instead of talking over it.
        LOGW(TAG, "pause failed, will restart the stream");
        stop_locked();
        s_start_pending = true;
    }
}

void media_player_hold(void)
{
    if (!s_ready) {
        return;
    }
    s_hold_until = aos_now_ms() + RESUME_DELAY_MS;
    // Bounded: this runs on the microphone task when the wake word is heard.
    if (aos_mutex_lock(&s_lock, 1000) != 0) {
        LOGW(TAG, "hold: player busy");
        return;
    }
    pause_locked();
    aos_mutex_unlock(&s_lock);
}

bool media_player_is_active(void)
{
    return s_want != ESPB_MEDIA_STATE_IDLE;
}

static void set_volume(int vol)
{
    vol = vol < 0 ? 0 : vol > 100 ? 100 : vol;
    smtaudio_vol_set(vol);
    sound_profile_set_volume(vol);
    s_muted = false;
    auto_volume_notify_manual_change();
    mqtt_client_notify_volume_changed();
}

static void set_mute(bool mute)
{
    s_volume_changed = false; // an older change must not undo this
    s_muted = mute;
    sound_profile_set_volume(mute ? 0 : saved_volume());
}

void media_player_notify_volume(void)
{
    if (s_ready) {
        // MQTT calls this on the TCP/IP task, where sending on a socket would
        // deadlock: leave it to media_task.
        s_volume_changed = true;
        aos_sem_signal(&s_sem);
    }
}

// Runs on the esphome_api connection task: only records the wish.
static void on_command(const esphome_api_media_command_t *cmd)
{
    if (cmd->media_url && cmd->media_url[0] && cmd->announcement) {
        wyoming_play_announcement(cmd->media_url);
        return;
    }

    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    if (cmd->has_volume) {
        set_volume((int)(cmd->volume * 100.0f + 0.5f));
    }
    if (cmd->media_url && cmd->media_url[0]) {
        if (strlen(cmd->media_url) >= sizeof(s_url)) {
            LOGE(TAG, "url too long");
        } else {
            strcpy(s_url, cmd->media_url);
            s_start_pending = true;
            s_want = ESPB_MEDIA_STATE_PLAYING;
        }
    } else if (cmd->has_command) {
        uint32_t c = cmd->command;
        if (c == ESPB_MEDIA_CMD_TOGGLE) {
            c = s_want == ESPB_MEDIA_STATE_PLAYING ? ESPB_MEDIA_CMD_PAUSE : ESPB_MEDIA_CMD_PLAY;
        }
        switch (c) {
        case ESPB_MEDIA_CMD_PLAY:
            if (s_want == ESPB_MEDIA_STATE_PAUSED) {
                s_want = ESPB_MEDIA_STATE_PLAYING;
            }
            break;
        case ESPB_MEDIA_CMD_PAUSE:
            if (s_want == ESPB_MEDIA_STATE_PLAYING) {
                s_want = ESPB_MEDIA_STATE_PAUSED;
            }
            break;
        case ESPB_MEDIA_CMD_STOP:
            s_want = ESPB_MEDIA_STATE_IDLE;
            break;
        case ESPB_MEDIA_CMD_MUTE:
            set_mute(true);
            break;
        case ESPB_MEDIA_CMD_UNMUTE:
            set_mute(false);
            break;
        case ESPB_MEDIA_CMD_VOLUME_UP:
            set_volume(saved_volume() + VOLUME_STEP);
            break;
        case ESPB_MEDIA_CMD_VOLUME_DOWN:
            set_volume(saved_volume() - VOLUME_STEP);
            break;
        default:
            LOGW(TAG, "command %u not supported", (unsigned)c);
            break;
        }
    }
    aos_mutex_unlock(&s_lock);
    report();
    aos_sem_signal(&s_sem);
}

static void media_task(void *arg)
{
    while (1) {
        aos_sem_wait(&s_sem, media_player_is_active() ? 100 : AOS_WAIT_FOREVER);

        bool changed = false;
        aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);

        if (s_volume_changed) {
            s_volume_changed = false;
            s_muted = false;
            changed = true;
        }

        // An end that belongs to a stream about to be replaced is ignored.
        if (s_ended && !s_start_pending && s_dev != DEV_STOPPED) {
            LOGI(TAG, "%s", s_ended == PLAYER_EVENT_ERROR ? "stream failed" : "stream finished");
            stop_locked();
            s_want = ESPB_MEDIA_STATE_IDLE;
            changed = true;
        }

        if (s_want == ESPB_MEDIA_STATE_IDLE) {
            stop_locked();
            s_start_pending = false;
        } else {
            long long now = aos_now_ms();
            if (speaker_busy()) {
                s_hold_until = now + RESUME_DELAY_MS;
            }
            if (s_want == ESPB_MEDIA_STATE_PAUSED || now < s_hold_until) {
                pause_locked();
            } else if (s_start_pending) {
                stop_locked();
                s_start_pending = false;
                LOGI(TAG, "playing %s", s_url);
                s_dev = DEV_PLAYING;
                sound_profile_set_music(true);
                if (player_play(s_player, s_url, 0) != 0) {
                    LOGE(TAG, "could not start");
                    s_ended = PLAYER_EVENT_ERROR;
                } else if (aos_now_ms() < s_hold_until) {
                    pause_locked(); // the wake word came in meanwhile
                }
            } else if (s_dev == DEV_HELD) {
                s_dev = DEV_PLAYING;
                sound_profile_set_music(true);
                if (player_resume(s_player) != 0) {
                    LOGE(TAG, "could not resume");
                    s_ended = PLAYER_EVENT_ERROR;
                }
            }
        }
        aos_mutex_unlock(&s_lock);
        if (changed) {
            report();
        }
    }
}

void media_player_init(void)
{
    if (s_ready) {
        return;
    }
    ply_conf_t cnf;
    player_conf_init(&cnf);
    cnf.resample_rate = 48000;
    cnf.rcv_timeout = 15 * 1000; // ffmpeg in HA needs a moment to start
    cnf.event_cb = player_event;
    s_player = player_new(&cnf);
    if (!s_player || aos_mutex_new(&s_lock) != 0 || aos_sem_new(&s_sem, 0) != 0) {
        LOGE(TAG, "init failed");
        return;
    }
    aos_task_t task;
    if (aos_task_new_ext(&task, "media", media_task, NULL, 4096, AOS_DEFAULT_APP_PRI) != 0) {
        LOGE(TAG, "no task");
        return;
    }
    s_ready = true;
    report();
    esphome_api_set_media_player_callback(on_command);
}
