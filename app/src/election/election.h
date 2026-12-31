#ifndef APP_ELECTION_H_
#define APP_ELECTION_H_

#include <stdbool.h>
#include <stdint.h>

// Several PineVoices in one home: only the one that heard the wake word
// loudest answers. They agree among themselves over the local network,
// Home Assistant is not involved.

// won() is called on the election's own task when this device may answer, with
// the ctx given to election_wake().
void election_init(const uint8_t mac[6], void (*won)(uint32_t ctx));

// The wake word was heard, level in 0.1 dB. Returns false if no other device
// is known: answer right away. Otherwise won() follows, or nothing if another
// device takes it. Does not block.
bool election_wake(int level, uint32_t ctx);

// Level for a device that could not answer anyway: anybody else is preferred.
#define ELECTION_LEVEL_LAST -10000

// The wake word was used up here (it silenced a ringing timer): keeps the
// other devices from answering it. Does not block.
void election_consume(void);

#endif // APP_ELECTION_H_
