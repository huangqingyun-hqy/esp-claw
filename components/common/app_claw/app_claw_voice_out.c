/*
 * Voice output: iFlytek TTS playback and WAV file playback through the
 * audio_hub mixer (ES8311 -> NS4150B -> speaker).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_crt_bundle.h"
#include "esp_websocket_client.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"

#include "audio_hub.h"
#include "audio_mixer.h"

static const char *TAG = "claw_voice_out";

#ifndef CLAW_ASR_APPID
#define CLAW_ASR_APPID   "619b598a"
#endif
#ifndef CLAW_ASR_KEY
#define CLAW_ASR_KEY     "e7042cbd2d936bd4d281f673d0c930eb"
#endif
#ifndef CLAW_ASR_SECRET
#define CLAW_ASR_SECRET  "MGJmNTc3ZjIyOTUwZjI5NDU5MGQxMzk1"
#endif

#define TTS_HOST "tts-api.xfyun.cn"
#define TTS_PATH "/v2/tts"
#define PLAY_CHUNK_BYTES 640        /* 20 ms @ 16 kHz mono 16-bit */

#define WS_CONNECTED_BIT BIT0

typedef struct {
    EventGroupHandle_t events;
    audio_mixer_track_handle_t track;
    int code;
    volatile int done;
    char *msg;
    size_t msg_len;
    size_t msg_total;
} tts_ctx_t;

/* ---- signed url (hmac-sha256) ------------------------------------------- */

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

static bool sign_url(char *out, size_t out_size, const char *host, const char *path)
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

/* ---- mixer helpers ------------------------------------------------------- */

static void mixer_drain(audio_mixer_track_handle_t track)
{
    audio_mixer_track_status_t st;
    for (int i = 0; i < 100; i++) {
        if (audio_mixer_track_get_status(track, &st) != ESP_OK || st.queued_bytes == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void tts_write_pcm(tts_ctx_t *ctx, const char *b64, int b64_len)
{
    if (!ctx->track || b64_len <= 0) {
        return;
    }
    static uint8_t *pcm;
    if (!pcm) {
        pcm = malloc(262144);
        if (!pcm) {
            ESP_LOGE(TAG, "pcm buffer alloc failed");
            return;
        }
    }
    size_t out_len = 0;
    int derr = mbedtls_base64_decode(pcm, 262144, &out_len,
                                     (const unsigned char *)b64, (size_t)b64_len);
    if (derr != 0) {
        ESP_LOGE(TAG, "base64 decode failed: %d (b64_len=%d)", derr, b64_len);
        return;
    }
    size_t off = 0;
    while (off < out_len) {
        size_t n = out_len - off;
        if (n > PLAY_CHUNK_BYTES) {
            n = PLAY_CHUNK_BYTES;
        }
        size_t wrote = audio_mixer_track_write(ctx->track, pcm + off, n);
        off += wrote;
        if (wrote < n) {
            break;
        }
    }
}

static void tts_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)base;
    tts_ctx_t *ctx = (tts_ctx_t *)handler_args;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        xEventGroupSetBits(ctx->events, WS_CONNECTED_BIT);
        break;
    case WEBSOCKET_EVENT_DATA: {
        if (data->op_code != 0x01) {
            break;
        }
        /* Reassemble messages split across WS frames. */
        if (data->payload_offset == 0) {
            ctx->msg_len = 0;
            ctx->msg_total = (data->payload_len > 0) ? (size_t)data->payload_len : (size_t)data->data_len;
            if (ctx->msg_total + 1 > 262144) {
                ctx->msg_total = 0;   /* absurd message, drop */
            }
            if (ctx->msg_total && ctx->msg == NULL) {
                ctx->msg = malloc(262144);
            }
            if (ctx->msg == NULL) {
                break;
            }
        }
        if (ctx->msg == NULL || ctx->msg_len + (size_t)data->data_len > ctx->msg_total) {
            break;
        }
        memcpy(ctx->msg + ctx->msg_len, data->data_ptr, (size_t)data->data_len);
        ctx->msg_len += (size_t)data->data_len;
        if (ctx->msg_len < ctx->msg_total) {
            break;   /* wait for more fragments */
        }
        cJSON *root = cJSON_ParseWithLength(ctx->msg, ctx->msg_len);
        if (!root) {
            break;
        }
        cJSON *code_it = cJSON_GetObjectItemCaseSensitive(root, "code");
        int code = cJSON_IsNumber(code_it) ? code_it->valueint : 0;
        if (code != 0) {
            cJSON *msg_it = cJSON_GetObjectItemCaseSensitive(root, "message");
            ESP_LOGW(TAG, "TTS error %d: %s", code,
                     cJSON_IsString(msg_it) ? msg_it->valuestring : "(no message)");
            ctx->code = code;
            ctx->done = 1;
            cJSON_Delete(root);
            break;
        }
        cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "data");
        if (cJSON_IsObject(d)) {
            cJSON *audio = cJSON_GetObjectItemCaseSensitive(d, "audio");
            if (cJSON_IsString(audio)) {
                tts_write_pcm(ctx, audio->valuestring, (int)strlen(audio->valuestring));
            }
            cJSON *status = cJSON_GetObjectItemCaseSensitive(d, "status");
            if (cJSON_IsNumber(status) && status->valueint == 2) {
                ctx->done = 1;
            }
        }
        cJSON_Delete(root);
        break;
    }
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
    case WEBSOCKET_EVENT_ERROR:
        ctx->done = 1;
        break;
    default:
        break;
    }
}

