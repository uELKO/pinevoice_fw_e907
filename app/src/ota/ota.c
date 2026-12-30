#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <aos/cli.h>
#include <aos/kernel.h>
#include <aos/kv.h>
#include <ulog/ulog.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <mbedtls/sha256.h>
#include <bl_flash.h>
#include <hal_boot2.h>

#include "ota.h"
#include "../mqtt/mqtt_client.h"
#include "../sys/app_sys.h"
#include "../version.h"

// Defined in hal_boot2.c, missing from its header.
extern int hal_boot2_get_active_entries_byname(uint8_t *name, HALPartition_Entry_Config *ptEntry_hal);

#define TAG "ota"

// Image layout is what bflb_iot_tool writes to ota/FW_OTA.bin: a 4 KiB boot
// header ("BFNP") followed by the application -- byte-identical to what USB
// flashing puts at the slot address.
#define OTA_IMAGE_MAGIC     "BFNP"
#define OTA_IMAGE_MIN_SIZE  (256 * 1024)
#define OTA_SECTOR          4096
#define OTA_FW_NAME         "FW"
#define OTA_MAX_TRIAL_BOOTS 3
#define OTA_CONFIRM_TIMEOUT_MS (5 * 60 * 1000)

// KV: trial slot + 1 (0/absent = nothing pending), boots so far, last image
// attempted.
#define OTA_KV_PENDING "ota_pend"
#define OTA_KV_BOOTS   "ota_boots"
#define OTA_KV_SHA     "ota_sha"

// Taken with an atomic exchange, requests come from MQTT and the console.
// Stays taken after a failed slot switch: the vendor code has then already
// changed its RAM copy of the partition table, so "inactive slot" would be
// the running one. Only a reboot clears that.
static volatile uint32_t s_busy = 0;
static volatile bool s_pending = false;
static char s_state[64] = "idle";
static char s_url[192];
static char s_sha_hex[65];

static void set_state(const char *state)
{
    snprintf(s_state, sizeof(s_state), "%s", state);
    LOGI(TAG, "%s", state);
    mqtt_client_publish_ota_state();
}

void ota_status_str(char *out, size_t out_len)
{
    HALPartition_Entry_Config e;
    int slot = hal_boot2_get_active_entries_byname((uint8_t *)OTA_FW_NAME, &e) == 0 ? e.activeIndex : -1;
    snprintf(out, out_len, "slot=%d version=%s build=%s %s trial=%d state=%s",
             slot, DEFAULT_SOFTWARE_VER, __DATE__, __TIME__, (int)s_pending, s_state);
}

// Makes the inactive FW slot active. image_len is stored in the entry.
static int switch_slot(uint32_t image_len)
{
    HALPartition_Entry_Config e;
    if (hal_boot2_get_active_entries_byname((uint8_t *)OTA_FW_NAME, &e) != 0) {
        return -1;
    }
    e.len = image_len;
    return hal_boot2_update_ptable(&e);
}

static void confirm_timeout_task(void *arg)
{
    (void)arg;
    aos_msleep(OTA_CONFIRM_TIMEOUT_MS);
    if (s_pending) {
        LOGE(TAG, "image not confirmed in time, rebooting");
        app_sys_reboot(BOOT_REASON_SOFT_RESET);
    }
}

void ota_boot_check(void)
{
    int pending = 0;
    int boots = 0;
    HALPartition_Entry_Config e;

    if (aos_kv_getint(OTA_KV_PENDING, &pending) != 0 || pending == 0) {
        return;
    }
    if (hal_boot2_get_active_entries_byname((uint8_t *)OTA_FW_NAME, &e) != 0) {
        return;
    }
    if (e.activeIndex != pending - 1) {
        // Bootloader fell back on its own, or the switch never happened.
        aos_kv_setint(OTA_KV_PENDING, 0);
        snprintf(s_state, sizeof(s_state), "rolled back by bootloader");
        return;
    }

    aos_kv_getint(OTA_KV_BOOTS, &boots);
    boots++;
    // If the boot cannot be counted, the trial could repeat forever.
    if (boots > OTA_MAX_TRIAL_BOOTS || aos_kv_setint(OTA_KV_BOOTS, boots) != 0) {
        printf("ota: image never confirmed, switching back\r\n");
        if (switch_slot(0) == 0) {
            // pending stays set: the next boot sees the other slot active and
            // reports the rollback through the branch above.
            aos_reboot();
        }
        // Keep pending: the next boot tries again.
        s_busy = 1;
        snprintf(s_state, sizeof(s_state), "rollback failed");
        return;
    }
    s_pending = true;
    snprintf(s_state, sizeof(s_state), "trial boot %d", boots);

    aos_task_t t;
    if (aos_task_new_ext(&t, "ota_confirm", confirm_timeout_task, NULL, 2048, AOS_DEFAULT_APP_PRI) != 0) {
        printf("ota: no confirm timeout, rollback needs manual reboots\r\n");
    }
}

