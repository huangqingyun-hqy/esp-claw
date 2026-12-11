/*
 * Voice input: stream microphone PCM to iFlytek's streaming dictation
 * (语音听写流式版, wss://iat-api.xfyun.cn/v2/iat) and print the transcript.
 *
 * Auth: hmac-sha256 over "host/date/request-line", base64, URL-encoded.
 * Protocol: classic IAT JSON frames (first status=0, middle status=1,
 * last status=2 with empty audio).
 */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_log.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "esp_websocket_client.h"
#include "esp_heap_caps.h"
#include "esp_crt_bundle.h"

#include "audio_hub.h"
#include "audio_capture.h"

static const char *TAG = "claw_voice";

/* iFlytek app credentials (语音听写流式版). Override at build time if needed. */
#ifndef CLAW_ASR_APPID
#define CLAW_ASR_APPID   "619b598a"
#endif
#ifndef CLAW_ASR_KEY
#define CLAW_ASR_KEY     "e7042cbd2d936bd4d281f673d0c930eb"
#endif
#ifndef CLAW_ASR_SECRET
#define CLAW_ASR_SECRET  "MGJmNTc3ZjIyOTUwZjI5NDU5MGQxMzk1"
#endif

#define ASR_HOST "iat-api.xfyun.cn"
#define ASR_PATH "/v2/iat"

#define WS_CONNECTED_BIT BIT0
#define WS_DONE_BIT      BIT1

#define ASR_SEG_MAX 32
typedef struct {
    EventGroupHandle_t events;
    char seg[ASR_SEG_MAX][64];
    int seg_count;
    char text[1024];
    size_t text_len;
    int final_seen;
} asr_ctx_t;

static void asr_join_text(asr_ctx_t *ctx)
{
    ctx->text_len = 0;
    ctx->text[0] = '\0';
    /* Segment indices from iFlytek are 1-based: seg[0] is unused. */
    for (int i = 1; i < ctx->seg_count; i++) {
        size_t n = strlen(ctx->seg[i]);
        if (ctx->text_len + n >= sizeof(ctx->text)) break;
        memcpy(ctx->text + ctx->text_len, ctx->seg[i], n);
        ctx->text_len += n;
    }
    ctx->text[ctx->text_len] = '\0';
}

static void handle_result(asr_ctx_t *ctx, cJSON *result)
{
    cJSON *pgs_item = cJSON_GetObjectItemCaseSensitive(result, "pgs");
    const char *pgs = cJSON_IsString(pgs_item) ? pgs_item->valuestring : NULL;

    cJSON *ws = cJSON_GetObjectItemCaseSensitive(result, "ws");
    if (!cJSON_IsArray(ws)) return;

    char piece[64] = {0};
    size_t plen = 0;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, ws) {
        cJSON *cw = cJSON_GetObjectItemCaseSensitive(item, "cw");
        cJSON *first = cJSON_IsArray(cw) ? cJSON_GetArrayItem(cw, 0) : NULL;
        cJSON *w = first ? cJSON_GetObjectItemCaseSensitive(first, "w") : NULL;
        if (cJSON_IsString(w)) {
            size_t n = strlen(w->valuestring);
            if (plen + n < sizeof(piece)) {
                memcpy(piece + plen, w->valuestring, n);
                plen += n;
            }
        }
    }
    piece[plen] = '\0';
    if (plen == 0) {
        return;
    }

    if (pgs && strcmp(pgs, "rpl") == 0) {
        /* Dynamic correction: replace segments [rg0, rg1] (1-based). */
        cJSON *rg = cJSON_GetObjectItemCaseSensitive(result, "rg");
        int rg0 = 1, rg1 = 1;
        if (cJSON_IsArray(rg) && cJSON_GetArraySize(rg) >= 2) {
            rg0 = cJSON_GetArrayItem(rg, 0)->valueint;
            rg1 = cJSON_GetArrayItem(rg, 1)->valueint;
        }
        if (rg0 < 1) rg0 = 1;
        if (rg1 < rg0) rg1 = rg0;
        if (rg1 >= ASR_SEG_MAX) rg1 = ASR_SEG_MAX - 1;
        strlcpy(ctx->seg[rg0], piece, sizeof(ctx->seg[rg0]));
        for (int i = rg0 + 1; i <= rg1; i++) {
            ctx->seg[i][0] = '\0';
        }
        if (ctx->seg_count < rg1 + 1) {
            ctx->seg_count = rg1 + 1;
        }
    } else {
        if (ctx->seg_count == 0) {
            ctx->seg_count = 1;   /* first usable slot is index 1 */
        }
        if (ctx->seg_count < ASR_SEG_MAX) {
            strlcpy(ctx->seg[ctx->seg_count], piece, sizeof(ctx->seg[ctx->seg_count]));
            ctx->seg_count++;
        }
    }
    asr_join_text(ctx);
}

