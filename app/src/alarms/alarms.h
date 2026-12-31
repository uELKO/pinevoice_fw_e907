#ifndef APP_ALARMS_H_
#define APP_ALARMS_H_

#include <stdbool.h>
#include <stdint.h>

// Alarm times, kept on the device: Home Assistant sends the list for the next
// days, the device stores it and rings by its own clock, also after a restart
// and while Home Assistant is down.

// Needs KV. Call before esphome_api_start().
void alarms_init(void);

// The current time in seconds since 1970, whenever HA tells it.
void alarms_set_time(uint32_t epoch);

#endif // APP_ALARMS_H_