void ota_confirm(void)
{
    if (!s_pending) {
        return;
    }
    if (aos_kv_setint(OTA_KV_PENDING, 0) != 0) {
        LOGE(TAG, "could not store confirmation");
        return; // stays a trial, retried on the next HA connection
    }
    s_pending = false;
    set_state("confirmed");
}

static int recv_line(int fd, char *buf, size_t cap)
{
    size_t n = 0;
    while (1) {
        char c;
        if (recv(fd, &c, 1, 0) != 1) {
            return -1;
        }
        if (c == '\n') {
            break;
        }
        if (c != '\r' && n < cap - 1) {
            buf[n++] = c;
        }
    }
    buf[n] = 0;
    return (int)n;
}

// Plain HTTP GET with a mandatory Content-Length, whole body into RAM.
static uint8_t *http_fetch(const char *url, size_t max_len, size_t *out_len)
{
    char host[64];
    char line[256];
    int port = 80;
    const char *p = url + strlen("http://");
    const char *path = strchr(p, '/');
    size_t hlen = path ? (size_t)(path - p) : strlen(p);

    if (hlen == 0 || hlen >= sizeof(host)) {
        return NULL;
    }
    memcpy(host, p, hlen);
    host[hlen] = 0;
    char *colon = strchr(host, ':');
    if (colon) {
        *colon = 0;
        port = atoi(colon + 1);
    }

    struct hostent *he = gethostbyname(host);
    if (!he) {
        return NULL;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return NULL;
    }
    struct timeval tv = { .tv_sec = 15 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    memcpy(&sa.sin_addr, he->h_addr_list[0], sizeof(sa.sin_addr));

    uint8_t *body = NULL;
    size_t len = 0;
    size_t got = 0;
    int status = 0;

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        goto out;
    }
    int n = snprintf(line, sizeof(line), "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n", path ? path : "/", host);
    if (n <= 0 || n >= (int)sizeof(line) || send(fd, line, n, 0) != n) {
        goto out;
    }
    if (recv_line(fd, line, sizeof(line)) < 0 || sscanf(line, "HTTP/%*s %d", &status) != 1 || status != 200) {
        LOGE(TAG, "HTTP status %d", status);
        goto out;
    }
    while ((n = recv_line(fd, line, sizeof(line))) > 0) {
        if (strncasecmp(line, "Content-Length:", 15) == 0) {
            len = strtoul(line + 15, NULL, 10);
        }
    }
    if (n < 0 || len < OTA_IMAGE_MIN_SIZE || len > max_len) {
        LOGE(TAG, "bad length %u", (unsigned)len);
        goto out;
    }
    body = aos_malloc(len);
    while (body && got < len) {
        int r = recv(fd, body + got, len - got > 16384 ? 16384 : len - got, 0);
        if (r <= 0) {
            break;
        }
        got += r;
    }
out:
    lwip_close(fd);
    if (body && got != len) {
        LOGE(TAG, "short read %u/%u", (unsigned)got, (unsigned)len);
        aos_free(body);
        body = NULL;
    }
    *out_len = len;
    return body;
}

static bool sha_matches(const uint8_t *data, size_t len, const char *hex)
{
    uint8_t digest[32];
    char out[65];
    if (mbedtls_sha256_ret(data, len, digest, 0) != 0) {
        return false;
    }
    for (int i = 0; i < 32; i++) {
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    }
    return strcasecmp(out, hex) == 0;
}

// Interrupts are off during each flash operation, so go one sector at a time
// and yield in between.
static bool write_image(uint32_t addr, const uint8_t *data, size_t len)
{
    uint8_t *check = aos_malloc(OTA_SECTOR);
    bool ok = check != NULL;

    for (size_t off = 0; ok && off < len; off += OTA_SECTOR) {
        size_t n = len - off < OTA_SECTOR ? len - off : OTA_SECTOR;
        // src must not be flash-mapped; data is on the heap.
        ok = bl_flash_erase(addr + off, OTA_SECTOR) == 0 &&
             bl_flash_write(addr + off, (void *)(data + off), n) == 0 &&
             bl_flash_read(addr + off, check, n) == 0 &&
             memcmp(check, data + off, n) == 0;
        if (!ok) {
            LOGE(TAG, "flash verify failed at 0x%x", (unsigned)(addr + off));
        }
        aos_msleep(2);
    }
    aos_free(check);
    return ok;
}

