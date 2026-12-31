// Copyright 2026 Marek Kraus (@gamelaster / @gamiee)
// SPDX-License-Identifier: Apache-2.0

#include <aos/cli.h>
#include <aos/kernel.h>
#include <aos/kv.h>
#include <ulog/ulog.h>
#include <wyoming/satellite.h>
#include <yoc/mic.h>
#include <avutil/named_straightfifo.h>
#include <player.h>
#include "../display/pwm_led/pwm_led.h"
#include "../player/app_player.h"
#include "../player/auto_volume.h"
#include "../mqtt/http_config.h"
#include "../mqtt/mqtt_client.h"
#include "../esphome_api/esphome_mdns.h"
#include "../ota/ota.h"
#include "../timers/timers.h"
#include "../media/media_player.h"
#include "../election/election.h"
#include "../call_stats/call_stats.h"
#include "../snapcast/snapcast.h"
#include "../alarms/alarms.h"
#include <esphome_api/esphome_api.h>
#include <esphome_api/esphome_proto.h>
#include "wyoming.h"
#include "../version.h"
#include <bl_efuse.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>

#define AUD_SAMP_CNT 5
static aos_sem_t audio_sem;
static uint8_t buffers_cnt = 0;

#define TAG "wyoming"

// Which backend the wake word and center button use. ESPHome is the default
// since 2026-12-30 (Home Assistant no longer has a Wyoming entry for this
// device); cmd_esphome_wake_enable can switch to Wyoming until reboot.
static volatile bool s_esphome_wake_enabled = true;
static void esphome_wake_trigger(bool from_wake, uint32_t chunk);
static void esphome_followup_trigger(const char *conversation_id);
static void esphome_wake_worker_start(void);
static volatile uint32_t s_esphome_session_active;

// Microphone audio of the last 1.6 s in chunks of 50 ms. Written by the
// microphone callback, sent by mic_streamer_fn(). The history makes a command
// complete that is spoken right after the wake word although the turn starts
// later, and bridges a slow network.
#define PCM_CHUNKS 32
#define PCM_CHUNK  (320 * AUD_SAMP_CNT)
static uint8_t s_pcm[PCM_CHUNKS][PCM_CHUNK];
static volatile uint32_t s_pcm_written = 0;  // complete chunks so far
static volatile uint32_t s_stream_start = 0; // first chunk of the current turn
static volatile uint32_t s_stream_turn = 0;  // changes with every turn
// Where the pending turn begins; only valid if it came from a wake word.
static volatile bool s_turn_from_wake = false;
static volatile uint32_t s_turn_chunk = 0;

// This device answers the wake word.
static void wake_accepted(uint32_t chunk)
{
  local_wakeup_audio_play("chime.opus");
  esphome_wake_trigger(true, chunk);
}

// Home Assistant only notices a command after 0.3 s of clear speech. "Lauter"
// is shorter, then it listens on until its 15 s are over. So the device ends
// the turn itself if HA has not done it by then.
#define SPEECH_MIN_MS      120  // less is a click
#define SPEECH_SILENCE_MS  900  // HA is normally faster
#define SPEECH_WAIT_MS     6000 // nobody said anything
#define SPEECH_TURN_MAX_MS 15000
#define SPEECH_SKIP_MS     200  // may still be the wake word
static volatile bool s_speaking = false;

void wyoming_on_speech(bool speaking)
{
  s_speaking = speaking;
}

