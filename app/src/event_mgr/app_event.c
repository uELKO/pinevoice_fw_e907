/*
 * Copyright (C) 2019-2022 Alibaba Group Holding Limited
 */

#include <esphome_api/esphome_api.h>
#include <ulog/ulog.h>

#include <uservice/eventid.h>
#include <uservice/uservice.h>
#include <yoc/mic.h>
#include <aos/kernel.h>
#include <ulog/ulog.h>

#include "player/app_player.h"
#include "app_event.h"
#include "display/pwm_led/pwm_led.h"
#include "bl_reason_code.h"

#define TAG "STATUS"

status_event_t g_status_event_list[] = {
    /*系统*/
    { EVENT_STATUS_STARTING, "starting" },
    { EVENT_KEY_PRESSED, "keypress" },
    { EVENT_PLAYER_CHANGE, "player status change"},

    /*配网*/
    { EVENT_STATUS_WIFI_PROV_START, "wifiprov" },
    { EVENT_STATUS_WIFI_PROV_ALREADY_START, "wifiprov runing" },
    { EVENT_STATUS_WIFI_PROV_TIMEOUT, "wifiprov timeout" },
    { EVENT_STATUS_WIFI_PROV_FAILED, "wifiprov failed" },
    { EVENT_STATUS_WIFI_PROV_RECVED, "wifiprov recved" },

    /*网络连接*/
    { EVENT_STATUS_WIFI_CONN_SUCCESS, "wifi conn" },
    { EVENT_STATUS_WIFI_CONN_FAILED, "wifi failed" },
    { EVENT_STATUS_NTP_SUCCESS, "ntp succ" },

    /*蓝牙*/
    { EVENT_STATUS_BT_CONNECTED, "bt conn" },
    { EVENT_STATUS_BT_DISCONNECTED, "bt disconn" },

    /*唤醒*/
    { EVENT_STATUS_SESSION_START, "session start" },
    { EVENT_STATUS_SESSION_STOP, "session stop" },

    /*交互*/
    { EVENT_STATUS_NLP_NOTHING, "nlp nothing" },
    { EVENT_STATUS_NLP_UNKNOWN, "nlp unknown" },

    /* 播放器事件 */
    { EVENT_MEDIA_START, "audio start" },
    { EVENT_MEDIA_SYSTEM_START, "tone start"},
    { EVENT_MEDIA_MUSIC_FINISH, "audio finish" },
    { EVENT_MEDIA_SYSTEM_FINISH, "tone finish" },
    { EVENT_MEDIA_MUSIC_ERROR, "audio error" },
    { EVENT_MEDIA_SYSTEM_ERROR, "tone error" },

    /* 调试 */
    { EVENT_DEBUG_EVENT_BLOCK, "block 60 second" },
};

int g_status_event_list_count = sizeof(g_status_event_list) / sizeof(status_event_t);

static long long g_notify_play_status = 0;

