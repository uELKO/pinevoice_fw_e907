#include "election.h"

#include <errno.h>
#include <string.h>
#include <aos/cli.h>
#include <aos/kernel.h>
#include <lwip/sockets.h>
#include <ulog/ulog.h>

#define TAG "election"

#define PORT          42871
#define GROUP         "239.192.42.17"
#define MAX_PEERS     8
#define HELLO_MS      5000
#define PEER_LOST_MS  16000

// From hearing the wake word to the decision. The devices notice the same
// call at slightly different times, and WiFi needs a moment.
#define WINDOW_MS     200
// A claim this much older than our own detection still is the same call.
#define SAME_CALL_MS  700
// After a win, other devices that notice the call late stay quiet.
#define WON_MS        1500

enum { MSG_HELLO = 1, MSG_CLAIM = 2, MSG_WIN = 3 };

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint8_t  type;
    uint8_t  id[6];
    uint8_t  reserved;
    int16_t  level; // network byte order, 0.1 dB
} packet_t;

typedef struct {
    uint8_t   id[6];
    uint32_t  addr;     // network byte order, 0 = free
    long long seen_ms;
    long long claim_ms; // 0 = none
    int       claim_level;
} peer_t;

static const char MAGIC[4] = { 'P', 'V', 'E', '1' };

static uint8_t s_id[6];
static void (*s_won)(uint32_t);
static int s_sock = -1;
static aos_mutex_t s_lock; // guards everything below
static aos_sem_t s_sem;
static bool s_ready = false;
static peer_t s_peers[MAX_PEERS];
static long long s_other_won_ms = 0;
static bool s_wake_pending = false;
static bool s_consume_pending = false;
static long long s_wake_ms = 0;
static int s_wake_level = 0;
static uint32_t s_wake_ctx = 0;

static bool alive(const peer_t *p, long long now)
{
    return p->addr != 0 && now - p->seen_ms < PEER_LOST_MS;
}

static void send_to(uint32_t addr, uint8_t type, int level)
{
    packet_t p;
    struct sockaddr_in to;
    memset(&p, 0, sizeof(p));
    memcpy(p.magic, MAGIC, sizeof(p.magic));
    p.type = type;
    memcpy(p.id, s_id, sizeof(p.id));
    p.level = (int16_t)htons((uint16_t)(int16_t)level);
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(PORT);
    to.sin_addr.s_addr = addr;
    sendto(s_sock, &p, sizeof(p), 0, (struct sockaddr *)&to, sizeof(to));
}

// WiFi delivers multicast late and without retries, so everybody we know is
// also addressed directly.
static void send_all(uint8_t type, int level)
{
    uint32_t addr[MAX_PEERS];
    int n = 0;
    long long now = aos_now_ms();
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    for (int i = 0; i < MAX_PEERS; i++) {
        if (alive(&s_peers[i], now)) {
            addr[n++] = s_peers[i].addr;
        }
    }
    aos_mutex_unlock(&s_lock);
    for (int i = 0; i < n; i++) {
        send_to(addr[i], type, level);
    }
    // Also reaches those who are not known yet.
    send_to(inet_addr(GROUP), type, level);
}

// Caller holds s_lock. Reuses the slot of the device, a free or a lost one.
static peer_t *find_peer(const uint8_t id[6], long long now, bool *is_new)
{
    peer_t *spare = NULL;
    *is_new = false;
    for (int i = 0; i < MAX_PEERS; i++) {
        peer_t *p = &s_peers[i];
        if (p->addr != 0 && memcmp(p->id, id, 6) == 0) {
            *is_new = !alive(p, now);
            return p;
        }
        if (!spare && !alive(p, now)) {
            spare = p;
        }
    }
    if (spare) {
        memset(spare, 0, sizeof(*spare));
        memcpy(spare->id, id, 6);
        *is_new = true;
    }
    return spare;
}

