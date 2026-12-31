#ifndef SOUND_PROFILE_H_
#define SOUND_PROFILE_H_

#include <stdbool.h>

// The speaker sounds thin with music: strong treble, little bass. Music gets
// an equalizer in the DAC, speech and prompts stay as they are.

// Switches between the two. Call while nothing is playing.
void sound_profile_set_music(bool music);

// Sets the output volume (0..100, 0 mutes). Compensates for what the
// equalizer takes away, so a setting is about as loud with and without it.
void sound_profile_set_volume(int vol);

// Uptime in ms when audio was last handed to the speaker.
long long sound_profile_last_audio_ms(void);

#endif // SOUND_PROFILE_H_