static void ws_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)base;
    asr_ctx_t *ctx = (asr_ctx_t *)handler_args;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        xEventGroupSetBits(ctx->events, WS_CONNECTED_BIT);
        break;
    case WEBSOCKET_EVENT_DATA: {
        /* Only handle complete single-frame text messages. */
        if (data->op_code != 0x01 || data->payload_offset != 0) {
            break;
        }
        cJSON *root = cJSON_ParseWithLength(data->data_ptr, data->data_len);
        if (!root) {
            break;
        }
        cJSON *header = cJSON_GetObjectItemCaseSensitive(root, "header");
        cJSON *code_it = header ? cJSON_GetObjectItemCaseSensitive(header, "code")
                                : cJSON_GetObjectItemCaseSensitive(root, "code");
        int code = cJSON_IsNumber(code_it) ? code_it->valueint : 0;
        if (code != 0) {
            cJSON *msg_it = header ? cJSON_GetObjectItemCaseSensitive(header, "message")
                                   : cJSON_GetObjectItemCaseSensitive(root, "message");
            ESP_LOGW(TAG, "iFlytek error %d: %s", code,
                     cJSON_IsString(msg_it) ? msg_it->valuestring : "(no message)");
            ctx->final_seen = 1;
            cJSON_Delete(root);
            break;
        }
        cJSON *data_obj = cJSON_GetObjectItemCaseSensitive(root, "data");
        if (cJSON_IsObject(data_obj)) {
            cJSON *result = cJSON_GetObjectItemCaseSensitive(data_obj, "result");
            if (result) {
                handle_result(ctx, result);
            }
            cJSON *status = cJSON_GetObjectItemCaseSensitive(data_obj, "status");
            if (cJSON_IsNumber(status) && status->valueint == 2) {
                ctx->final_seen = 1;
            }
        }
        cJSON_Delete(root);
        break;
    }
    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGE(TAG, "websocket error event");
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        ctx->final_seen = 1;
        xEventGroupSetBits(ctx->events, WS_DONE_BIT);
        break;
    default:
        break;
    }
}

/* Minimal URL encoder for base64 payloads ('+', '/', '=' need escaping). */
static void url_encode(const char *src, char *dst, size_t dst_size)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; src[i] && o + 4 < dst_size; i++) {
        unsigned char c = (unsigned char)src[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 0x0F];
        }
    }
    dst[o] = '\0';
}

