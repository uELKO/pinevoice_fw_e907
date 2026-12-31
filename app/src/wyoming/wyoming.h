// Copyright 2026 Marek Kraus (@gamelaster / @gamiee)
// SPDX-License-Identifier: Apache-2.0

#ifndef APP_WYOMING_H_
#define APP_WYOMING_H_

#include <stdbool.h>

void wyoming_mdns_advertise_start(void);
void wyoming_start(void);
void wyoming_init();

// Stops whichever TTS playback (Wyoming-streamed or ESPHome URL-fetched) is
// currently active, if any; a no-op if neither is playing. Also cancels any
// pending ESPHome follow-up re-listen, since a user stopping playback
// manually clearly doesn't want it to immediately start listening again.
void wyoming_stop_playback(void);
bool wyoming_is_playback_active(void);

// True from the wake word until the answer has been spoken, and during
// announcements.
bool wyoming_is_voice_busy(void);

// From the C906: somebody started or stopped talking.
void wyoming_on_speech(bool speaking);

// Plays a URL as an announcement; dropped if one is already running.
void wyoming_play_announcement(const char *url);

// Starts an ESPHome voice turn, as if the wake word had been heard. Returns
// false if the wake path is switched to Wyoming (see esphome_wake_enable).
bool wyoming_trigger_esphome_listen(void);

#endif // APP_WYOMING_H_