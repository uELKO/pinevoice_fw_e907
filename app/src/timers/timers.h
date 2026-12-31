#ifndef APP_TIMERS_H_
#define APP_TIMERS_H_

#include <stdbool.h>
#include <stdint.h>

// Voice timers. Home Assistant owns them and sends every change; this side
// keeps a copy, rings, and also rings on its own if HA is unreachable when a
// timer ends.
void timers_init(void);

// event is one of ESPB_VA_TIMER_* (esphome_proto.h).
void timers_on_event(uint32_t event, const char *id, const char *name, uint32_t seconds_left, bool active);

// Rings like a timer, but gets louder until it is dismissed.
void timers_ring_alarm(void);

bool timers_ringing(void);
// Silences everything that rings. Returns false if nothing was ringing.
bool timers_dismiss(void);

#endif // APP_TIMERS_H_
