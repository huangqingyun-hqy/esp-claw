/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "app_claw_cli.h"
#include "app_claw.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "linenoise/linenoise.h"
#include "esp_idf_version.h"
#include "audio_capture.h"
#include "audio_hub.h"

int app_claw_voice_asr(int seconds);
int app_claw_voice_speak(const char *text);
int app_claw_voice_play_wav(const char *path);
void app_voice_loop_set(bool enabled);
void app_voice_set_volume(int percent);
bool app_voice_loop_enabled(void);

#if CONFIG_APP_CLAW_CAP_LUA
#include "cmd_cap_lua.h"
#endif
#if CONFIG_APP_CLAW_CAP_ROUTER_MGR
#include "cmd_cap_router_mgr.h"
#endif
#if CONFIG_APP_CLAW_CAP_SCHEDULER
#include "cmd_cap_scheduler.h"
#endif
#if CONFIG_APP_CLAW_CAP_SKILL_MGR
#include "cmd_cap_skill.h"
#endif
#include "claw_cap.h"
#include "claw_agent_mgr.h"
#include "claw_core.h"
#include "claw_hw_registry.h"
#include "cJSON.h"
#include "esp_console.h"
#include "esp_log.h"

static const char *TAG = "app_claw_cli";
static const size_t CAP_OUTPUT_BUF_SIZE = 8192;

static claw_hw_registry_handle_t s_hw_registry;
static uint32_t s_next_request_id = 1;
static char s_current_session_id[64] = "default";

static ssize_t app_claw_cli_read_blocking(int fd, void *buffer, size_t size)
{
    for (;;) {
        ssize_t ret = read(fd, buffer, size);
        if (ret >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            return ret;
        }
        vTaskDelay(1);
    }
}

static char *join_args_from(int argc, char **argv, int start_index)
{
    char *prompt = NULL;
    size_t prompt_len = 0;
    int i;

    if (argc <= start_index) {
        return NULL;
    }

    for (i = start_index; i < argc; i++) {
        prompt_len += strlen(argv[i]) + 1;
    }

    prompt = calloc(1, prompt_len + 1);
    if (!prompt) {
        return NULL;
    }

    for (i = start_index; i < argc; i++) {
        if (i > start_index) {
            strcat(prompt, " ");
        }
        strcat(prompt, argv[i]);
    }

    return prompt;
}

static int submit_and_print(const char *prompt, const char *session_id)
{
    claw_core_response_t response = {0};
    uint32_t request_id = 0;
    esp_err_t err;

    if (session_id && session_id[0]) {
        printf("Submitting request %" PRIu32 " [session=%s]...\n",
               s_next_request_id,
               session_id);
    } else {
        printf("Submitting request %" PRIu32 " [single-turn]...\n", s_next_request_id);
    }

    if (!app_claw_get_core()) {
        printf("claw_core is not ready\n");
        return 1;
    }

    err = claw_agent_mgr_start_root_run_text(
        prompt, session_id, CLAW_CORE_REQUEST_FLAG_PUBLISH_STAGE_MESSAGE,
        5000, &request_id);
    if (err != ESP_OK) {
        printf("submit failed: %s\n", esp_err_to_name(err));
        return 1;
    }
    s_next_request_id = request_id + 1;

    err = claw_agent_mgr_receive_root_for(request_id, &response, 130000);
    if (err != ESP_OK) {
        printf("receive failed: %s\n", esp_err_to_name(err));
        return 1;
    }

    if (response.status == CLAW_CORE_RESPONSE_STATUS_OK && response.text) {
        printf("\nassistant> %s\n\n", response.text);
    } else {
        printf("\nerror> %s\n\n",
               response.error_message ? response.error_message : "unknown error");
    }

    claw_core_response_free(&response);
    return 0;
}

static int cmd_ask(int argc, char **argv)
{
    char *prompt = NULL;
    const char *session_id = s_current_session_id;
    int prompt_index = 1;
    int rc;

    if (argc > 1 && strcmp(argv[1], "--once") == 0) {
        session_id = NULL;
        prompt_index++;
    }
    if (argc <= prompt_index) {
        printf("Usage: ask [--once] <prompt>\n");
        return 1;
    }

    prompt = join_args_from(argc, argv, prompt_index);
    if (!prompt) {
        printf("Out of memory\n");
        return 1;
    }

    rc = submit_and_print(prompt, session_id);
    free(prompt);
    return rc;
}