static void receive_fn(void *arg)
{
    while (1) {
        packet_t p;
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(s_sock, &p, sizeof(p), 0, (struct sockaddr *)&from, &from_len);
        if (n < 0) {
            aos_msleep(200);
            continue;
        }
        if (n != sizeof(p) || memcmp(p.magic, MAGIC, sizeof(p.magic)) != 0 || memcmp(p.id, s_id, 6) == 0) {
            continue;
        }
        long long now = aos_now_ms();
        bool is_new;
        aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
        peer_t *peer = find_peer(p.id, now, &is_new);
        if (peer) {
            peer->addr = from.sin_addr.s_addr;
            peer->seen_ms = now;
            if (p.type == MSG_CLAIM) {
                // Claims are repeated: keep the time of the first one.
                if (peer->claim_ms == 0 || now - peer->claim_ms > SAME_CALL_MS) {
                    peer->claim_ms = now;
                }
                peer->claim_level = (int16_t)ntohs((uint16_t)p.level);
            } else if (p.type == MSG_WIN) {
                s_other_won_ms = now;
            }
        }
        aos_mutex_unlock(&s_lock);
        if (peer && is_new) {
            LOGI(TAG, "found %02x%02x%02x at %s", p.id[3], p.id[4], p.id[5], inet_ntoa(from.sin_addr));
            send_to(from.sin_addr.s_addr, MSG_HELLO, 0);
        }
    }
}

static bool answered_elsewhere(long long wake_ms)
{
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    bool yes = s_other_won_ms != 0 && wake_ms - s_other_won_ms < WON_MS;
    aos_mutex_unlock(&s_lock);
    return yes;
}

static bool take_consume(void)
{
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    bool consume = s_consume_pending;
    s_consume_pending = false;
    aos_mutex_unlock(&s_lock);
    return consume;
}

static void announce_win(int level)
{
    for (int i = 0; i < 3; i++) {
        send_all(MSG_WIN, level);
        aos_msleep(15);
    }
}

static bool decide(long long wake_ms, int level)
{
    bool win = true;
    if (answered_elsewhere(wake_ms)) {
        LOGI(TAG, "level %d: answered elsewhere", level);
        return false;
    }
    static peer_t peers[MAX_PEERS]; // only used on the election task
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    memcpy(peers, s_peers, sizeof(peers));
    aos_mutex_unlock(&s_lock);
    for (int i = 0; win && i < MAX_PEERS; i++) {
        const peer_t *p = &peers[i];
        if (p->addr == 0 || p->claim_ms == 0 || wake_ms - p->claim_ms > SAME_CALL_MS) {
            continue;
        }
        bool louder = p->claim_level > level || (p->claim_level == level && memcmp(p->id, s_id, 6) > 0);
        LOGI(TAG, "level %d, %02x%02x%02x has %d (%d ms): %s", level, p->id[3], p->id[4], p->id[5],
             p->claim_level, (int)(p->claim_ms - wake_ms), louder ? "lost" : "ahead");
        win = !louder;
    }
    return win;
}

static bool join_group(void)
{
    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr.s_addr = inet_addr(GROUP);
    mreq.imr_interface.s_addr = INADDR_ANY;
    return setsockopt(s_sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) == 0;
}