static void mic_evt_cb(int source, mic_event_id_t evt_id, void *data, int size) {
  static uint32_t i = 0;
  switch (evt_id) {
    case MIC_EVENT_SESSION_START: {
      LOGD(TAG, "WAKE UP!!!");
      if (timers_dismiss()) {
        // "Alexa" alone silences a ringing timer, nothing more.
        election_consume();
        break;
      }
      if (s_esphome_wake_enabled) {
        const mic_kws_t *kws = data;
        int level = kws && size == sizeof(*kws) ? kws->score : 0;
        uint32_t chunk = s_pcm_written;
        if (s_esphome_session_active) {
          break; // already listening
        }
        if (!esphome_api_voice_assistant_subscribed()) {
          level = ELECTION_LEVEL_LAST;
        } else if (wyoming_is_playback_active()) {
          level += 60; // whoever is talking right now is meant when interrupted
        }
        if (!election_wake(level, chunk)) {
          wake_accepted(chunk);
        }
        break;
      }
      local_wakeup_audio_play("chime.opus");
      int32_t ret = wsat_wake_detection();
      if (!app_network_internet_is_connected() || ret == -WSAT_ERROR_SAT_DISCONNECTED) {
        if (!app_network_internet_is_connected()) {
          local_audio_play("wifi-is-disconnected.opus");
        } else {
          local_audio_play("wsat-is-disconnected.opus");
        }
        light_show_state_msg_send(LIGHT_SHOW_ERROR, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
      }
      break;
    }
    case MIC_EVENT_PCM_DATA: {
      memcpy(s_pcm[s_pcm_written % PCM_CHUNKS] + (320 * buffers_cnt), data, size);
      buffers_cnt++;
      if (buffers_cnt >= AUD_SAMP_CNT) {
        buffers_cnt = 0;
        __atomic_store_n(&s_pcm_written, s_pcm_written + 1, __ATOMIC_RELEASE);
        aos_sem_signal(&audio_sem);
      }
      break;
    }
  }
}

static struct wsat_wake wake = {
  {
    WSAT_COMPONENT_TYPE_WAKE,
    NULL,
    NULL,
    NULL,
    false,
  },
  "alexa"
};

// Set by esphome_run_voice_assistant_session() (used by both the CLI test
// command and, when s_esphome_wake_enabled, the real wake-word path) for the
// duration of one ESPHome voice-assistant turn. Regardless of this flag, the
// existing wsat_mic_write_data() call below always runs unchanged -- this
// only ever adds an extra, independent forward of the same already-captured
// PCM, so Wyoming's own pipeline is never affected by it.
static volatile bool s_esphome_streaming = false;
// Signaled by va_test_event_cb() the moment streaming actually stops, so
// esphome_run_voice_assistant_session() can wait-with-timeout instead of
// blindly sleeping for the full timeout regardless of early completion.
static aos_sem_t s_esphome_stream_stop_sem;
static bool s_esphome_stream_stop_sem_ready = false;

// Follow-up-conversation state (see TODO.md, "Follow-up-Logik"). Captured
// from INTENT_END's data items in va_test_event_cb() below, reset at the
// start of every new turn in esphome_run_voice_assistant_session() so a
// turn that never reaches INTENT_END (error, no speech) can't leave stale
// state for some later, unrelated playback-finish to pick up. Consumed (and
// cleared) exactly once, in va_test_player_event()'s PLAYER_EVENT_FINISH,
// which is specifically the point where "wait for the reply to finish, then
// start listening again" belongs.
static char s_va_conversation_id[64] = {0};
static volatile bool s_va_continue_conversation = false;

// Next chunk to handle, skipping what the microphone has overwritten.
static uint32_t pcm_clamp(uint32_t next, uint32_t written)
{
  // The one after the newest is being written, one more as a margin.
  return written - next > PCM_CHUNKS - 2 ? written - (PCM_CHUNKS - 2) : next;
}

static void mic_streamer_fn(void *arg)
{
  uint32_t satellite_next = 0;
  uint32_t next = 0;
  uint32_t turn = 0;
  while (1) {
    aos_sem_wait(&audio_sem, AOS_WAIT_FOREVER);
    uint32_t written;
    while (satellite_next != (written = __atomic_load_n(&s_pcm_written, __ATOMIC_ACQUIRE))) {
      satellite_next = pcm_clamp(satellite_next, written);
      wsat_mic_write_data(s_pcm[satellite_next % PCM_CHUNKS], PCM_CHUNK);
      satellite_next++;
    }
    while (s_esphome_streaming) {
      if (turn != s_stream_turn) {
        turn = s_stream_turn;
        next = s_stream_start;
      }
      written = __atomic_load_n(&s_pcm_written, __ATOMIC_ACQUIRE);
      if (next == written) {
        break;
      }
      next = pcm_clamp(next, written);
      esphome_api_send_voice_assistant_audio(s_pcm[next % PCM_CHUNKS], PCM_CHUNK, false);
      next++;
    }
  }
}

static int32_t mic_init()
{
  aos_sem_create(&audio_sem, 0, NULL);
  aos_task_t task_handle;
  aos_task_new_ext(&task_handle, "mic_streamer", mic_streamer_fn, (void *)NULL, 4096, AOS_DEFAULT_APP_PRI);

  LOGI(TAG, "MIC_CTRL_START_PCM");
  aui_mic_control(MIC_CTRL_START_PCM);
  return 0;
}

static int32_t mic_destroy()
{
  LOGI(TAG, "MIC_CTRL_STOP_PCM");
  aui_mic_control(MIC_CTRL_STOP_PCM);
  return 0;
}

struct wsat_microphone mic = {
  {
    WSAT_COMPONENT_TYPE_MICROPHONE,
    mic_init,
    mic_destroy,
    NULL,
    false,
  },
  16000,
  2,
  1,
};

static nsfifo_t* g_playback_fifo;
static player_t* g_player;
// Tracks whether g_player is actively playing Wyoming-streamed TTS, so
// wyoming_stop_playback() (see below, driven by the center/"Punkt" button)
// knows there's something to stop, and so a stop-triggered event can't
// double-run this callback's own cleanup (nsfifo_close on an
// already-closed fifo would be a real crash risk).
static volatile bool s_wyoming_tts_playing = false;

// Home Assistant sends audio-start for an announcement before its TTS audio
// exists, so the first chunk can arrive several seconds later (slow cloud
// TTS). The player's default stream receive timeout is 3 s; past that it
// errors out. Allow for slow TTS before giving up.
#define WYO_TTS_RCV_TIMEOUT_MS (30 * 1000)

// Stop playback and release the stream. Used when playback finishes and when
// it fails, so the LED ring and the FIFO are reset in both cases.
static void playback_cleanup(void)
{
  player_stop(g_player);
  light_show_state_msg_send(LIGHT_SHOW_READY, NULL);
  if (g_playback_fifo) {
    nsfifo_close(g_playback_fifo);
    g_playback_fifo = NULL;
  }
}

static void _player_event(player_t *player, uint8_t type, const void *data, uint32_t len)
{
  UNUSED(len);
  UNUSED(data);

  switch (type) {
  case PLAYER_EVENT_ERROR:
    // Previously only stopped the player: the LED stayed on "answer" (green)
    // and the FIFO stayed open, so the next audio-start failed to open it.
    if (!s_wyoming_tts_playing) break;
    s_wyoming_tts_playing = false;
    LOGE(TAG, "Error player!");
    playback_cleanup();
    break;
  case PLAYER_EVENT_START:
    s_wyoming_tts_playing = true;
    break;
  case PLAYER_EVENT_FINISH:
    if (!s_wyoming_tts_playing) break;
    s_wyoming_tts_playing = false;
    LOGD(TAG, "Finish playing! :)");
    playback_cleanup();
    break;
  default:
    break;
  }
}

static int32_t snd_start_stream(uint32_t rate, uint8_t width, uint8_t channels)
{
  if (g_playback_fifo) {
    // A previous stream never finished (e.g. a new announcement arrived while
    // one was playing). Release it, or opening the FIFO below fails.
    LOGE(TAG, "Previous stream still open, cleaning up");
    playback_cleanup();
  }

  char fifo_tts_url[128];
  snprintf(fifo_tts_url, sizeof(fifo_tts_url), "fifo://wyo_tts?avformat=rawaudio&avcodec=pcm_s16le&channel=1&rate=%d", rate);

  g_playback_fifo = nsfifo_open(fifo_tts_url, O_CREAT, 1*1024*1024);
  if (NULL == g_playback_fifo) {
    LOGE(TAG, "nsfifo_open fail");
    light_show_state_msg_send(LIGHT_SHOW_READY, NULL);
    return -1;
  }

  media_player_hold();
  player_play(g_player, fifo_tts_url, 0);
  LOGD(TAG, "Start stream %d", rate);
  return 0;
}

static int32_t snd_stop_stream()
{
  if (NULL == g_playback_fifo) {
    return 0; // stream failed to start or already cleaned up
  }
  nsfifo_set_eof(g_playback_fifo, 0, 1); // set weof
  LOGD(TAG, "Stop stream");
  return 0;
}

static int32_t snd_on_data(uint8_t* data, uint32_t size)
{
  int wlen;
  char *pos;
  uint8_t reof = 0;

  int off = 0;
  int tmp_len;

  if (NULL == g_playback_fifo) {
    return 0; // no stream: drop the audio instead of writing to a NULL FIFO
  }

  while (1) {
    if (NULL == g_playback_fifo) {
      return 0; // playback failed and was cleaned up mid-write
    }
    wlen = nsfifo_get_wpos(g_playback_fifo, &pos, 10*1000);
    if (wlen < 0) {
      LOGE(TAG, "get wpos err. wlen = %d", wlen);
      return 0;
    }
    nsfifo_get_eof(g_playback_fifo, &reof, NULL);
    if (reof) {
      LOGE(TAG, "get wpos err. wlen = %d, reof = %d", wlen, reof);
      return 0;
    }

    if (wlen <= (size - off)) {
      tmp_len = wlen;
    } else {
      tmp_len = size - off;
    }

    if (tmp_len > 0) {
      memcpy(pos, data + off, tmp_len);
      nsfifo_set_wpos(g_playback_fifo, tmp_len);
      off += tmp_len;
    }

    if (wlen == 0) {
      aos_msleep(100);
    }

    if (off == size) {
      break;
    }
  }
  // WiFi stack and other threads did not liked when burst of audio data arrived. This fixes it, but it's not final solution
  aos_task_yield();
  return WSAT_OK;
}

int32_t snd_init()
{
  static int is_player_init = 0;
  if(!is_player_init)
  {
    ply_conf_t ply_cnf;

    player_conf_init(&ply_cnf);
    ply_cnf.resample_rate = 48000;
    ply_cnf.rcv_timeout   = WYO_TTS_RCV_TIMEOUT_MS;
    ply_cnf.event_cb      = _player_event;
    g_player = player_new(&ply_cnf);

    is_player_init = 1;
    LOGD(TAG, "Player init!");
  }
  return WSAT_OK;
}

int32_t snd_handle_sys_event(enum wsat_sys_event_type type, void* data)
{
  switch (type) {
  case WSAT_SYS_EVENT_SND_AUDIO_START: {
    struct wsat_sys_event_audio_start_params* info = data;
    snd_start_stream(info->rate, info->width, info->channels);
    break;
  }
  case WSAT_SYS_EVENT_SND_AUDIO_DATA: {
    struct wsat_sys_event_buffer_params* buffer = data;
    snd_on_data(buffer->data, buffer->size);
    break;
  }
  case WSAT_SYS_EVENT_SND_AUDIO_END: {
    snd_stop_stream();
  }
  default: break;
  }
  return WSAT_OK;
}

static struct wsat_sound snd = {
  {
    WSAT_COMPONENT_TYPE_SOUND,
    snd_init,
    NULL,
    snd_handle_sys_event,
    false,
  }
};

static int32_t fback_handle_sys_event(enum wsat_sys_event_type type, void* data)
{
  switch (type) {
    case WSAT_SYS_EVENT_SAT_CONNECT:
      light_show_state_set(LIGHT_SHOW_READY);
      break;
    case WSAT_SYS_EVENT_SAT_DISCONNECT:
      // HA only probes the Wyoming port; that must not hide a live ESPHome link.
      light_show_state_set(esphome_api_voice_assistant_subscribed() ? LIGHT_SHOW_READY : LIGHT_SHOW_SAT_CONN_PENDING);
      break;
    case WSAT_SYS_EVENT_WAKE_DETECTION:
      light_show_state_msg_send(LIGHT_SHOW_LISTENING, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
      break;
    case WSAT_SYS_EVENT_VOICE_STOP:
      light_show_state_msg_send(LIGHT_SHOW_PROCESSING, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
      break;
    case WSAT_SYS_EVENT_SND_AUDIO_START:
      light_show_state_msg_send(LIGHT_SHOW_ANSWER, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
      break;
    // we handle SND_AUDIO_STOP in actual audio sound stop event in snd impl.
    case WSAT_SYS_EVENT_ERROR:
      light_show_state_set(LIGHT_SHOW_READY);
      light_show_state_msg_send(LIGHT_SHOW_ERROR, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
      break;

  }
  return WSAT_OK;
}

static struct wsat_feedback fback = {
  {
    WSAT_COMPONENT_TYPE_FEEDBACK,
    NULL,
    NULL,
    fback_handle_sys_event,
    true,
  }
};

static void wyoming_server(void *arg)
{
  wsat_init();
  wsat_settings_set(WSAT_SETTING_TYPE_SATELLITE_NAME, "PineVoice");
  wsat_settings_set(WSAT_SETTING_TYPE_SATELLITE_VERSION, DEFAULT_SOFTWARE_VER);
  wsat_mic_set(&mic);
  wsat_snd_set(&snd);
  wsat_wake_set(&wake);
  wsat_fback_set(&fback);
  wsat_run();
}

void wyoming_start(void)
{
  aos_task_t task_handle;
  aos_task_new_ext(&task_handle, "wyoming_server", wyoming_server, (void *)NULL, 4096, AOS_DEFAULT_APP_PRI);
}

// Defined further down, alongside the rest of the esphome_va_test CLI
// command it supports; forward-declared so wyoming_init() (right below) can
// register it.
static void va_test_event_cb(uint32_t event_type, const char *name, const char *value);
static void esphome_subscription_cb(bool subscribed);
static void dnd_init(void);
static void esphome_announce_cb(const char *media_id, const char *preannounce_id, bool start_conversation);

void wyoming_init()
{
  // Before the mic: its wake callback signals this worker.
  esphome_wake_worker_start();
  timers_init();

  aui_mic_register();

  utask_t *task_mic = utask_new("task_mic", 10 * 1024, 20, AOS_DEFAULT_APP_PRI);
  int ret           = aui_mic_init(task_mic);
  aos_msleep(100); // wait for mic to init....
  aui_mic_event_register(mic_evt_cb);
  aui_mic_start();
  wyoming_mdns_advertise_start();
  http_config_start();
  auto_volume_init();
  mqtt_client_start();
  LOGI(TAG, "Wyoming init\r\n");

  // Phase 1 of the ESPHome-native-API migration (see TODO.md). Re-enabled
  // 2026-09-26 after fixing two confirmed bugs found while first testing
  // this: MDNS_MAX_SERVICES was 1 (Wyoming's service filled the only slot,
  // so esphome_mdns_advertise_start() could never register -- bumped to 2
  // in lwipopts.h), and esphome_server_task's accept()-failure retry loop
  // had no backoff (added aos_msleep(200)). Neither was confirmed as the
  // cause of the hang seen on first test (full unresponsiveness, LED stuck
  // on the red error show, reproduced across a hard power cycle) -- this
  // re-enable is to observe the boot live over the console and catch the
  // actual failure point, not a claim that it's fixed.
  {
    static char s_esp_hostname[24];
    static char s_esp_mac[18];
    static esphome_api_device_info_t s_esp_dev_info;
    uint8_t mac[6];

    bl_efuse_read_mac_smart(1, mac, 0);
    snprintf(s_esp_hostname, sizeof(s_esp_hostname), "pinevoice-%02x%02x%02x", mac[3], mac[4], mac[5]);
    snprintf(s_esp_mac, sizeof(s_esp_mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    esphome_mdns_advertise_start(s_esp_hostname);

    s_esp_dev_info.name = s_esp_hostname;
    s_esp_dev_info.friendly_name = s_esp_hostname;
    s_esp_dev_info.mac_address = s_esp_mac;
    s_esp_dev_info.model = "PineVoice";
    s_esp_dev_info.manufacturer = "Pine64";
    s_esp_dev_info.version = DEFAULT_SOFTWARE_VER;
    esphome_api_set_device_info(&s_esp_dev_info);
    esphome_api_set_voice_assistant_event_callback(va_test_event_cb);
    esphome_api_set_subscription_callback(esphome_subscription_cb);
    esphome_api_set_announce_callback(esphome_announce_cb);
    esphome_api_set_timer_callback(timers_on_event);
    alarms_init();
    dnd_init();
    call_stats_init();
    media_player_init();
    snapcast_init(mac);
    election_init(mac, wake_accepted);
    esphome_api_start();
  }
}

void cmd_wyoming(char *wbuf, int wbuf_len, int argc, char **argv) {
  LOGI(TAG, "Starting Wyoming...\r\n");
  wyoming_start();
}

void cli_reg_cmd_wyoming(void) {

  static const struct cli_command cmd_info = {"wyoming", "start Wyoming", cmd_wyoming};
  aos_cli_register_command(&cmd_info);
}

// Separate player instance from Wyoming's own g_player (used for its
// nsfifo-streamed TTS) -- this one just plays a complete HTTP(S) URL
// directly, same as e.g. "smta play <url>" on the CLI. Kept independent so
// nothing about this test path can affect Wyoming's existing, working
// playback pipeline.
static player_t *s_va_test_player = NULL;
// Same idempotency purpose as s_wyoming_tts_playing above.
static volatile bool s_va_tts_playing = false;
// A turn runs from the request until HA's RUN_END or ERROR; the answer's
// playback has started by then. 0 = no turn, otherwise when to stop believing
// in it, in case HA never reports the end.
#define VA_RUN_MAX_MS (60 * 1000)
static volatile long long s_va_run_deadline = 0;
// The answer is being synthesized; its URL may arrive after RUN_END.
#define VA_TTS_WAIT_MS (15 * 1000)
static volatile bool s_va_tts_pending = false;
static volatile bool s_va_run_ended = false;

// Announcements (assist_satellite.announce / start_conversation) run on their
// own task: optional pre-announce sound, then the message, then a
// VoiceAssistantAnnounceFinished so HA's action call returns.
#define ANNOUNCE_TIMEOUT_MS (180 * 1000)
// Do not disturb: no announcements. Answers, timers and alarms still sound.
#define DND_KV "dnd"
static volatile bool s_dnd = false;

static void on_dnd(bool on)
{
  s_dnd = on;
  aos_kv_setint(DND_KV, on);
  esphome_api_set_dnd_state(on);
  LOGI(TAG, "do not disturb: %d", (int)on);
}
static aos_sem_t s_announce_sem;
static aos_sem_t s_announce_done_sem;
// busy: from accepting a request until it is answered. announcing: the player
// currently belongs to the announcement. cancelled: stopped by the user.
static volatile bool s_announce_busy = false;
static volatile bool s_announcing = false;
static volatile bool s_announce_cancelled = false;
static volatile bool s_announce_ok = false;
// Asked for as an announcement (HA waits for the answer), not as media.
static bool s_announce_report = false;
static char s_announce_url[384];
static char s_announce_pre_url[384];
static bool s_announce_start_conversation = false;

static void dnd_init(void)
{
  int on = 0;
  aos_kv_getint(DND_KV, &on);
  s_dnd = on != 0;
  esphome_api_set_dnd_state(s_dnd);
  esphome_api_set_dnd_callback(on_dnd);
}

static void va_announce_part_done(bool ok)
{
  if (s_announcing) {
    s_announce_ok = ok;
    aos_sem_signal(&s_announce_done_sem);
  }
}

static void va_test_player_event(player_t *player, uint8_t type, const void *data, uint32_t len)
{
  UNUSED(data);
  UNUSED(len);
  switch (type) {
  case PLAYER_EVENT_START:
    s_va_tts_playing = true;
    break;
  case PLAYER_EVENT_ERROR:
    if (!s_va_tts_playing) break;
    s_va_tts_playing = false;
    LOGE(TAG, "esphome_va_test: TTS playback error");
    player_stop(s_va_test_player);
    light_show_state_msg_send(LIGHT_SHOW_READY, NULL);
    va_announce_part_done(false);
    break;
  case PLAYER_EVENT_FINISH:
    if (!s_va_tts_playing) break;
    s_va_tts_playing = false;
    LOGI(TAG, "esphome_va_test: TTS playback finished");
    player_stop(s_va_test_player);
    // Mirrors Wyoming's own _player_event() FINISH handling above -- LED
    // goes back to ready only once playback actually finishes, not on
    // RUN_END (which arrives well before the HTTP fetch+playback is done).
    light_show_state_msg_send(LIGHT_SHOW_READY, NULL);
    // Follow-up question (HA's assist_pipeline set continue_conversation=1
    // on this turn's INTENT_END): start listening again now, same
    // conversation_id, no wake word needed -- this is the whole point of
    // the ESPHome migration (see TODO.md, Wyoming has no equivalent).
    if (s_announcing) {
      va_announce_part_done(true);
    } else if (s_va_continue_conversation) {
      s_va_continue_conversation = false;
      LOGI(TAG, "esphome_va: continue_conversation=1, re-listening (conversation_id=%s)", s_va_conversation_id);
      esphome_followup_trigger(s_va_conversation_id);
    }
    break;
  default:
    break;
  }
}

// Driven by the center/"Punkt" button (KEY_MSG_PLAY in app_key_msg.c) so a
// long TTS reply can be interrupted instead of leaving the user stuck (found
// 2026-09-28: a long, multi-sentence HA reply with no way to stop it).
// Explicitly does its own cleanup (LED, fifo, flags) rather than relying on
// player_stop() to synchronously re-invoke the event callbacks above --
// works correctly either way, since those callbacks are now idempotent.
void wyoming_stop_playback(void)
{
  s_va_continue_conversation = false;
  if (s_announcing) {
    s_announce_cancelled = true;
  }
  if (s_wyoming_tts_playing) {
    s_wyoming_tts_playing = false;
    playback_cleanup();
  }
  if (s_va_tts_playing) {
    s_va_tts_playing = false;
    player_stop(s_va_test_player);
    light_show_state_msg_send(LIGHT_SHOW_READY, NULL);
    va_announce_part_done(false);
  }
}

bool wyoming_is_playback_active(void)
{
  return s_wyoming_tts_playing || s_va_tts_playing;
}

static void va_test_play_tts(const char *url)
{
  media_player_hold();
  if (!s_va_test_player) {
    ply_conf_t ply_cnf;
    player_conf_init(&ply_cnf);
    ply_cnf.resample_rate = 48000;
    ply_cnf.event_cb = va_test_player_event;
    s_va_test_player = player_new(&ply_cnf);
  }
  LOGI(TAG, "esphome_va_test: playing TTS from %s", url);
  // Set before starting, so an error that arrives without a START event (URL
  // not reachable) still resets the LED and unblocks an announcement.
  s_va_tts_playing = true;
  if (player_play(s_va_test_player, url, 0) != 0 && s_va_tts_playing) {
    s_va_tts_playing = false;
    LOGE(TAG, "esphome_va_test: could not start playback");
    light_show_state_msg_send(LIGHT_SHOW_READY, NULL);
    va_announce_part_done(false);
  }
}

static bool announce_play_part(const char *url)
{
  while (aos_sem_wait(&s_announce_done_sem, 0) == 0) { }
  s_announce_ok = false;
  light_show_state_msg_send(LIGHT_SHOW_ANSWER, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
  va_test_play_tts(url);
  if (aos_sem_wait(&s_announce_done_sem, ANNOUNCE_TIMEOUT_MS) != 0) {
    LOGE(TAG, "announce: playback timeout");
    wyoming_stop_playback();
    return false;
  }
  return s_announce_ok;
}

static void esphome_announce_fn(void *arg)
{
  while (1) {
    aos_sem_wait(&s_announce_sem, AOS_WAIT_FOREVER);
    if (wyoming_is_playback_active()) {
      wyoming_stop_playback();
    }
    s_announce_cancelled = false;
    s_announcing = true;
    if (s_announce_pre_url[0]) {
      announce_play_part(s_announce_pre_url);
    }
    // A missing pre-announce sound is no reason to drop the message, being
    // stopped by the user is.
    bool ok = !s_announce_cancelled && announce_play_part(s_announce_url);
    bool listen = ok && s_announce_start_conversation;
    s_announcing = false;
    bool report = s_announce_report;
    s_announce_busy = false;
    if (report) {
      esphome_api_send_announce_finished(ok);
    }
    if (listen) {
      esphome_followup_trigger("");
    }
  }
}

// Runs on the esphome_api connection task.
static void esphome_announce_cb(const char *media_id, const char *preannounce_id, bool start_conversation)
{
  if (s_dnd) {
    LOGI(TAG, "announce: do not disturb, skipped");
    esphome_api_send_announce_finished(true);
    return;
  }
  if (s_announce_busy || media_id[0] == '\0') {
    LOGW(TAG, "announce: busy or empty, rejecting");
    esphome_api_send_announce_finished(false);
    return;
  }
  strncpy(s_announce_url, media_id, sizeof(s_announce_url) - 1);
  strncpy(s_announce_pre_url, preannounce_id, sizeof(s_announce_pre_url) - 1);
  s_announce_start_conversation = start_conversation;
  s_announce_report = true;
  s_announce_busy = true;
  aos_sem_signal(&s_announce_sem);
}

// play_media with announce: true. Same task as esphome_announce_cb().
void wyoming_play_announcement(const char *url)
{
  if (s_dnd) {
    LOGI(TAG, "announcement: do not disturb, skipped");
    return;
  }
  if (s_announce_busy || strlen(url) >= sizeof(s_announce_url)) {
    LOGW(TAG, "announcement: busy or url too long, dropped");
    return;
  }
  strcpy(s_announce_url, url);
  s_announce_pre_url[0] = '\0';
  s_announce_start_conversation = false;
  s_announce_report = false;
  s_announce_busy = true;
  aos_sem_signal(&s_announce_sem);
}

// Runs on the esphome_api connection task.
static void esphome_subscription_cb(bool subscribed)
{
  if (!subscribed) {
    call_stats_turn_failed();
    s_va_run_deadline = 0;
  }
  light_show_state_set(subscribed ? LIGHT_SHOW_READY : LIGHT_SHOW_SAT_CONN_PENDING);
  if (subscribed) {
    // HA reached us and we can talk back: good enough to keep a new image.
    ota_confirm();
  }
}

// Registered once in wyoming_init() (see below). Runs on the esphome_api
// connection task -- keep it quick, no blocking network I/O here beyond the
// already-async player_play() call.
static void va_test_event_cb(uint32_t event_type, const char *name, const char *value)
{
  if (event_type == ESPB_VA_EVENT_RUN_START) {
    call_stats_turn_running();
  } else if (event_type == ESPB_VA_EVENT_STT_END && strcmp(name, "text") == 0) {
    call_stats_turn_text(value);
  } else if (event_type == ESPB_VA_EVENT_ERROR && strcmp(name, "message") != 0) {
    call_stats_turn_error(value);
  } else if (event_type == ESPB_VA_EVENT_RUN_END) {
    call_stats_turn_error("");
  }
  if (event_type == ESPB_VA_EVENT_TTS_START) {
    s_va_tts_pending = true;
  } else if (event_type == ESPB_VA_EVENT_ERROR) {
    s_va_tts_pending = false;
    s_va_run_deadline = 0;
  } else if (event_type == ESPB_VA_EVENT_RUN_END) {
    s_va_run_ended = true;
    s_va_run_deadline = s_va_tts_pending ? aos_now_ms() + VA_TTS_WAIT_MS : 0;
  }
  if ((event_type == ESPB_VA_EVENT_STT_END || event_type == ESPB_VA_EVENT_ERROR ||
       event_type == ESPB_VA_EVENT_RUN_END) && s_esphome_streaming) {
    s_esphome_streaming = false;
    esphome_api_send_voice_assistant_audio(NULL, 0, true);
    LOGI(TAG, "esphome_va: stopped audio streaming (event_type=%u)", (unsigned)event_type);
    if (s_esphome_stream_stop_sem_ready) {
      aos_sem_signal(&s_esphome_stream_stop_sem);
    }
  }

  // LED states, mirroring fback_handle_sys_event()'s Wyoming-driven mapping
  // above: STT_END -> "processing" (speech captured, working on a reply),
  // TTS_START -> "answering" (about to speak), ERROR -> back to ready then
  // flash the error show. RUN_END is deliberately not handled here -- by
  // the time it arrives, TTS_END/playback may still be in progress (playback
  // finishing is handled in va_test_player_event() above instead).
  if (event_type == ESPB_VA_EVENT_STT_END) {
    light_show_state_msg_send(LIGHT_SHOW_PROCESSING, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
  } else if (event_type == ESPB_VA_EVENT_ERROR) {
    light_show_state_set(LIGHT_SHOW_READY);
    light_show_state_msg_send(LIGHT_SHOW_ERROR, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
  } else if (event_type == ESPB_VA_EVENT_TTS_START) {
    light_show_state_msg_send(LIGHT_SHOW_ANSWER, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
  } else if (event_type == ESPB_VA_EVENT_INTENT_END) {
    // Arrives as separate (name, value) calls for the same event -- capture
    // both; acted on later once TTS playback for this same turn finishes
    // (see va_test_player_event()'s PLAYER_EVENT_FINISH).
    if (strcmp(name, "conversation_id") == 0) {
      strncpy(s_va_conversation_id, value, sizeof(s_va_conversation_id) - 1);
      s_va_conversation_id[sizeof(s_va_conversation_id) - 1] = '\0';
    } else if (strcmp(name, "continue_conversation") == 0) {
      s_va_continue_conversation = (strcmp(value, "1") == 0);
    }
  }

  if (event_type == ESPB_VA_EVENT_TTS_END && strcmp(name, "url") == 0 && !s_announcing) {
    va_test_play_tts(value);
  }
  if (event_type == ESPB_VA_EVENT_TTS_END) {
    s_va_tts_pending = false;
    if (s_va_run_ended) {
      s_va_run_deadline = 0;
    }
  }
}

// One full ESPHome voice-assistant turn: request -> stream mic audio until
// an event_cb-driven stop -> (TTS playback happens asynchronously via the
// event callback once TTS_END arrives). Shared by the CLI test command and,
// when s_esphome_wake_enabled, the real wake-word path (see
// esphome_wake_worker_fn below) -- exactly what was verified manually
// against real HA on 2026-09-26 (see TODO.md), just reachable from three
// different triggers now (CLI, real wake word, follow-up). conversation_id
// is "" for a fresh turn (new conversation) or a HA-issued id to continue
// an existing one after a follow-up question.
static void esphome_run_voice_assistant_session(const char *conversation_id)
{
  uint32_t port = 0;
  bool va_error = false;
  const bool from_wake = s_turn_from_wake;
  const uint32_t from_chunk = s_turn_chunk;
  s_turn_from_wake = false;
  s_va_tts_pending = false;
  s_va_run_ended = false;
  s_va_run_deadline = aos_now_ms() + VA_RUN_MAX_MS;
  call_stats_turn_start(from_wake);
  media_player_hold();
  // Reset here, not just after consuming it, so a turn that errors out
  // before ever reaching INTENT_END can't leave a stale continue-conversation
  // flag from a previous, unrelated turn for some later playback-finish to
  // act on.
  s_va_continue_conversation = false;
  // Mirrors fback_handle_sys_event()'s WSAT_SYS_EVENT_WAKE_DETECTION -- we
  // are, from here on, actively listening for this turn.
  light_show_state_msg_send(LIGHT_SHOW_LISTENING, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
  LOGI(TAG, "esphome_va: sending VoiceAssistantRequest (conversation_id='%s')...", conversation_id);
  // USE_WAKE_WORD asks HA to run its OWN wake-word stage server-side, which
  // errors with "wake-engine-missing" on this satellite (on-device wake
  // word only, nothing configured for HA to run) -- confirmed 2026-09-26 by
  // decoding the VoiceAssistantEventResponse ERROR event. USE_VAD alone
  // means "wake word already happened locally, start the pipeline here".
  bool ok = esphome_api_send_voice_assistant_start(
      conversation_id, ESPB_VA_REQUEST_USE_VAD, 5000, &port, &va_error);
  if (!ok) {
    s_va_run_deadline = 0;
    call_stats_turn_failed();
    LOGE(TAG, "esphome_va: no VoiceAssistantResponse (no HA connection or timeout)");
    local_audio_play("wsat-is-disconnected.opus");
    light_show_state_set(LIGHT_SHOW_READY);
    light_show_state_msg_send(LIGHT_SHOW_ERROR, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
    return;
  }
  LOGI(TAG, "esphome_va: VoiceAssistantResponse port=%u error=%d", (unsigned)port, (int)va_error);
  if (va_error) {
    call_stats_turn_failed();
    s_va_run_deadline = 0;
    light_show_state_set(LIGHT_SHOW_READY);
    light_show_state_msg_send(LIGHT_SHOW_ERROR, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
    return;
  }

  LOGI(TAG, "esphome_va: streaming mic audio (stops on STT end)");
  if (!s_esphome_stream_stop_sem_ready) {
    aos_sem_new(&s_esphome_stream_stop_sem, 0);
    s_esphome_stream_stop_sem_ready = true;
  }
  // Drain any stale signal from a previous turn's timeout path racing this
  // one (same reasoning as the drain in esphome_api_send_voice_assistant_
  // start()).
  while (aos_sem_wait(&s_esphome_stream_stop_sem, 0) == 0) { }
  s_stream_start = from_wake ? from_chunk : s_pcm_written;
  s_stream_turn++;
  s_esphome_streaming = true;
  aos_sem_signal(&audio_sem);
  // Bug found 2026-09-28 (via the wakeup-timestamp diagnostics above): this
  // used to be a flat aos_msleep(15000) -- which blocks *this task* for the
  // full 15s no matter how soon va_test_event_cb() actually stopped
  // streaming, so a follow-up turn starting while this task was still stuck
  // in that leftover sleep couldn't be picked up until the sleep expired.
  // That's what the ~5s follow-up latency actually was (turn started at
  // T, follow-up fired at T+~5s, sleep ran until T+15s -- the worker task
  // simply wasn't back at aos_sem_wait() yet). A real wait-with-timeout,
  // signaled by va_test_event_cb() the moment streaming actually stops,
  // returns immediately instead.
  // In between, the device looks for the end of speech on its own.
  const long long started = aos_now_ms();
  long long last_speech = 0;
  int spoken_ms = 0;
  bool stopped;
  bool ended = false;
  while (!(stopped = aos_sem_wait(&s_esphome_stream_stop_sem, 40) == 0)) {
    long long now = aos_now_ms();
    bool speaking = s_speaking;
    if (speaking && now - started > SPEECH_SKIP_MS) {
      last_speech = now;
      spoken_ms += 40;
    }
    bool silent = spoken_ms >= SPEECH_MIN_MS && now - last_speech > SPEECH_SILENCE_MS;
    if (silent || (!speaking && spoken_ms < SPEECH_MIN_MS && now - started > SPEECH_WAIT_MS)) {
      ended = true;
      break;
    }
    if (now - started > SPEECH_TURN_MAX_MS) {
      break;
    }
  }
  if (!stopped && ended && s_esphome_streaming) {
    // HA transcribes what it has and goes on as usual.
    if (spoken_ms < SPEECH_MIN_MS) {
      call_stats_turn_quiet();
    }
    s_esphome_streaming = false;
    esphome_api_send_voice_assistant_audio(NULL, 0, true);
    LOGI(TAG, "esphome_va: end of speech by the device, %d ms spoken", spoken_ms);
  } else if (!stopped && s_esphome_streaming) {
    s_esphome_streaming = false;
    esphome_api_send_voice_assistant_audio(NULL, 0, true);
    s_va_run_deadline = 0;
    call_stats_turn_failed();
    LOGW(TAG, "esphome_va: no STT-end/error/run-end event within 15s, stopped by timeout");
    light_show_state_set(LIGHT_SHOW_READY);
    light_show_state_msg_send(LIGHT_SHOW_ERROR, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
  }
}

// Manual test path for the ESPHome-native-API voice-assistant flow (see
// TODO.md, "Voice-Assistant-Ablauf"). Lets us verify the flow against real
// HA from the console independent of s_esphome_wake_enabled/the real
// wake-word path.
void cmd_esphome_va_test(char *wbuf, int wbuf_len, int argc, char **argv) {
  esphome_wake_trigger(false, 0);
}

void cli_reg_cmd_esphome_va_test(void) {
  static const struct cli_command cmd_info = {"esphome_va_test", "send a test VoiceAssistantRequest", cmd_esphome_va_test};
  aos_cli_register_command(&cmd_info);
}

// Dedicated worker task so mic_evt_cb (called on the mic driver's own task)
// never blocks on the network -- it just signals this semaphore and returns
// immediately, exactly like wsat_wake_detection() itself only posts to
// Wyoming's own async state machine rather than running the turn inline.
static aos_sem_t s_esphome_wake_sem;
// What the worker should pass to esphome_run_voice_assistant_session() the
// next time it wakes -- "" for a fresh turn (real wake word), or a
// conversation_id for a follow-up. Set immediately before signaling. Known,
// accepted race: if a real wake word and a follow-up trigger land within
// microseconds of each other (practically never, since a follow-up only
// fires right as a reply finishes playing), the second write could be
// consumed by the wrong queued signal. Not worth a queue for how rare this
// is in practice.
static char s_esphome_pending_conversation_id[64] = {0};

// Taken by whoever triggers a turn, released by the worker when it is done.
static volatile uint32_t s_esphome_session_active = 0;

static void esphome_wake_worker_fn(void *arg)
{
  while (1) {
    aos_sem_wait(&s_esphome_wake_sem, AOS_WAIT_FOREVER);
    if (wyoming_is_playback_active()) {
      // Woken during a reply: stop talking, start listening.
      wyoming_stop_playback();
    }
    // Kept from the 2026-09-28 investigation into a ~5s follow-up latency
    // (root cause: esphome_run_voice_assistant_session()'s old flat
    // aos_msleep(15000), see its own comment below) -- still useful as a
    // quick trace of exactly when each turn actually starts.
    LOGI(TAG, "esphome_wake_worker: woke up, running session (conversation_id='%s')", s_esphome_pending_conversation_id);
    esphome_run_voice_assistant_session(s_esphome_pending_conversation_id);
    s_esphome_session_active = 0;
  }
}

static void esphome_wake_trigger(bool from_wake, uint32_t chunk)
{
  if (__atomic_exchange_n(&s_esphome_session_active, 1, __ATOMIC_ACQ_REL) != 0) {
    // Already listening; queueing this would start an unwanted extra turn
    // right after the current one.
    LOGD(TAG, "esphome_wake_trigger: session active, ignored");
    return;
  }
  s_turn_chunk = chunk;
  s_turn_from_wake = from_wake;
  s_esphome_pending_conversation_id[0] = '\0';
  aos_sem_signal(&s_esphome_wake_sem);
}

// Listening, waiting for an answer, or speaking.
bool wyoming_is_voice_busy(void)
{
  return s_esphome_session_active || s_announce_busy || wyoming_is_playback_active() ||
         aos_now_ms() < s_va_run_deadline;
}

bool wyoming_trigger_esphome_listen(void)
{
  if (!s_esphome_wake_enabled) {
    return false;
  }
  if (!app_network_internet_is_connected()) {
    local_audio_play("wifi-is-disconnected.opus");
    light_show_state_msg_send(LIGHT_SHOW_ERROR, LIGHT_SHOW_MSG_FLAGS(LIGHT_SHOW_MSG_FLAG_INTERRUPT));
    return true;
  }
  esphome_wake_trigger(false, 0);
  return true;
}

static void esphome_followup_trigger(const char *conversation_id)
{
  if (__atomic_exchange_n(&s_esphome_session_active, 1, __ATOMIC_ACQ_REL) != 0) {
    return;
  }
  strncpy(s_esphome_pending_conversation_id, conversation_id, sizeof(s_esphome_pending_conversation_id) - 1);
  s_esphome_pending_conversation_id[sizeof(s_esphome_pending_conversation_id) - 1] = '\0';
  LOGI(TAG, "esphome_followup_trigger: signaling worker");
  aos_sem_signal(&s_esphome_wake_sem);
}

// Called once from wyoming_init() -- always spawns the worker task
// regardless of s_esphome_wake_enabled (an idle task blocked on a semaphore
// costs nothing worth gating), so flipping the switch on later needs no
// further setup.
static void esphome_wake_worker_start(void)
{
  aos_sem_new(&s_esphome_wake_sem, 0);
  aos_task_t task_handle;
  // Rhino priority: lower number = higher priority (confirmed against
  // components/rhino/k_sched.c). Virtually every task in this SDK
  // (mic_streamer, wyoming_server, esphome_api, netmgr, the smart_audio
  // player task, ...) runs at the same AOS_DEFAULT_APP_PRI, so a small bump
  // lets this latency-sensitive task preempt same-priority background work
  // instead of waiting its turn in round-robin scheduling. Added 2026-09-28
  // alongside the real fix for that day's ~5s follow-up latency (the flat
  // aos_msleep(15000) in esphome_run_voice_assistant_session(), see its
  // comment) -- this bump alone didn't fix it, but is still worth keeping.
  aos_task_new_ext(&task_handle, "esphome_wake", esphome_wake_worker_fn, (void *)NULL, 4096, AOS_DEFAULT_APP_PRI - 2);

  aos_sem_new(&s_announce_sem, 0);
  aos_sem_new(&s_announce_done_sem, 0);
  aos_task_new_ext(&task_handle, "esphome_announce", esphome_announce_fn, (void *)NULL, 4096, AOS_DEFAULT_APP_PRI);
}

// Toggles which backend the real wake-word event triggers -- see
// s_esphome_wake_enabled above for why this is intentionally not persisted.
void cmd_esphome_wake_enable(char *wbuf, int wbuf_len, int argc, char **argv) {
  if (argc >= 2) {
    s_esphome_wake_enabled = (atoi(argv[1]) != 0);
  }
  LOGI(TAG, "esphome_wake_enable: real wake word now uses %s (resets to ESPHome on reboot)",
       s_esphome_wake_enabled ? "ESPHome" : "Wyoming");
}

void cli_reg_cmd_esphome_wake_enable(void) {
  static const struct cli_command cmd_info = {"esphome_wake_enable", "0|1: real wake word triggers Wyoming(0) or ESPHome(1, default)", cmd_esphome_wake_enable};
  aos_cli_register_command(&cmd_info);
}