static int cmd_session(int argc, char **argv)
{
    if (argc == 1) {
        printf("Current session: %s\n", s_current_session_id);
        return 0;
    }

    if (argc != 2) {
        printf("Usage: session [id]\n");
        return 1;
    }

    if (argv[1][0] == '\0') {
        printf("session id cannot be empty\n");
        return 1;
    }

    strlcpy(s_current_session_id, argv[1], sizeof(s_current_session_id));
    printf("Switched session to: %s\n", s_current_session_id);
    return 0;
}

static int cmd_cap_list(int argc, char **argv)
{
    claw_cap_list_t list;
    size_t i;

    (void)argc;
    (void)argv;

    list = claw_cap_list();
    if (list.count == 0) {
        printf("No capabilities registered\n");
        return 0;
    }

    for (i = 0; i < list.count; i++) {
        const claw_cap_descriptor_t *item = &list.items[i];

        printf("%s [%s] %s\n",
               item->name,
               item->family ? item->family : "cap",
               item->description ? item->description : "");
    }

    return 0;
}

static int cmd_cap_call(int argc, char **argv)
{
    char *output = NULL;
    esp_err_t err;
    claw_cap_call_context_t ctx = {
        .caller = CLAW_CAP_CALLER_CONSOLE,
        .session_id = s_current_session_id,
        .core = app_claw_get_core(),
    };

    if (argc < 3) {
        printf("Usage: cap_call <name> <json>\n");
        return 1;
    }

    {
        cJSON *json = cJSON_Parse(argv[2]);

        if (!json) {
            printf("invalid json\n");
            return 1;
        }
        cJSON_Delete(json);
    }

    output = calloc(1, CAP_OUTPUT_BUF_SIZE);
    if (!output) {
        printf("Out of memory\n");
        return 1;
    }

    err = claw_cap_call(argv[1], argv[2], &ctx, output, CAP_OUTPUT_BUF_SIZE);
    if (err == ESP_OK) {
        printf("%s\n", output);
    } else {
        printf("%s\n", output[0] ? output : esp_err_to_name(err));
    }

    free(output);
    return err == ESP_OK ? 0 : 1;
}

static int cmd_cap_groups(int argc, char **argv)
{
    claw_cap_group_list_t list;
    size_t i;

    (void)argc;
    (void)argv;

    list = claw_cap_list_groups();
    if (list.count == 0) {
        printf("No cap groups loaded\n");
        return 0;
    }

    for (i = 0; i < list.count; i++) {
        const claw_cap_group_info_t *item = &list.items[i];

        printf("%s state=%s descriptors=%u plugin=%s version=%s\n",
               item->group_id ? item->group_id : "(null)",
               claw_cap_state_to_string(item->state),
               (unsigned)item->descriptor_count,
               item->plugin_name ? item->plugin_name : "-",
               item->version ? item->version : "-");
    }

    return 0;
}

static int cmd_cap(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: cap <list|call|groups> ...\n");
        return 1;
    }

    if (strcmp(argv[1], "list") == 0) {
        return cmd_cap_list(argc - 1, &argv[1]);
    }
    if (strcmp(argv[1], "call") == 0) {
        return cmd_cap_call(argc - 1, &argv[1]);
    }
    if (strcmp(argv[1], "groups") == 0) {
        return cmd_cap_groups(argc - 1, &argv[1]);
    }
    printf("Unknown cap subcommand: %s\n", argv[1]);
    printf("Usage: cap <list|call|groups> ...\n");
    return 1;
}

#if CONFIG_APP_CLAW_CAP_FILES
static int cmd_ls(int argc, char **argv)
{
    claw_cap_call_context_t ctx = {
        .caller = CLAW_CAP_CALLER_CONSOLE,
        .session_id = s_current_session_id,
        .core = app_claw_get_core(),
    };
    cJSON *input = NULL;
    char *input_json = NULL;
    char *output = NULL;
    esp_err_t err;

    if (argc > 2) {
        printf("Usage: ls [keyword]\n");
        return 1;
    }

    input = cJSON_CreateObject();
    if (!input || (argc == 2 && !cJSON_AddStringToObject(input, "keyword", argv[1]))) {
        cJSON_Delete(input);
        printf("Out of memory\n");
        return 1;
    }
    input_json = cJSON_PrintUnformatted(input);
    cJSON_Delete(input);
    output = calloc(1, CAP_OUTPUT_BUF_SIZE);
    if (!input_json || !output) {
        free(input_json);
        free(output);
        printf("Out of memory\n");
        return 1;
    }

    err = claw_cap_call("list_dir", input_json, &ctx, output, CAP_OUTPUT_BUF_SIZE);
    printf("%s\n", output[0] ? output : esp_err_to_name(err));
    free(input_json);
    free(output);
    return err == ESP_OK ? 0 : 1;
}
#endif