static void ota_task(void *arg)
{
    uint32_t addr0, addr1, size0, size1;
    int active;
    size_t len = 0;
    uint8_t *img = NULL;

    (void)arg;
    if (hal_boot2_partition_addr(OTA_FW_NAME, &addr0, &addr1, &size0, &size1, &active) != 0 ||
        (active != 0 && active != 1)) {
        set_state("error: partition table");
        goto done;
    }
    uint32_t addr = active ? addr0 : addr1;
    uint32_t size = active ? size0 : size1;
    if (addr == 0 || size == 0 || (addr % OTA_SECTOR) != 0) {
        set_state("error: no second slot");
        goto done;
    }

    set_state("downloading");
    img = http_fetch(s_url, size, &len);
    if (!img) {
        set_state("error: download");
        goto done;
    }
    if (memcmp(img, OTA_IMAGE_MAGIC, 4) != 0 || !sha_matches(img, len, s_sha_hex)) {
        set_state("error: checksum or format");
        goto done;
    }

    set_state("writing");
    if (!write_image(addr, img, len)) {
        set_state("error: flash write");
        goto done;
    }

    // Order matters: record the trial first, so a crash right after the
    // switch is still covered by ota_boot_check().
    if (aos_kv_setint(OTA_KV_BOOTS, 0) != 0 ||
        aos_kv_setstring(OTA_KV_SHA, s_sha_hex) != 0 ||
        aos_kv_setint(OTA_KV_PENDING, (active ? 0 : 1) + 1) != 0) {
        aos_kv_setint(OTA_KV_PENDING, 0);
        set_state("error: kv");
        goto done;
    }
    if (switch_slot(len) != 0) {
        // Pending stays set, ota_boot_check() sorts out either outcome.
        set_state("error: slot switch, reboot needed");
        aos_free(img);
        return; // s_busy stays taken, see its comment
    }
    set_state("rebooting");
    aos_msleep(1000);
    app_sys_reboot(BOOT_REASON_SOFT_RESET);

done:
    aos_free(img);
    s_busy = 0;
}

bool ota_request(const char *cmd, bool force)
{
    char url[sizeof(s_url)];
    char sha[sizeof(s_sha_hex)];
    char last[sizeof(s_sha_hex)] = {0};

    if (sscanf(cmd, "%191s %64s", url, sha) != 2 || strncmp(url, "http://", 7) != 0 ||
        strlen(sha) != 64 || strspn(sha, "0123456789abcdefABCDEF") != 64) {
        LOGW(TAG, "expected: <http-url> <sha256>");
        return false;
    }
    if (!force && aos_kv_getstring(OTA_KV_SHA, last, sizeof(last)) > 0 && strcasecmp(last, sha) == 0) {
        LOGW(TAG, "image already attempted, ignoring request");
        return false;
    }
    if (s_pending || __atomic_exchange_n(&s_busy, 1, __ATOMIC_ACQ_REL) != 0) {
        LOGW(TAG, "update running or unconfirmed image, ignoring request");
        return false;
    }
    strcpy(s_url, url);
    strcpy(s_sha_hex, sha);

    aos_task_t t;
    if (aos_task_new_ext(&t, "ota", ota_task, NULL, 8192, AOS_DEFAULT_APP_PRI) != 0) {
        s_busy = 0;
        return false;
    }
    return true;
}

static void cmd_ota(char *wbuf, int wbuf_len, int argc, char **argv)
{
    char buf[270];
    if (argc == 3) {
        snprintf(buf, sizeof(buf), "%s %s", argv[1], argv[2]);
        printf("%s\r\n", ota_request(buf, true) ? "started" : "rejected");
        return;
    }
    ota_status_str(buf, sizeof(buf));
    printf("%s\r\nusage: ota <http-url> <sha256>\r\n", buf);
}

void cli_reg_cmd_ota(void)
{
    static const struct cli_command cmd_info = {"ota", "status, or: ota <http-url> <sha256>", cmd_ota};
    aos_cli_register_command(&cmd_info);
}
