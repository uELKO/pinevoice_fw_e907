#ifndef APP_SNAPCAST_H_
#define APP_SNAPCAST_H_

#include <stdbool.h>
#include <stdint.h>

// Snapcast client: music in step with other speakers. Connects to the
// Snapcast server on the Home Assistant host (Music Assistant brings one) and
// appears there as a player. Off with KV "snapcast" = 0.

void snapcast_init(const uint8_t mac[6]);

// Mutes the music right now, it comes back by itself once nothing else needs
// the speaker. Does not block.
void snapcast_hold(void);

// Music from the server is being played.
bool snapcast_is_playing(void);

// The volume was changed on the device: tell the server. Does not block.
void snapcast_notify_volume(void);

#endif // APP_SNAPCAST_H_