/* Copy registry state before printing, without holding its lock. */
static int cmd_hwmap(int argc, char **argv)
{
    const char *resource = NULL;
    if (argc != 1) {
        if (argc != 3 || strcmp(argv[1], "query") != 0) {
            printf("Usage: hwmap [query <resource>]\n");
            return 1;
        }
        resource = argv[2];
    }
    size_t count = 0;
    size_t capacity = 0;
    claw_hw_entry_t *entries = NULL;
    esp_err_t err = ESP_OK;
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        err = claw_hw_registry_query(s_hw_registry, resource, entries, capacity, &count);
        if (err != ESP_ERR_INVALID_SIZE) break;
        free(entries);
        entries = calloc(count, sizeof(*entries));
        if (!entries) {
            err = ESP_ERR_NO_MEM;
            break;
        }
        capacity = count;
    }
    if (err == ESP_OK) {
        printf("%-28s %-10s %-9s %-10s %s\n", "RESOURCE", "SHARING", "USE_COUNT", "CLAIM_ID", "USED_BY");
        for (size_t i = 0; i < count; i++) {
            const claw_hw_entry_t *entry = &entries[i];
            printf("%-28s %-10s %-9u %-10" PRIu64 " %s\n",
                   entry->resource, entry->policy == CLAW_HW_SHARED ? "SHARED" : "EXCLUSIVE",
                   (unsigned)entry->users, entry->claim_id, entry->owner[0] ? entry->owner : "(free)");
        }
        printf("(%u rows)\n", (unsigned)count);
    } else {
        printf("hwmap: %s\n", esp_err_to_name(err));
    }
    free(entries);
    return err == ESP_OK ? 0 : 1;
}

/* The capture hub delivers fixed 20 ms frames (320 samples @16 kHz mono). */
#define CLI_MIC_RATE_HZ    16000
#define CLI_MIC_FRAME     (CLI_MIC_RATE_HZ / 50)   /* 20 ms */
#define CLI_MIC_FRAMES_PER_SEC 50

/* Quick microphone health check: subscribe to the audio hub capture stream
 * and print RMS/peak per 100 ms block. Usage: mic [seconds] (default 3). */
static int cmd_mic(int argc, char **argv)
{
    int seconds = 3;
    if (argc >= 2) {
        seconds = atoi(argv[1]);
        if (seconds < 1) seconds = 1;
        if (seconds > 60) seconds = 60;
    }

    audio_capture_handle_t capture = NULL;
    esp_err_t err = audio_hub_get_capture(&capture);
    if (err != ESP_OK || capture == NULL) {
        printf("mic: capture unavailable (%s)\n", esp_err_to_name(err));
        return 1;
    }

    audio_capture_sub_format_t fmt = {
        .sample_rate = CLI_MIC_RATE_HZ,
        .channels = 1,
        .bits = 16,
    };
    audio_capture_sub_handle_t sub = NULL;
    err = audio_capture_open_subscriber(capture, AUDIO_CAPTURE_SUB_APP, &fmt, "console/mic", &sub);
    if (err != ESP_OK || sub == NULL) {
        printf("mic: open subscriber failed (%s)\n", esp_err_to_name(err));
        return 1;
    }

    static int16_t frame[CLI_MIC_FRAME];
    int blocks = seconds * 10;                     /* 100 ms per printed block */
    uint64_t flowed = 0;
    for (int b = 0; b < blocks; b++) {
        int64_t sum_sq = 0;
        int32_t peak = 0;
        size_t samples = 0;
        for (int half = 0; half < 5; half++) {     /* 5 x 20 ms = 100 ms */
            size_t got = audio_capture_sub_read(sub, frame, sizeof(frame), 2000);
            if (got < sizeof(int16_t)) {
                continue;
            }
            size_t n = got / sizeof(int16_t);
            for (size_t i = 0; i < n; i++) {
                int32_t s = frame[i];
                sum_sq += (int64_t)s * s;
                if (s < 0) s = -s;
                if (s > peak) peak = s;
            }
            samples += n;
            flowed += got;
        }
        if (samples == 0) {
            printf("mic %d: no data\n", b);
            continue;
        }
        int32_t rms = (int32_t)sqrt((double)sum_sq / (double)samples);
        printf("mic %d: rms=%" PRId32 " peak=%" PRId32 " samples=%u\n", b, rms, peak, (unsigned)samples);
    }
    audio_capture_close_subscriber(sub);
    printf("mic: done, %u bytes captured (%d.%01d s)\n", (unsigned)flowed, seconds, 0);
    return 0;
}

