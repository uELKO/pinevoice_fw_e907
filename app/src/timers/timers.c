#include <string.h>

#include <aos/kernel.h>
#include <esphome_api/esphome_proto.h>
#include <ulog/ulog.h>

#include "timers.h"
#include "../display/pwm_led/pwm_led.h"
#include "../player/app_player.h"
#include "../player/sound_profile.h"
#include <aos/kv.h>
#include <smart_audio.h>

#define TAG "timers"

#define TIMER_MAX        16
#define TIMER_ID_LEN     64
#define RING_INTERVAL_MS 1500
#define RING_MAX_MS      (5 * 60 * 1000)
// An alarm starts at the usual volume and rises, at least to ALARM_VOL_MIN.
#define ALARM_ID         "alarm"
#define ALARM_INTERVAL_MS 900
#define ALARM_VOL_STEP   3
#define ALARM_VOL_RISE   40
#define ALARM_VOL_MIN    70
#define ALARM_VOL_MAX    90
// HA normally sends FINISHED itself. Only ring on our own if that is overdue.
#define FINISH_GRACE_MS  3000

enum timer_state { T_FREE, T_RUNNING, T_PAUSED, T_RINGING, T_DISMISSED };

struct timer_entry {
    enum timer_state state;
    char id[TIMER_ID_LEN];
    char name[32];
    long long at_ms; // running: due, ringing: started, dismissed: when
};

// One more than HA can fill: the alarm always has its place.
#define TIMER_SLOTS (TIMER_MAX + 1)
static struct timer_entry s_timers[TIMER_SLOTS];
static struct timer_entry *const s_alarm = &s_timers[TIMER_MAX];
static aos_mutex_t s_lock;
static aos_sem_t s_wake;
static volatile bool s_ready = false; // buttons work before timers_init()

static struct timer_entry *find(const char *id)
{
    for (int i = 0; i < TIMER_SLOTS; i++) {
        if (s_timers[i].state != T_FREE && strcmp(s_timers[i].id, id) == 0) {
            return &s_timers[i];
        }
    }
    return NULL;
}

// A free slot, or the longest dismissed one.
static struct timer_entry *alloc_entry(void)
{
    struct timer_entry *best = NULL;
    for (int i = 0; i < TIMER_MAX; i++) {
        struct timer_entry *t = &s_timers[i];
        if (t->state == T_FREE) {
            return t;
        }
        if (t->state == T_DISMISSED && (best == NULL || t->at_ms < best->at_ms)) {
            best = t;
        }
    }
    return best;
}

bool timers_ringing(void)
{
    bool ringing = false;
    if (!s_ready) {
        return false;
    }
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    for (int i = 0; i < TIMER_SLOTS; i++) {
        ringing |= s_timers[i].state == T_RINGING;
    }
    aos_mutex_unlock(&s_lock);
    return ringing;
}

bool timers_dismiss(void)
{
    bool any = false;
    if (!s_ready) {
        return false;
    }
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    for (int i = 0; i < TIMER_SLOTS; i++) {
        if (s_timers[i].state == T_RINGING) {
            // Remembered, so a late FINISHED does not ring a second time.
            s_timers[i].state = T_DISMISSED;
            s_timers[i].at_ms = aos_now_ms();
            any = true;
        }
    }
    aos_mutex_unlock(&s_lock);
    if (any) {
        LOGI(TAG, "dismissed");
        aos_sem_signal(&s_wake);
        light_show_state_msg_send(LIGHT_SHOW_READY, NULL);
    }
    return any;
}