static bool build_signed_url(char *out, size_t out_size, const char *host, const char *path)
{
    time_t now = time(NULL);
    struct tm tm_gmt;
    char date[64];
    gmtime_r(&now, &tm_gmt);
    strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &tm_gmt);

    char origin[256];
    snprintf(origin, sizeof(origin), "host: %s\ndate: %s\nGET %s HTTP/1.1", host, date, path);

    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    unsigned char digest[32];
    if (mbedtls_md_hmac(md, (const unsigned char *)CLAW_ASR_SECRET, strlen(CLAW_ASR_SECRET),
                        (const unsigned char *)origin, strlen(origin), digest) != 0) {
        return false;
    }
    unsigned char sig_b64[64];
    size_t sig_len = 0;
    if (mbedtls_base64_encode(sig_b64, sizeof(sig_b64) - 1, &sig_len, digest, sizeof(digest)) != 0) {
        return false;
    }
    sig_b64[sig_len] = '\0';

    char auth_origin[256];
    int n = snprintf(auth_origin, sizeof(auth_origin),
                     "api_key=\"%s\", algorithm=\"hmac-sha256\", headers=\"host date request-line\", signature=\"%s\"",
                     CLAW_ASR_KEY, (char *)sig_b64);
    if (n <= 0 || n >= (int)sizeof(auth_origin)) {
        return false;
    }
    unsigned char auth_b64[384];
    size_t auth_len = 0;
    if (mbedtls_base64_encode(auth_b64, sizeof(auth_b64) - 1, &auth_len,
                              (const unsigned char *)auth_origin, (size_t)n) != 0) {
        return false;
    }
    auth_b64[auth_len] = '\0';

    char auth_enc[1024], date_enc[128];
    url_encode((const char *)auth_b64, auth_enc, sizeof(auth_enc));
    url_encode(date, date_enc, sizeof(date_enc));
    snprintf(out, out_size, "wss://%s%s?authorization=%s&date=%s&host=%s",
             host, path, auth_enc, date_enc, host);
    return true;
}

static int b64_text(char *dst, size_t dst_size, const uint8_t *src, size_t len)
{
    size_t out_len = 0;
    if (mbedtls_base64_encode((unsigned char *)dst, dst_size - 1, &out_len, src, len) != 0) {
        return -1;
    }
    dst[out_len] = '\0';
    return (int)out_len;
}

