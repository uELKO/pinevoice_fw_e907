#include "alarms.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <aos/cli.h>
#include <aos/kernel.h>
#include <aos/kv.h>
#include <ntp.h>
#include <ulog/ulog.h>
#include <esphome_api/esphome_api.h>

#include "../timers/timers.h"

#define TAG "alarms"

#define ALARMS_KV      "alarms"
#define LAST_KV        "alarm_last"
#define ALARMS_MAX     32
#define LIST_LEN       (ALARMS_MAX * 11 + 1) // "1798700000," each
// Still worth ringing after a short outage, later it only confuses.
#define LATE_S         600
#define TIME_REFRESH_S 3600
// Without Home Assistant the time comes from the internet.
#define NTP_AFTER_S    60
#define NTP_SERVER     "de.pool.ntp.org"
#define EPOCH_MIN      1790000000u

static aos_mutex_t s_lock; // guards everything below
static uint32_t s_alarms[ALARMS_MAX]; // 0 = free
static long long s_offset_ms = 0;     // epoch minus uptime, 0 = unknown
static int s_last = 0;                 // the latest one that was due
static bool s_ready = false;

static uint32_t now_epoch(void)
{
    return s_offset_ms ? (uint32_t)((s_offset_ms + aos_now_ms()) / 1000) : 0;
}

void alarms_set_time(uint32_t epoch)
{
    if (!s_ready || epoch < EPOCH_MIN) {
        return;
    }
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    s_offset_ms = (long long)epoch * 1000 - aos_now_ms();
    aos_mutex_unlock(&s_lock);
}

// Caller holds s_lock.
static void save(void)
{
    static char list[LIST_LEN];
    size_t n = 0;
    list[0] = '\0';
    for (int i = 0; i < ALARMS_MAX; i++) {
        if (s_alarms[i]) {
            n += snprintf(list + n, sizeof(list) - n, "%u,", (unsigned)s_alarms[i]);
        }
    }
    static char stored[LIST_LEN];
    if (aos_kv_getstring(ALARMS_KV, stored, sizeof(stored)) <= 0) {
        stored[0] = '\0';
    }
    if (strcmp(stored, list) == 0) {
        return;
    }
    // KV does not take an empty string.
    if ((list[0] ? aos_kv_setstring(ALARMS_KV, list) : aos_kv_del(ALARMS_KV)) < 0) {
        LOGE(TAG, "could not store the alarms");
    }
}

// Caller holds s_lock.
static int parse(const char *list)
{
    int n = 0;
    memset(s_alarms, 0, sizeof(s_alarms));
    while (*list && n < ALARMS_MAX) {
        char *end;
        unsigned long v = strtoul(list, &end, 10);
        if (end == list) {
            list++; // separator
            continue;
        }
        // HA may send one again that has just rung.
        if (v >= EPOCH_MIN && v > (unsigned long)s_last) {
            s_alarms[n++] = (uint32_t)v;
        }
        list = end;
    }
    return n;
}

// Replaces the whole list. Runs on the esphome_api connection task.
static void on_set_alarms(const char *list)
{
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    int n = parse(list);
    save();
    aos_mutex_unlock(&s_lock);
    LOGI(TAG, "%d alarms set", n);
}

static bool time_known(void)
{
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    bool known = s_offset_ms != 0;
    aos_mutex_unlock(&s_lock);
    return known;
}

static void alarms_task(void *arg)
{
    long long next_time_ms = 0;
    long long next_ntp_ms = NTP_AFTER_S * 1000;
    while (1) {
        aos_msleep(500);
        long long up = aos_now_ms();
        // Asked again soon as long as there is no answer.
        if (up >= next_time_ms) {
            bool sent = esphome_api_request_time();
            next_time_ms = up + (sent && time_known() ? TIME_REFRESH_S * 1000LL : 10 * 1000);
        }
        if (!time_known() && up >= next_ntp_ms) {
            next_ntp_ms = up + NTP_AFTER_S * 1000;
            if (ntp_sync_time(NTP_SERVER) == 0 && !time_known()) {
                alarms_set_time((uint32_t)time(NULL));
                LOGI(TAG, "time from the internet");
            }
        }

        bool ring = false;
        aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
        uint32_t now = now_epoch();
        for (int i = 0; now && i < ALARMS_MAX; i++) {
            if (s_alarms[i] && now >= s_alarms[i]) {
                ring = ring || now - s_alarms[i] < LATE_S;
                LOGI(TAG, "alarm due, %u s late", (unsigned)(now - s_alarms[i]));
                if ((uint32_t)s_last < s_alarms[i]) {
                    s_last = (int)s_alarms[i];
                    aos_kv_setint(LAST_KV, s_last);
                }
                s_alarms[i] = 0;
                // Stored before it rings: a crash must not ring it forever.
                save();
            }
        }
        aos_mutex_unlock(&s_lock);
        if (ring) {
            timers_ring_alarm();
        }
    }
}

static void cmd_alarms(char *wbuf, int wbuf_len, int argc, char **argv)
{
    if (argc == 2) {
        on_set_alarms(argv[1]);
    }
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    uint32_t now = now_epoch();
    printf("now %u\r\n", (unsigned)now);
    for (int i = 0; i < ALARMS_MAX; i++) {
        if (s_alarms[i]) {
            printf("alarm %u in %d s\r\n", (unsigned)s_alarms[i], (int)(s_alarms[i] - now));
        }
    }
    aos_mutex_unlock(&s_lock);
}

void alarms_init(void)
{
    static char list[LIST_LEN];
    if (s_ready || aos_mutex_new(&s_lock) != 0) {
        return;
    }
    aos_kv_getint(LAST_KV, &s_last);
    if (aos_kv_getstring(ALARMS_KV, list, sizeof(list)) > 0) {
        LOGI(TAG, "%d alarms from memory", parse(list));
    }
    s_ready = true;
    esphome_api_set_time_callback(alarms_set_time);
    esphome_api_set_alarms_callback(on_set_alarms);
    aos_task_t task;
    aos_task_new_ext(&task, "alarms", alarms_task, NULL, 4096, AOS_DEFAULT_APP_PRI);
    static const struct cli_command cmd = { "alarms", "show or set the alarms: alarms [epoch,epoch]", cmd_alarms };
    aos_cli_register_command(&cmd);
}
