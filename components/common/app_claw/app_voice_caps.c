/*
 * Voice capabilities: listen (ASR), speak (TTS), play (WAV) and a hands-free
 * conversation loop (`va on`) that listens, asks the root Agent and speaks
 * the reply.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "claw_agent_mgr.h"
#include "claw_cap.h"
#include "claw_core.h"
#include "audio_hub.h"
#include "audio_mixer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "cap_voice";

int app_claw_voice_asr_text(int seconds, char *out, size_t out_size);
int app_claw_voice_speak(const char *text);
int app_claw_voice_play_wav(const char *path);

/* ------------------------------ hands-free loop --------------------------- */

static volatile bool s_loop_enabled;
static TaskHandle_t s_loop_task;
static volatile bool s_loop_busy;

static void voice_loop_task(void *arg)
{
    (void)arg;
    char text[512];
    while (1) {
        if (!s_loop_enabled) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        s_loop_busy = true;
        memset(text, 0, sizeof(text));
        int n = app_claw_voice_asr_text(5, text, sizeof(text));
        if (n > 0) {
            printf("va: heard \"%s\"\n", text);
            claw_core_response_t response = {0};
            uint32_t request_id = 0;
            esp_err_t err = claw_agent_mgr_start_root_run_text(
                text, "voice", CLAW_CORE_REQUEST_FLAG_PUBLISH_STAGE_MESSAGE,
                5000, &request_id);
            if (err == ESP_OK) {
                err = claw_agent_mgr_receive_root_for(request_id, &response, 130000);
            }
            if (err == ESP_OK && response.status == CLAW_CORE_RESPONSE_STATUS_OK &&
                response.text && response.text[0]) {
                printf("va: reply \"%s\"\n", response.text);
                app_claw_voice_speak(response.text);
            } else {
                printf("va: agent error (%s)\n", esp_err_to_name(err));
            }
            claw_core_response_free(&response);
        }
        s_loop_busy = false;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

void app_voice_set_volume(int percent)
{
    audio_mixer_handle_t mixer = NULL;
    if (audio_hub_get_mixer(&mixer) == ESP_OK && mixer) {
        audio_mixer_set_output_volume(mixer, percent);
        printf("vol: %d%%\n", percent);
    } else {
        printf("vol: mixer unavailable\n");
    }
}

bool app_voice_loop_enabled(void)
{
    return s_loop_enabled;
}

void app_voice_loop_set(bool enabled)
{
    if (enabled && !s_loop_task) {
        xTaskCreate(voice_loop_task, "voice_loop", 8192, NULL, 5, &s_loop_task);
    }
    s_loop_enabled = enabled;
    printf("va: %s\n", enabled ? "listening (hands-free)" : "stopped");
}

/* ------------------------------ capabilities ------------------------------ */

static esp_err_t voice_listen_execute(const char *input_json, const claw_cap_call_context_t *ctx,
                                      char *output, size_t output_size)
{
    (void)ctx;
    int seconds = 5;
    if (input_json && input_json[0]) {
        cJSON *root = cJSON_Parse(input_json);
        if (root) {
            cJSON *s = cJSON_GetObjectItemCaseSensitive(root, "seconds");
            if (cJSON_IsNumber(s)) {
                seconds = s->valueint;
            }
            cJSON_Delete(root);
        }
    }
    char text[512] = {0};
    int n = app_claw_voice_asr_text(seconds, text, sizeof(text));
    if (n < 0) {
        snprintf(output, output_size, "{\"error\":\"listen_failed\"}");
        return ESP_FAIL;
    }
    cJSON *out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "text", text);
    char *json = cJSON_PrintUnformatted(out);
    snprintf(output, output_size, "%s", json ? json : "{}");
    cJSON_free(json);
    cJSON_Delete(out);
    return ESP_OK;
}

static esp_err_t voice_speak_execute(const char *input_json, const claw_cap_call_context_t *ctx,
                                     char *output, size_t output_size)
{
    (void)ctx;
    const char *text = NULL;
    cJSON *root = input_json ? cJSON_Parse(input_json) : NULL;
    if (root) {
        cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (cJSON_IsString(t)) {
            text = t->valuestring;
        }
    }
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (text && text[0]) {
        err = app_claw_voice_speak(text) == 0 ? ESP_OK : ESP_FAIL;
    }
    snprintf(output, output_size, "{\"ok\":%s}", err == ESP_OK ? "true" : "false");
    cJSON_Delete(root);
    return err;
}

static esp_err_t voice_play_execute(const char *input_json, const claw_cap_call_context_t *ctx,
                                    char *output, size_t output_size)
{
    (void)ctx;
    const char *path = "/fatfs/record.wav";
    cJSON *root = input_json ? cJSON_Parse(input_json) : NULL;
    if (root) {
        cJSON *p = cJSON_GetObjectItemCaseSensitive(root, "path");
        if (cJSON_IsString(p)) {
            path = p->valuestring;
        }
    }
    esp_err_t err = app_claw_voice_play_wav(path) == 0 ? ESP_OK : ESP_FAIL;
    snprintf(output, output_size, "{\"ok\":%s}", err == ESP_OK ? "true" : "false");
    cJSON_Delete(root);
    return err;
}

static esp_err_t voice_loop_execute(const char *input_json, const claw_cap_call_context_t *ctx,
                                    char *output, size_t output_size)
{
    (void)ctx;
    bool enabled = false;
    cJSON *root = input_json ? cJSON_Parse(input_json) : NULL;
    if (root) {
        cJSON *e = cJSON_GetObjectItemCaseSensitive(root, "enabled");
        if (cJSON_IsBool(e)) {
            enabled = cJSON_IsTrue(e);
        }
    }
    app_voice_loop_set(enabled);
    snprintf(output, output_size, "{\"enabled\":%s}", enabled ? "true" : "false");
    cJSON_Delete(root);
    return ESP_OK;
}

static const claw_cap_descriptor_t s_voice_descriptors[] = {
    {
        .id = "voice_listen",
        .name = "voice_listen",
        .family = "voice",
        .description = "Capture the microphone and return the recognized text via iFlytek ASR.",
        .kind = CLAW_CAP_KIND_CALLABLE,
        .cap_flags = CLAW_CAP_FLAG_CALLABLE_BY_LLM,
        .input_schema_json = "{\"type\":\"object\",\"properties\":{\"seconds\":{\"type\":\"integer\","
                             "\"minimum\":1,\"maximum\":30,\"default\":5}}}",
        .execute = voice_listen_execute,
    },
    {
        .id = "voice_speak",
        .name = "voice_speak",
        .family = "voice",
        .description = "Speak text aloud through the speaker via iFlytek TTS.",
        .kind = CLAW_CAP_KIND_CALLABLE,
        .cap_flags = CLAW_CAP_FLAG_CALLABLE_BY_LLM,
        .input_schema_json = "{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}},"
                             "\"required\":[\"text\"]}",
        .execute = voice_speak_execute,
    },
    {
        .id = "voice_play",
        .name = "voice_play",
        .family = "voice",
        .description = "Play a 16 kHz mono 16-bit WAV file through the speaker.",
        .kind = CLAW_CAP_KIND_CALLABLE,
        .cap_flags = CLAW_CAP_FLAG_CALLABLE_BY_LLM,
        .input_schema_json = "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},"
                             "\"required\":[\"path\"]}",
        .execute = voice_play_execute,
    },
    {
        .id = "voice_loop",
        .name = "voice_loop",
        .family = "voice",
        .description = "Start or stop the hands-free conversation loop (listen, ask the Agent, speak).",
        .kind = CLAW_CAP_KIND_CALLABLE,
        .cap_flags = CLAW_CAP_FLAG_CALLABLE_BY_LLM,
        .input_schema_json = "{\"type\":\"object\",\"properties\":{\"enabled\":{\"type\":\"boolean\"}},"
                             "\"required\":[\"enabled\"]}",
        .execute = voice_loop_execute,
    },
};

static const claw_cap_group_t s_voice_group = {
    .group_id = "cap_voice",
    .descriptors = s_voice_descriptors,
    .descriptor_count = sizeof(s_voice_descriptors) / sizeof(s_voice_descriptors[0]),
};

esp_err_t app_voice_caps_register_group(void)
{
    if (claw_cap_group_exists(s_voice_group.group_id)) {
        return ESP_OK;
    }
    esp_err_t err = claw_cap_register_group(&s_voice_group);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register group failed: %s", esp_err_to_name(err));
    }
    return err;
}