/* ---- WAV recording (16 kHz mono 16-bit PCM) ---------------------------- */

static void wav_put_u32(FILE *f, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    fwrite(b, 1, 4, f);
}

static void wav_put_u16(FILE *f, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    fwrite(b, 1, 2, f);
}

static void wav_write_header(FILE *f, uint32_t data_bytes)
{
    const uint32_t rate = CLI_MIC_RATE_HZ;
    const uint16_t channels = 1;
    const uint16_t bits = 16;
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f);
    wav_put_u32(f, 36 + data_bytes);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    wav_put_u32(f, 16);
    wav_put_u16(f, 1);                      /* PCM */
    wav_put_u16(f, channels);
    wav_put_u32(f, rate);
    wav_put_u32(f, rate * channels * (bits / 8));
    wav_put_u16(f, channels * (bits / 8));
    wav_put_u16(f, bits);
    fwrite("data", 1, 4, f);
    wav_put_u32(f, data_bytes);
}

/* Record microphone audio to a WAV file. Usage: rec [seconds] [path]
 * Defaults: 5 seconds, /fatfs/record.wav. */
static int cmd_rec(int argc, char **argv)
{
    int seconds = 5;
    const char *path = "/fatfs/record.wav";
    if (argc >= 2) {
        seconds = atoi(argv[1]);
        if (seconds < 1) seconds = 1;
        if (seconds > 120) seconds = 120;
    }
    if (argc >= 3 && argv[2][0]) {
        path = argv[2];
    }

    audio_capture_handle_t capture = NULL;
    esp_err_t err = audio_hub_get_capture(&capture);
    if (err != ESP_OK || capture == NULL) {
        printf("rec: capture unavailable (%s)\n", esp_err_to_name(err));
        return 1;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("rec: cannot open %s (%s)\n", path, strerror(errno));
        return 1;
    }
    wav_write_header(f, 0);  /* patched below with the real size */

    audio_capture_sub_format_t fmt = {
        .sample_rate = CLI_MIC_RATE_HZ,
        .channels = 1,
        .bits = 16,
    };
    audio_capture_sub_handle_t sub = NULL;
    err = audio_capture_open_subscriber(capture, AUDIO_CAPTURE_SUB_APP, &fmt, "console/rec", &sub);
    if (err != ESP_OK || sub == NULL) {
        printf("rec: open subscriber failed (%s)\n", esp_err_to_name(err));
        fclose(f);
        remove(path);
        return 1;
    }

    static int16_t frame[CLI_MIC_FRAME];
    int frames = seconds * CLI_MIC_FRAMES_PER_SEC;
    uint32_t data_bytes = 0;
    for (int i = 0; i < frames; i++) {
        size_t got = audio_capture_sub_read(sub, frame, sizeof(frame), 2000);
        if (got < sizeof(int16_t)) {
            continue;
        }
        if (fwrite(frame, 1, got, f) != got) {
            printf("rec: write failed (%s)\n", strerror(errno));
            break;
        }
        data_bytes += (uint32_t)got;
    }
    audio_capture_close_subscriber(sub);
    wav_write_header(f, data_bytes);
    fclose(f);
    printf("rec: %s, %u bytes PCM (%.1f s)\n", path, (unsigned)data_bytes,
           (double)data_bytes / (CLI_MIC_RATE_HZ * 2.0));
    return 0;
}

static int cmd_asr(int argc, char **argv)
{
    int seconds = 5;
    if (argc >= 2) {
        seconds = atoi(argv[1]);
    }
    printf("asr: listening %d s, please speak...\n", seconds);
    app_claw_voice_asr(seconds);
    return 0;
}

static int cmd_speak(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: speak <text>\n");
        return 1;
    }
    char text[256] = {0};
    for (int i = 1; i < argc; i++) {
        if (i > 1) strncat(text, " ", sizeof(text) - strlen(text) - 1);
        strncat(text, argv[i], sizeof(text) - strlen(text) - 1);
    }
    printf("speak: %s\n", text);
    app_claw_voice_speak(text);
    return 0;
}

static int cmd_play(int argc, char **argv)
{
    const char *path = argc >= 2 ? argv[1] : "/fatfs/record.wav";
    app_claw_voice_play_wav(path);
    return 0;
}

static int cmd_va(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: va <on|off>\n");
        return 1;
    }
    if (strcmp(argv[1], "on") == 0) {
        app_voice_loop_set(true);
    } else if (strcmp(argv[1], "off") == 0) {
        app_voice_loop_set(false);
    } else {
        printf("Usage: va <on|off>\n");
        return 1;
    }
    return 0;
}