static void election_fn(void *arg)
{
    long long next_hello = 0;
    int hellos = 0;
    bool joined = false;
    while (1) {
        long long now = aos_now_ms();
        if (now >= next_hello) {
            joined = joined || join_group();
            send_all(MSG_HELLO, 0);
            next_hello = now + (++hellos < 5 ? 1000 : HELLO_MS);
        }
        aos_sem_wait(&s_sem, (uint32_t)(next_hello - now > 0 ? next_hello - now : 1));

        aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
        bool wake = s_wake_pending;
        long long wake_ms = s_wake_ms;
        int level = s_wake_level;
        uint32_t ctx = s_wake_ctx;
        s_wake_pending = false;
        aos_mutex_unlock(&s_lock);

        if (take_consume()) {
            announce_win(0);
            continue; // whatever was pending belongs to the same call
        }
        // After another device's win we would only disturb: without a claim
        // from us nobody can lose to a device that must not answer.
        if (!wake || answered_elsewhere(wake_ms)) {
            continue;
        }
        static const int at[] = { 0, 25, 60, WINDOW_MS };
        bool consumed = false;
        for (int i = 0; i < 4 && !consumed; i++) {
            long long left = wake_ms + at[i] - aos_now_ms();
            if (left > 0) {
                aos_msleep((int)left);
            }
            consumed = take_consume();
            if (i < 3 && !consumed) {
                send_all(MSG_CLAIM, level);
            }
        }
        if (consumed) {
            announce_win(0);
        } else if (decide(wake_ms, level)) {
            send_all(MSG_WIN, level);
            LOGI(TAG, "level %d: won", level);
            s_won(ctx);
            announce_win(level);
        }
        aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
        for (int i = 0; i < MAX_PEERS; i++) {
            if (s_peers[i].claim_ms != 0 && aos_now_ms() - s_peers[i].claim_ms > SAME_CALL_MS) {
                s_peers[i].claim_ms = 0;
            }
        }
        aos_mutex_unlock(&s_lock);
    }
}

bool election_wake(int level, uint32_t ctx)
{
    if (!__atomic_load_n(&s_ready, __ATOMIC_ACQUIRE)) {
        return false;
    }
    bool others = false;
    long long now = aos_now_ms();
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    for (int i = 0; i < MAX_PEERS; i++) {
        others = others || alive(&s_peers[i], now);
    }
    if (others) {
        s_wake_pending = true;
        s_wake_ms = now;
        s_wake_level = level;
        s_wake_ctx = ctx;
    } else {
        // Answering at once; tell those who know us although we don't know them.
        s_consume_pending = true;
    }
    aos_mutex_unlock(&s_lock);
    aos_sem_signal(&s_sem);
    return others;
}

void election_consume(void)
{
    if (!__atomic_load_n(&s_ready, __ATOMIC_ACQUIRE)) {
        return;
    }
    aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
    s_consume_pending = true;
    aos_mutex_unlock(&s_lock);
    aos_sem_signal(&s_sem);
}

static void cmd_election(char *wbuf, int wbuf_len, int argc, char **argv)
{
    long long now = aos_now_ms();
    for (int i = 0; i < MAX_PEERS; i++) {
        aos_mutex_lock(&s_lock, AOS_WAIT_FOREVER);
        peer_t p = s_peers[i];
        aos_mutex_unlock(&s_lock);
        if (p.addr != 0) {
            struct in_addr a = { .s_addr = p.addr };
            printf("%02x%02x%02x %s seen %d s ago%s\r\n", p.id[3], p.id[4], p.id[5], inet_ntoa(a),
                   (int)((now - p.seen_ms) / 1000), alive(&p, now) ? "" : " (lost)");
        }
    }
}

void election_init(const uint8_t mac[6], void (*won)(uint32_t))
{
    if (s_ready) {
        return;
    }
    memcpy(s_id, mac, sizeof(s_id));
    s_won = won;
    s_sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (s_sock < 0 || bind(s_sock, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        aos_mutex_new(&s_lock) != 0 || aos_sem_new(&s_sem, 0) != 0) {
        LOGE(TAG, "init failed, errno=%d", errno);
        return;
    }
    aos_task_t task;
    if (aos_task_new_ext(&task, "elect_rx", receive_fn, NULL, 3072, AOS_DEFAULT_APP_PRI - 2) != 0 ||
        aos_task_new_ext(&task, "election", election_fn, NULL, 6144, AOS_DEFAULT_APP_PRI - 2) != 0) {
        LOGE(TAG, "no task");
        return;
    }
    __atomic_store_n(&s_ready, true, __ATOMIC_RELEASE);
    static const struct cli_command cmd = { "election", "show the other PineVoices", cmd_election };
    aos_cli_register_command(&cmd);
}