void timers_on_event(uint32_t event, const char *id, const char *name, uint32_t seconds_left, bool active)
{
    if (id[0] == '\0' || strlen(id) >= TIMER_ID_LEN) {
        LOGE(TAG, "bad timer id, ignored");
        return;
    }
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    struct timer_entry *t = find(id);
    if (event == ESPB_VA_TIMER_CANCELLED) {
        if (t) {
            t->state = T_FREE;
        }
    } else if (event == ESPB_VA_TIMER_FINISHED && t && (t->state == T_RINGING || t->state == T_DISMISSED)) {
        // Already rang on our own.
    } else {
        if (!t) {
            t = alloc_entry();
        }
        if (t) {
            strcpy(t->id, id);
            strncpy(t->name, name, sizeof(t->name) - 1);
            t->name[sizeof(t->name) - 1] = '\0';
            t->at_ms = aos_now_ms();
            if (event == ESPB_VA_TIMER_FINISHED) {
                t->state = T_RINGING;
            } else {
                t->state = active ? T_RUNNING : T_PAUSED;
                t->at_ms += (long long)seconds_left * 1000;
            }
        } else {
            LOGE(TAG, "too many timers");
        }
    }
    aos_mutex_unlock(&s_lock);
    LOGI(TAG, "event %u name='%s' left=%us active=%d", (unsigned)event, name, (unsigned)seconds_left, (int)active);
    aos_sem_signal(&s_wake);
}

static int saved_volume(void)
{
    int vol = SMART_AUDIO_DEFAULT_VOLUME;
    aos_kv_getint(VOLUME_SAVE_KV_NAME, &vol);
    return vol;
}

static int alarm_volume(int rings)
{
    int base = saved_volume();
    int top = base + ALARM_VOL_RISE;
    top = top < ALARM_VOL_MIN ? ALARM_VOL_MIN : top > ALARM_VOL_MAX ? ALARM_VOL_MAX : top;
    int vol = (base < 30 ? 30 : base) + rings * ALARM_VOL_STEP;
    return vol > top ? (top > base ? top : base) : vol;
}

void timers_ring_alarm(void)
{
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    s_alarm->state = T_RINGING;
    s_alarm->at_ms = aos_now_ms();
    strcpy(s_alarm->id, ALARM_ID);
    aos_mutex_unlock(&s_lock);
    aos_sem_signal(&s_wake);
}

static void timers_task(void *arg)
{
    (void)arg;
    int alarm_rings = 0;
    while (1) {
        bool ringing = false;
        bool pending = false;
        bool expired = false;
        bool alarm = false;
        long long now = aos_now_ms();

        aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
        for (int i = 0; i < TIMER_SLOTS; i++) {
            struct timer_entry *t = &s_timers[i];
            if (t->state == T_RUNNING && now >= t->at_ms + FINISH_GRACE_MS) {
                LOGW(TAG, "no FINISHED from HA, ringing locally");
                t->state = T_RINGING;
                t->at_ms = now;
            }
            if (t->state == T_RINGING && now - t->at_ms > RING_MAX_MS) {
                t->state = T_DISMISSED;
                t->at_ms = now;
                expired = true;
            }
            ringing |= t->state == T_RINGING;
            alarm |= t->state == T_RINGING && t == s_alarm;
            pending |= t->state == T_RUNNING;
        }
        aos_mutex_unlock(&s_lock);

        if (alarm) {
            sound_profile_set_volume(alarm_volume(alarm_rings++));
        } else if (alarm_rings > 0) {
            alarm_rings = 0;
            sound_profile_set_volume(saved_volume());
        }
        if (ringing) {
            light_show_state_msg_send(LIGHT_SHOW_ANSWER, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
            if (timers_ringing()) { // not dismissed in between
                local_audio_play("chime.opus");
            }
            // Woken early by a dismissal or a timer event.
            aos_sem_wait(&s_wake, alarm ? ALARM_INTERVAL_MS : RING_INTERVAL_MS);
        } else {
            if (expired) {
                light_show_state_msg_send(LIGHT_SHOW_READY, NULL);
            }
            aos_sem_wait(&s_wake, pending ? 500 : AOS_WAIT_FOREVER);
        }
    }
}

void timers_init(void)
{
    aos_task_t t;
    aos_mutex_new(&s_lock);
    aos_sem_new(&s_wake, 0);
    s_ready = true;
    aos_task_new_ext(&t, "timers", timers_task, NULL, 4096, AOS_DEFAULT_APP_PRI);
}