static int cmd_vol(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: vol <0-100>\n");
        return 1;
    }
    app_voice_set_volume(atoi(argv[1]));
    return 0;
}

static void register_cap_cli_commands(void)
{
#if CONFIG_APP_CLAW_CAP_LUA
    register_cap_lua();
#endif
#if CONFIG_APP_CLAW_CAP_ROUTER_MGR
    register_cap_router_mgr();
#endif
#if CONFIG_APP_CLAW_CAP_SCHEDULER
    register_cap_scheduler();
#endif
#if CONFIG_APP_CLAW_CAP_SKILL_MGR
    register_cap_skill();
#endif
}

esp_err_t app_claw_cli_start(claw_hw_registry_handle_t registry)
{
    if (!registry) return ESP_ERR_INVALID_ARG;
    s_hw_registry = registry;
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();

    ESP_LOGI(TAG, "Starting console REPL");

    repl_config.prompt = "app> ";
    repl_config.task_stack_size = 10240;
    repl_config.max_cmdline_length = 512;

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 2, 0)
    ESP_ERROR_CHECK(esp_console_new_repl_stdio(&repl_config, &repl));
#elif CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM
    esp_console_dev_uart_config_t hw_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&hw_config, &repl_config, &repl));
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_console_dev_usb_serial_jtag_config_t hw_config = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&hw_config, &repl_config, &repl));
#elif CONFIG_ESP_CONSOLE_USB_CDC
    esp_console_dev_usb_cdc_config_t hw_config = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_cdc(&hw_config, &repl_config, &repl));
#else
    ESP_LOGE(TAG, "No supported console backend is enabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
    linenoiseSetReadFunction(app_claw_cli_read_blocking);

    register_cap_cli_commands();

    {
        esp_console_cmd_t ask_cmd = {
            .command = "ask",
            .help = "Submit a prompt using the current session, or use --once for a single turn",
            .func = cmd_ask,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&ask_cmd));
    }

    {
        esp_console_cmd_t session_cmd = {
            .command = "session",
            .help = "Show or switch the current session: session [id]",
            .func = cmd_session,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&session_cmd));
    }

    {
        esp_console_cmd_t cap_cmd = {
            .command = "cap",
            .help = "Capability operations: cap <list|call|groups> ...",
            .func = cmd_cap,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&cap_cmd));
    }

#if CONFIG_APP_CLAW_CAP_FILES
    {
        esp_console_cmd_t ls_cmd = {
            .command = "ls",
            .help = "List files under DATA and SYSTEM roots, optionally filtered by keyword",
            .func = cmd_ls,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&ls_cmd));
    }
#endif

    {
        esp_console_cmd_t hwmap_cmd = {
            .command = "hwmap",
            .help = "Dump the hardware lease registry: hwmap [query <resource>]",
            .func = cmd_hwmap,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&hwmap_cmd));
    }

    {
        esp_console_cmd_t mic_cmd = {
            .command = "mic",
            .help = "Capture microphone audio and print RMS/peak: mic [seconds 1..60]",
            .func = cmd_mic,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&mic_cmd));
    }

    {
        esp_console_cmd_t rec_cmd = {
            .command = "rec",
            .help = "Record microphone audio to a WAV file: rec [seconds] [path] (default 5 s, /fatfs/record.wav)",
            .func = cmd_rec,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&rec_cmd));
    }

    {
        esp_console_cmd_t speak_cmd = {
            .command = "speak",
            .help = "Speak text through the speaker via iFlytek TTS: speak <text>",
            .func = cmd_speak,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&speak_cmd));
    }

    {
        esp_console_cmd_t vol_cmd = {
            .command = "vol",
            .help = "Set speaker output volume: vol <0-100>",
            .func = cmd_vol,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&vol_cmd));
    }

    {
        esp_console_cmd_t va_cmd = {
            .command = "va",
            .help = "Hands-free voice conversation loop: va <on|off>",
            .func = cmd_va,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&va_cmd));
    }

    {
        esp_console_cmd_t play_cmd = {
            .command = "play",
            .help = "Play a 16 kHz mono 16-bit WAV: play [path]",
            .func = cmd_play,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&play_cmd));
    }

    {
        esp_console_cmd_t asr_cmd = {
            .command = "asr",
            .help = "Stream microphone audio to iFlytek ASR and print text: asr [seconds 1..30]",
            .func = cmd_asr,
        };
        ESP_ERROR_CHECK(esp_console_cmd_register(&asr_cmd));
    }

    printf("Type 'help' to list commands, or 'ls [keyword]' to list files\n");
    return esp_console_start_repl(repl);
}