int app_claw_voice_asr_text(int seconds, char *out, size_t out_size)
{
    if (seconds < 1) seconds = 1;
    if (seconds > 30) seconds = 30;

    time_t now = time(NULL);
    struct tm tm_check;
    gmtime_r(&now, &tm_check);
    if (tm_check.tm_year + 1900 < 2024) {
        printf("asr: system time not synchronized (run after SNTP); aborting\n");
        return -1;
    }

    char url[1600];
    if (!build_signed_url(url, sizeof(url), ASR_HOST, ASR_PATH)) {
        printf("asr: failed to build signed url\n");
        return -1;
    }

    audio_capture_handle_t capture = NULL;
    audio_capture_sub_handle_t sub = NULL;
    if (audio_hub_get_capture(&capture) != ESP_OK || !capture) {
        printf("asr: audio capture unavailable\n");
        return -1;
    }
    audio_capture_sub_format_t fmt = { .sample_rate = 16000, .channels = 1, .bits = 16 };

    asr_ctx_t ctx = { 0 };
    int text_len = -1;
    ctx.events = xEventGroupCreate();

    char *json_buf = malloc(16384);
    char *b64_buf = malloc(8192);
    static int16_t batch[1600];   /* 100 ms */

    printf("asr: heap internal=%u psram=%u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    esp_websocket_client_config_t ws_cfg = {
        .uri = url,
        .buffer_size = 8192,
        .reconnect_timeout_ms = 0,
        .network_timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_websocket_client_handle_t client = esp_websocket_client_init(&ws_cfg);
    if (!client || !json_buf || !b64_buf) {
        printf("asr: init failed\n");
        goto cleanup;
    }
    esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, ws_event_handler, &ctx);
    if (esp_websocket_client_start(client) != ESP_OK) {
        printf("asr: websocket start failed\n");
        goto cleanup;
    }
    EventBits_t bits = xEventGroupWaitBits(ctx.events, WS_CONNECTED_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(20000));
    if (!(bits & WS_CONNECTED_BIT)) {
        printf("asr: websocket connect timeout\n");
        goto cleanup;
    }
    /* Subscribe only after the TLS handshake: capture data overflows the
     * subscriber ring while the connection is still being established. */
    if (audio_capture_open_subscriber(capture, AUDIO_CAPTURE_SUB_APP, &fmt, "console/asr", &sub) != ESP_OK) {
        printf("asr: open capture subscriber failed\n");
        goto cleanup;
    }
    printf("asr: listening %d s, please speak...\n", seconds);

    int sent = 0;
    int frames = seconds * 10;                     /* 10 batches of 100 ms */
    for (int i = 0; i < frames; i++) {
        size_t got = 0;
        while (got < sizeof(batch)) {
            size_t one = audio_capture_sub_read(sub, (uint8_t *)batch + got,
                                                sizeof(batch) - got, 2000);
            if (one < sizeof(int16_t)) {
                break;
            }
            got += one;
        }
        if (got < sizeof(int16_t)) {
            continue;
        }
        {
            /* Loudness check: distinguish a silent capture path from a
             * protocol problem when iFlytek returns no text. */
            int16_t *s = (int16_t *)batch;
            size_t n = got / sizeof(int16_t);
            int64_t sum_sq = 0;
            for (size_t k = 0; k < n; k++) {
                sum_sq += (int64_t)s[k] * s[k];
            }
            if (i % 10 == 0) {
                printf("asr: batch %d rms=%u\n", i, (unsigned)sqrt((double)sum_sq / (n ? n : 1)));
            }
        }
        if (b64_text(b64_buf, 8192, (const uint8_t *)batch, got) < 0) {
            continue;
        }
        if (sent == 0) {
            snprintf(json_buf, 16384,
                     "{\"common\":{\"app_id\":\"%s\"},"
                     "\"business\":{\"language\":\"zh_cn\",\"domain\":\"iat\",\"accent\":\"mandarin\",\"vad_eos\":10000,\"dwa\":\"wpgs\"},"
                     "\"data\":{\"status\":0,\"format\":\"audio/L16;rate=16000\",\"encoding\":\"raw\",\"audio\":\"%s\"}}",
                     CLAW_ASR_APPID, b64_buf);
        } else {
            int st = (i + 1 == frames) ? 2 : 1;   /* last audio frame carries status 2 */
            snprintf(json_buf, 16384,
                     "{\"data\":{\"status\":%d,\"format\":\"audio/L16;rate=16000\",\"encoding\":\"raw\",\"audio\":\"%s\"}}",
                     st, b64_buf);
        }
        int sent_bytes = esp_websocket_client_send_text(client, json_buf, (int)strlen(json_buf), pdMS_TO_TICKS(1000));
        if (sent_bytes < 0) {
            printf("asr: ws send failed, aborting\n");
            break;
        }
        sent++;
    }
    snprintf(json_buf, 16384,
             "{\"data\":{\"status\":2,\"format\":\"audio/L16;rate=16000\",\"encoding\":\"raw\",\"audio\":\"\"}}");
    esp_websocket_client_send_text(client, json_buf, strlen(json_buf), pdMS_TO_TICKS(5000));
    /* Capture done: release the subscriber so its ring stops overflowing. */
    if (sub) {
        audio_capture_close_subscriber(sub);
        sub = NULL;
    }

    /* Wait for the final result. */
    for (int i = 0; i < 100 && !ctx.final_seen; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    if (out && out_size > 0) {
        strlcpy(out, ctx.text, out_size);
    }
    text_len = (int)ctx.text_len;

cleanup:
    if (client) esp_websocket_client_destroy(client);
    if (sub) audio_capture_close_subscriber(sub);
    if (ctx.events) vEventGroupDelete(ctx.events);
    free(json_buf);
    free(b64_buf);
    return text_len;
}

/* REPL-friendly wrapper that prints the transcript. */
int app_claw_voice_asr(int seconds)
{
    char text[512] = {0};
    int n = app_claw_voice_asr_text(seconds, text, sizeof(text));
    if (n > 0) {
        printf("ASR: %s\n", text);
    } else if (n == 0) {
        printf("ASR: (no text recognized)\n");
    }
    return n;
}
