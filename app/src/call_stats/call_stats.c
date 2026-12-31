#include "call_stats.h"

#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <aos/kernel.h>
#include <esphome_api/esphome_api.h>
#include <ulog/ulog.h>

#define TAG "call_stats"

// A call shortly after a near miss: somebody had to say it again.
#define REPEAT_MS 10000

enum { C_CALLS, C_TEXT, C_EMPTY, C_ERROR, C_NEAR, C_REPEAT, C_COUNT };

static const esphome_api_counter_t COUNTERS[C_COUNT] = {
    [C_CALLS]  = { "calls", "Aufrufe", "mdi:microphone-message" },
    [C_TEXT]   = { "calls_understood", "Aufrufe mit Befehl", "mdi:check-circle-outline" },
    [C_EMPTY]  = { "calls_empty", "Aufrufe ohne Befehl", "mdi:help-circle-outline" },
    [C_ERROR]  = { "calls_failed", "Aufrufe mit Fehler", "mdi:alert-circle-outline" },
    [C_NEAR]   = { "near_misses", "Fast erkannte Aufrufe", "mdi:ear-hearing-off" },
    [C_REPEAT] = { "calls_repeated", "Wiederholte Aufrufe", "mdi:repeat" },
};

static uint32_t s_count[C_COUNT];
static volatile uint32_t s_open = 0;  // a call still waits for its result
static volatile bool s_quiet = false;
static volatile bool s_running = false;
static volatile uint32_t s_near_ms = 0; // 0 = none
static aos_sem_t s_sem;
static bool s_ready = false;

static void add(int i)
{
    __atomic_add_fetch(&s_count[i], 1, __ATOMIC_RELAXED);
    if (s_ready) {
        aos_sem_signal(&s_sem);
    }
}

static void result(int i)
{
    if (__atomic_exchange_n(&s_open, 0, __ATOMIC_ACQ_REL)) {
        LOGI(TAG, "call: %s", COUNTERS[i].object_id);
        add(i);
    }
}

// Sending may wait for the network, the callers must not.
static void send_fn(void *arg)
{
    while (1) {
        aos_sem_wait(&s_sem, AOS_WAIT_FOREVER);
        for (int i = 0; i < C_COUNT; i++) {
            esphome_api_set_counter(i, __atomic_load_n(&s_count[i], __ATOMIC_RELAXED));
        }
    }
}

void call_stats_init(void)
{
    aos_task_t task;
    aos_sem_new(&s_sem, 0);
    esphome_api_set_counters(COUNTERS, C_COUNT);
    s_ready = aos_task_new_ext(&task, "stats", send_fn, NULL, 3072, AOS_DEFAULT_APP_PRI + 2) == 0;
}

void call_stats_turn_start(bool from_wake)
{
    result(C_ERROR); // the previous call never got one
    s_quiet = false;
    s_running = false;
    if (!from_wake) {
        return;
    }
    add(C_CALLS);
    uint32_t near = __atomic_exchange_n(&s_near_ms, 0, __ATOMIC_ACQ_REL);
    if (near != 0 && (uint32_t)aos_now_ms() - near < REPEAT_MS) {
        add(C_REPEAT);
    }
    __atomic_store_n(&s_open, 1, __ATOMIC_RELEASE);
}

void call_stats_turn_quiet(void)
{
    s_quiet = true;
}

void call_stats_turn_running(void)
{
    s_running = true;
}

void call_stats_turn_text(const char *text)
{
    if (s_running) {
        // The start of the recording may still contain the wake word.
        text += strspn(text, " .,!?");
        if (strncasecmp(text, "alexa", 5) == 0) {
            text += 5;
            text += strspn(text, " .,!?");
        }
        result(*text != '\0' ? C_TEXT : C_EMPTY);
    }
}

void call_stats_turn_error(const char *code)
{
    if (s_running) {
        result(s_quiet || strcmp(code, "stt-no-text-recognized") == 0 ? C_EMPTY : C_ERROR);
    }
}

void call_stats_turn_failed(void)
{
    result(C_ERROR);
}

void call_stats_near_miss(int score)
{
    LOGI(TAG, "wake word nearly recognized: %d %%", score);
    __atomic_store_n(&s_near_ms, (uint32_t)aos_now_ms() | 1, __ATOMIC_RELEASE);
    add(C_NEAR);
}
