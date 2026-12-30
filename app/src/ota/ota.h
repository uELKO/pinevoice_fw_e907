#ifndef APP_OTA_H_
#define APP_OTA_H_

#include <stdbool.h>
#include <stddef.h>

// Over-the-air update of the "FW" slot (E907 image; the C906 firmware is
// embedded in it). The media/littlefs partition is NOT updated.
//
// Call once at boot, right after KV is available. Counts trial boots of a
// freshly installed image and switches back to the previous slot (and
// reboots) if the image was never confirmed.
void ota_boot_check(void);

// Marks the running image as good. Called once Home Assistant has connected.
void ota_confirm(void);

// Parses "<http-url> <sha256-hex>" and installs in a background task.
// Returns false if the command is malformed or an update is running.
// An image that was already attempted is skipped unless force is set, so a
// retained MQTT command cannot cause an update loop.
bool ota_request(const char *cmd, bool force);

// One-line status: active slot, build, last state.
void ota_status_str(char *out, size_t out_len);

void cli_reg_cmd_ota(void);

#endif // APP_OTA_H_