/* Speak text via iFlytek TTS (16 kHz raw PCM) through the speaker. */
int app_claw_voice_speak(const char *text)
{
    if (!text || !text[0]) {
        printf("speak: empty text\n");
        return -1;
    }
    time_t now = time(NULL);
    struct tm tm_chk;
    gmtime_r(&now, &tm_chk);
    if (tm_chk.tm_year + 1900 < 2024) {
        printf("speak: system time not synchronized\n");
        return -1;
    }

    audio_mixer_handle_t mixer = NULL;
    if (audio_hub_get_mixer(&mixer) != ESP_OK || !mixer) {
        printf("speak: audio mixer unavailable\n");
        return -1;
    }
    audio_mixer_track_handle_t track = NULL;
    if (audio_mixer_open_track(mixer, AUDIO_MIXER_TRACK_APP, "console/tts", &track) != ESP_OK) {
        printf("speak: open mixer track failed\n");
        return -1;
    }

    size_t text_len = strlen(text);
    size_t tb64_cap = (text_len * 4 / 3) + 16;
    char *url = malloc(1600);
    char *req = malloc(tb64_cap + 512);
    char *tb64 = malloc(tb64_cap);
    tts_ctx_t ctx = { .events = xEventGroupCreate(), .track = track };
    esp_websocket_client_handle_t client = NULL;
    esp_err_t result = ESP_OK;

    if (!url || !req || !tb64 || !ctx.events) {
        printf("speak: out of memory\n");
        result = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    if (!sign_url(url, 1600, TTS_HOST, TTS_PATH)) {
        printf("speak: sign failed\n");
        result = ESP_FAIL;
        goto cleanup;
    }
    {
        size_t tlen = 0;
        if (mbedtls_base64_encode((unsigned char *)tb64, tb64_cap, &tlen,
                                  (const unsigned char *)text, text_len) != 0) {
            printf("speak: encode failed\n");
            result = ESP_FAIL;
            goto cleanup;
        }
        tb64[tlen] = '\0';
    }

    esp_websocket_client_config_t ws_cfg = {
        .uri = url,
        .buffer_size = 8192,
        .network_timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    client = esp_websocket_client_init(&ws_cfg);
    if (!client) {
        printf("speak: ws init failed\n");
        result = ESP_FAIL;
        goto cleanup;
    }
    esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, tts_event_handler, &ctx);
    if (esp_websocket_client_start(client) != ESP_OK) {
        printf("speak: ws start failed\n");
        result = ESP_FAIL;
        goto cleanup;
    }
    EventBits_t bits = xEventGroupWaitBits(ctx.events, WS_CONNECTED_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(20000));
    if (!(bits & WS_CONNECTED_BIT)) {
        printf("speak: ws connect timeout\n");
        result = ESP_FAIL;
        goto cleanup;
    }

    snprintf(req, tb64_cap + 512,
             "{\"common\":{\"app_id\":\"%s\"},"
             "\"business\":{\"aue\":\"raw\",\"auf\":\"audio/L16;rate=16000\","
             "\"vcn\":\"xiaoyan\",\"tte\":\"UTF8\",\"speed\":50,\"volume\":30,\"pitch\":50},"
             "\"data\":{\"status\":2,\"text\":\"%s\"}}",
             CLAW_ASR_APPID, tb64);
    esp_websocket_client_send_text(client, req, strlen(req), pdMS_TO_TICKS(8000));

    for (int i = 0; i < 600 && !ctx.done; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

cleanup:
    if (client) {
        esp_websocket_client_destroy(client);
    }
    mixer_drain(track);
    audio_mixer_close_track(track);
    if (ctx.events) {
        vEventGroupDelete(ctx.events);
    }
    free(ctx.msg);
    free(url);
    free(req);
    free(tb64);
    if (result == ESP_OK) {
        printf("speak: done (code=%d)\n", ctx.code);
    }
    return (result == ESP_OK && ctx.code == 0) ? 0 : -1;
}

/* Play a 16 kHz / mono / 16-bit WAV file through the speaker. */
int app_claw_voice_play_wav(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("play: cannot open %s\n", path);
        return -1;
    }
    uint8_t hdr[44];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        printf("play: %s is not a WAV file\n", path);
        fclose(f);
        return -1;
    }
    uint16_t channels = (uint16_t)(hdr[22] | (hdr[23] << 8));
    uint32_t rate = (uint32_t)hdr[24] | ((uint32_t)hdr[25] << 8) |
                    ((uint32_t)hdr[26] << 16) | ((uint32_t)hdr[27] << 24);
    uint16_t bits = (uint16_t)(hdr[34] | (hdr[35] << 8));
    uint32_t data_len = (uint32_t)hdr[40] | ((uint32_t)hdr[41] << 8) |
                        ((uint32_t)hdr[42] << 16) | ((uint32_t)hdr[43] << 24);
    if (channels != 1 || rate != 16000 || bits != 16) {
        printf("play: unsupported WAV (%u Hz, %u ch, %u bit); need 16000/1/16\n",
               (unsigned)rate, (unsigned)channels, (unsigned)bits);
        fclose(f);
        return -1;
    }

    audio_mixer_handle_t mixer = NULL;
    if (audio_hub_get_mixer(&mixer) != ESP_OK || !mixer) {
        printf("play: audio mixer unavailable\n");
        fclose(f);
        return -1;
    }
    audio_mixer_track_handle_t track = NULL;
    if (audio_mixer_open_track(mixer, AUDIO_MIXER_TRACK_APP, "console/play", &track) != ESP_OK) {
        printf("play: open mixer track failed\n");
        fclose(f);
        return -1;
    }

    uint8_t buf[PLAY_CHUNK_BYTES];
    uint32_t written = 0;
    while (written < data_len) {
        size_t want = data_len - written;
        if (want > sizeof(buf)) {
            want = sizeof(buf);
        }
        size_t got = fread(buf, 1, want, f);
        if (got == 0) {
            break;
        }
        audio_mixer_track_write(track, buf, got);
        written += (uint32_t)got;
        vTaskDelay(pdMS_TO_TICKS(20));   /* 20 ms of audio per chunk */
    }
    fclose(f);

    mixer_drain(track);
    audio_mixer_track_status_t st = {0};
    if (audio_mixer_track_get_status(track, &st) == ESP_OK) {
        printf("play: consumed_frames=%u missing_frames=%u queued=%u\n",
               (unsigned)st.consumed_frames, (unsigned)st.missing_frames,
               (unsigned)st.queued_bytes);
    }
    audio_mixer_close_track(track);
    printf("play: %s done, %u bytes\n", path, (unsigned)written);
    return 0;
}
