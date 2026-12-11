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
        xTaskCreate(voice_loop_task, "voice_loop", 16384, NULL, 5, &s_loop_task);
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

/* Strip fenced code blocks, inline code, markdown markers and URLs so TTS
 * speaks prose only. Returns the usable length (0 = nothing speakable). */
static size_t sanitize_for_speech(const char *in, char *out, size_t cap)
{
    bool in_fence = false;
    size_t o = 0;
    const char *p = in;
    while (*p && o + 4 < cap) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);

        /* Fence toggle (``` or ~~~). */
        if ((len >= 3 && strncmp(p, "```", 3) == 0) ||
            (len >= 3 && strncmp(p, "~~~", 3) == 0)) {
            in_fence = !in_fence;
            p += len + (eol ? 1 : 0);
            continue;
        }
        if (!in_fence) {
            for (size_t i = 0; i < len && o + 2 < cap; i++) {
                char c = p[i];
                if (c == '`' || c == '*' || c == '#' || c == '|' || c == '_') {
                    continue;
                }
                if (c == '[' || c == ']' || c == '(' || c == ')') {
                    continue;
                }
                if (c == ' ' && (o == 0 || out[o - 1] == ' ')) {
                    continue;
                }
                if ((unsigned char)c < 0x20 && c != '\n') {
                    continue;
                }
                out[o++] = c;
            }
            if (o + 1 < cap) {
                out[o++] = ' ';
            }
        }
        p += len + (eol ? 1 : 0);
    }
    /* Trim trailing spaces. */
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\n')) {
        o--;
    }
    if (o + 1 < cap) {
        out[o] = '\0';
    } else {
        out[cap - 1] = '\0';
        o = cap - 1;
    }
    return o;
}

/* Run TTS off the caller's task: the event router must never block on a
 * multi-second network operation. One speak at a time. */
static volatile bool s_speak_running;

static void speak_task(void *arg)
{
    char *text = (char *)arg;
    app_claw_voice_speak(text);
    free(text);
    s_speak_running = false;
    vTaskDelete(NULL);
}

static bool speak_async(const char *text)
{
    if (s_speak_running) {
        printf("voice_speak: busy, dropping\n");
        return false;
    }
    char *copy = strdup(text);
    if (!copy) {
        return false;
    }
    s_speak_running = true;
    if (xTaskCreate(speak_task, "voice_speak", 12288, copy, 4, NULL) != pdPASS) {
        s_speak_running = false;
        free(copy);
        return false;
    }
    return true;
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
        /* Speak only a short summary:
         * 1) an explicit "[SPEAK] ..." line wins;
         * 2) otherwise the first sentence of the sanitized reply (the persona
         *    is told to lead with the answer, so that is the summary). */
        char *spoken = calloc(1, 512);
        if (spoken) {
            const char *mark = strstr(text, "[SPEAK]");
            if (mark) {
                mark += strlen("[SPEAK]");
                while (*mark == ' ' || *mark == '\t') mark++;
                const char *end = mark;
                while (*end && *end != '\n' && *end != '\r' &&
                       (size_t)(end - mark) < 200) end++;
                memcpy(spoken, mark, (size_t)(end - mark));
                spoken[end - mark] = '\0';
            } else {
                sanitize_for_speech(text, spoken, 512);
                /* Keep the first sentence only. Prefer CJK terminators; an
                 * ASCII '.' only counts when it is not a decimal point and
                 * the sentence is long enough to be meaningful. */
                char *cut = NULL;
                for (char *s = spoken; *s; s++) {
                    if ((unsigned char)s[0] == 0xE3 && (unsigned char)s[1] == 0x80 &&
                        ((unsigned char)s[2] == 0x82 || (unsigned char)s[2] == 0x81)) {
                        cut = s;
                        break;
                    }
                    if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBC &&
                        ((unsigned char)s[2] == 0x81 || (unsigned char)s[2] == 0x9F)) {
                        cut = s;
                        break;
                    }
                    if (*s == '\n') {
                        cut = s;
                        break;
                    }
                    if (*s == '.' || *s == '!' || *s == '?') {
                        bool decimal = (*s == '.' && s > spoken &&
                                        s[-1] >= '0' && s[-1] <= '9' &&
                                        s[1] >= '0' && s[1] <= '9');
                        if (!decimal) {
                            cut = s;
                            break;
                        }
                    }
                }
                if (cut && (cut - spoken) >= 6) {
                    cut[0] = '\0';
                } else if (!cut || (cut - spoken) < 6) {
                    /* No usable terminator: cap at a reasonable spoken length. */
                    if (strlen(spoken) > 160) {
                        spoken[160] = '\0';
                    }
                }
            }
            if (spoken[0]) {
                err = speak_async(spoken) ? ESP_OK : ESP_FAIL;
            } else {
                printf("voice_speak: nothing speakable\n");
                err = ESP_ERR_INVALID_STATE;
            }
            free(spoken);
        }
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
