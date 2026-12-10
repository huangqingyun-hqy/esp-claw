# Local patch: esp_board_manager full-duplex DAC handle

`managed_components/espressif__esp_board_manager/` is git-ignored (downloaded by
the component manager), so this patch lives here as documentation and must be
re-applied after a fresh dependency resolve.

## Why

gamebox_s3 models the ES8311 as one shared duplex I2S bus (`i2s_audio`,
`format: std-in`, pins `din` + `dout`) referenced by two logical devices
(`audio_adc`, `audio_dac`). `periph_i2s_init()` returns only the channel that
matches the peripheral's declared direction (RX here), so the DAC path in
`dev_audio_codec.c` received an RX channel and playback failed with
`i2s_channel_write: this channel is not tx channel`.

## Patch

File: `devices/dev_audio_codec/dev_audio_codec.c`, inside
`dev_audio_codec_init()` in the `codec_cfg->dac_enabled` branch, right after
`i2s_periph_ref_count++;`:

```c
            i2s_periph_ref_count++;
            /* A shared duplex bus may be declared in RX direction; map the
             * returned handle to its paired TX channel so playback works. */
            if (i2s_cfg.tx_handle != NULL) {
                i2s_chan_info_t tx_info = {0};
                i2s_channel_get_info(i2s_cfg.tx_handle, &tx_info);
                if (tx_info.dir != I2S_DIR_TX && tx_info.pair_chan != NULL) {
                    i2s_cfg.tx_handle = tx_info.pair_chan;
                }
            }
            ESP_LOGI(TAG, "DAC is ENABLED");
            dev_type |= ESP_CODEC_DEV_TYPE_OUT;
```

(The ADC branch already maps `rx_handle` -> `pair_chan` for its clock helper;
this is the symmetric fix for playback.)

Verified on hardware: ES8311 DAC opens as `I2S_IF: STD: TX`, playback writes
succeed, and the `mic` REPL command captures live audio at the same time.