static void app_event_mgr(uint32_t event_id, const void *data, void *context)
{
    LOGI(TAG, "Event ID = %x", event_id);

    switch (event_id) {
            /*系统*/
        case EVENT_STATUS_STARTING:
            if(BL_RST_POWER_OFF == bl_sys_rstinfo_get_ext())
                // TODO: local_audio_play("sys_starting_en.mp3");
            break;
        case EVENT_KEY_PRESSED:
            // TODO: REMOVE app_display_show(DISP_SHOW_KEYPRESS);
            break;
        case EVENT_PLAYER_CHANGE:
            break;

            /*配网*/
        case EVENT_STATUS_WIFI_PROV_START:
            // light_show_state_msg_send(LIGHT_SHOW_NET_DISCONNECTED, NULL);
            // TODO: local_audio_play("wifiprov_start_en.mp3");
            break;
        case EVENT_STATUS_WIFI_PROV_ALREADY_START:
            // light_show_state_msg_send(LIGHT_SHOW_NET_DISCONNECTED, NULL);
            // TODO: local_audio_play("wifiprov_already_start.mp3");
            break;
        case EVENT_STATUS_WIFI_PROV_TIMEOUT:
            // light_show_state_msg_send(LIGHT_SHOW_NET_DISCONNECTED, NULL);
            // TODO: local_audio_play("wifiprov_timeout_en.mp3");
            break;
        case EVENT_STATUS_WIFI_PROV_FAILED:
            // light_show_state_msg_send(LIGHT_SHOW_NET_DISCONNECTED, NULL);
            // TODO: local_audio_play("wifiprov_timeout_en.mp3");
            break;
        case EVENT_STATUS_WIFI_PROV_RECVED:
            // light_show_state_msg_send(LIGHT_SHOW_NET_DISCONNECTED, NULL);
            // TODO: local_audio_play("wifiprov_recved_en.mp3");
            break;

            /*网络连接*/
        case EVENT_STATUS_WIFI_CONN_SUCCESS:
            light_show_state_set(esphome_api_voice_assistant_subscribed() ? LIGHT_SHOW_READY
                                                                          : LIGHT_SHOW_SAT_CONN_PENDING);
            break;
        case EVENT_STATUS_WIFI_CONN_FAILED:
            if (light_show_state_get() != LIGHT_SHOW_PROVISIONING) { // TODO: Eugh, rework
                light_show_state_set(LIGHT_SHOW_WIFI_CONNECTING);
            }
            if(BL_RST_POWER_OFF == bl_sys_rstinfo_get_ext())
            {
                // light_show_state_msg_send(LIGHT_SHOW_NET_DISCONNECTED, NULL);
                // TODO: local_audio_play("wifi_conn_fail_en.mp3");
            }
            break;
        case EVENT_STATUS_NTP_SUCCESS:
            if(BL_RST_POWER_OFF == bl_sys_rstinfo_get_ext())
            {
                // light_show_state_msg_send(LIGHT_SHOW_NET_CONNECTED, NULL);
                // TODO: local_audio_play("wifi_conn_succ_en.mp3");
            }
            break;

            /*蓝牙*/
        case EVENT_STATUS_BT_CONNECTED:
            // TODO: local_audio_play("bt_connected.mp3");
            // ad2p断开是否启动广播
            //app_bt_adv_enable(1);
            break;
        case EVENT_STATUS_BT_DISCONNECTED:
            // TODO: local_audio_play("bt_disconnected.mp3");
            break;

            /*唤醒*/
        case EVENT_STATUS_SESSION_START:
            g_notify_play_status = aos_now_ms();
            aui_mic_control(MIC_CTRL_NOTIFY_PLAYER_STATUS, 1, 200);
            local_wakeup_audio_play("wakeup.wav");
            break;
        case EVENT_STATUS_SESSION_STOP:
            break;

            /*交互*/
        case EVENT_STATUS_NLP_NOTHING:
            // TODO: local_audio_play("npl_nothing.mp3");
            break;
        case EVENT_STATUS_NLP_UNKNOWN:
            // TODO: local_audio_play("npl_unknown.mp3");
            break;

            /*播放器*/
        case EVENT_MEDIA_START:
            break;
        case EVENT_MEDIA_SYSTEM_START:
            // LOGD(TAG, "T2");
            // light_show_state_msg_send(LIGHT_SHOW_TALKING_ACTIVE, NULL);
            break;
        case EVENT_MEDIA_MUSIC_FINISH:
            // LOGD(TAG, "T3");
            // event_publish_delay(EVENT_PLAYER_CHANGE, NULL, 500);
            break;
        case EVENT_MEDIA_SYSTEM_FINISH:
            // LOGD(TAG, "T4");
            // if (g_notify_play_status) {
            //     LOGD(TAG, "play time %d ms", (int)(aos_now_ms() - g_notify_play_status));
            //     aui_mic_control(MIC_CTRL_NOTIFY_PLAYER_STATUS, 0, 200);
            //     g_notify_play_status = 0;
            // }
            // light_show_state_msg_send(LIGHT_SHOW_TALKING_STOP, NULL);
            // event_publish_delay(EVENT_PLAYER_CHANGE, NULL, 500);
            break;
        case EVENT_MEDIA_MUSIC_ERROR:
            break;
        case EVENT_MEDIA_SYSTEM_ERROR:
            break;
        case EVENT_DEBUG_EVENT_BLOCK:
            LOGI(TAG, "block 60 second");
            aos_msleep(60000);
            LOGI(TAG, "block finished");
            break;
        default:
            break;
    }

}

void app_event_update(int eventid)
{
    event_publish(eventid, NULL);
}

void app_event_init()
{
    for (int i = 0; i < g_status_event_list_count; i++) {
        event_subscribe(g_status_event_list[i].eventid, app_event_mgr, NULL);
    }
}
