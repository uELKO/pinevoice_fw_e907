#ifndef APP_CALL_STATS_H_
#define APP_CALL_STATS_H_

#include <stdbool.h>

// Counts how well the device listens, as sensors in Home Assistant. They start
// at zero with every boot, Home Assistant adds them up. None of these block.

// Before esphome_api_start().
void call_stats_init(void);

// A turn starts; every call of the wake word gets exactly one result.
void call_stats_turn_start(bool from_wake);
// Nobody seems to have said anything: an error is no surprise then.
void call_stats_turn_quiet(void);
// Home Assistant took over. Results before that belong to an earlier turn.
void call_stats_turn_running(void);
void call_stats_turn_text(const char *text);
void call_stats_turn_error(const char *code);
// Failed on our side: no connection, no answer.
void call_stats_turn_failed(void);

// The wake word was nearly recognized, score in percent.
void call_stats_near_miss(int score);

#endif // APP_CALL_STATS_H_
