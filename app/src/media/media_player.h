#ifndef APP_MEDIA_PLAYER_H_
#define APP_MEDIA_PLAYER_H_

#include <stdbool.h>

// Music playback, controlled by Home Assistant as an ESPHome media player.
// There is one audio output and no mixer, so music pauses while the device
// listens, answers, announces or rings, and continues afterwards.

// Call after KV is available and before esphome_api_start().
void media_player_init(void);

// Pauses running music right now. Call before any other sound is started; the
// music resumes by itself once nothing else needs the speaker.
void media_player_hold(void);

// Music is loaded (playing or paused).
bool media_player_is_active(void);

// Pauses or continues the music. Returns false if there is none.
bool media_player_toggle(void);

// The volume was changed by the buttons or MQTT: tell Home Assistant.
void media_player_notify_volume(void);

#endif // APP_MEDIA_PLAYER_H_
