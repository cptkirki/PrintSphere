#pragma once
// Private implementation included by the BSP and its DMA lifetime regression.
// The including translation unit supplies the BSP context and panel IO APIs.

extern void printsphere_dma_frame_done(void);

static bool bsp_rotation_panel_ensure_buffer(bsp_rotation_panel_t *ctx, size_t pixels)
{
    if (ctx->rotation_buffer_pixels >= pixels && ctx->rotation_buffer != NULL)
    {
        return true;
    }

    free(ctx->rotation_buffer);
    ctx->rotation_buffer = heap_caps_malloc(pixels * sizeof(uint16_t),
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    ctx->rotation_buffer_pixels = ctx->rotation_buffer ? pixels : 0;
    return ctx->rotation_buffer != NULL;
}

static inline void bsp_dma_copy_rgb565(uint16_t *dst, const uint16_t *src, size_t pixels, bool te_sync)
{
#if defined(PRINTSPHERE_AMOLED_STAGE_RGB565_SWAP)
    if (te_sync)
    {
        // The paired TE bridge leaves RGB565 in native byte order. Swap while
        // staging to avoid rewriting the whole PSRAM framebuffer before TE.
        const uint8_t *in = (const uint8_t *)src;
        uint8_t *out = (uint8_t *)dst;
        if ((((uintptr_t)in | (uintptr_t)out) & 3U) == 0)
        {
            // Aligned word transfers without aliasing the uint16_t pixels.
            in = (const uint8_t *)__builtin_assume_aligned(in, 4);
            out = (uint8_t *)__builtin_assume_aligned(out, 4);
            while (pixels >= 2)
            {
                uint32_t pair;
                memcpy(&pair, in, sizeof(pair));
                pair = ((pair & 0x00ff00ffU) << 8) | ((pair & 0xff00ff00U) >> 8);
                memcpy(out, &pair, sizeof(pair));
                in += sizeof(pair);
                out += sizeof(pair);
                pixels -= 2;
            }
        }
        // Odd final pixel or a rectangle starting between word boundaries.
        while (pixels > 0)
        {
            out[0] = in[1];
            out[1] = in[0];
            in += 2;
            out += 2;
            --pixels;
        }
        return;
    }
#else
    (void)te_sync;
#endif
    memcpy(dst, src, pixels * sizeof(uint16_t));
}

static esp_err_t bsp_rotation_panel_draw_staged(bsp_rotation_panel_t *ctx, int x_start, int y_start,
                                                int x_end, int y_end, const uint16_t *src)
{
    const int width = x_end - x_start;
    const int height = y_end - y_start;
    if (width <= 0 || height <= 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    // IDF's no-command/no-parameter transaction drains queued SPI color DMA.
    // It does not send a panel command. Drain before reallocating or changing
    // ping-pong geometry, even if an earlier adapter notification was premature.
    esp_err_t drain_err = esp_lcd_panel_io_tx_param(io_handle, -1, NULL, 0);
    if (drain_err != ESP_OK) return drain_err;

    const size_t pixels = (size_t)width * height;
    // Use the chunked DMA staging path whenever:
    //   * TE-sync mode is active (need ping-pong slots to overlap CPU/DMA), OR
    //   * The source bitmap lives in PSRAM (cannot be DMA'd directly, and a
    //     full-frame rotated buffer is far too large for internal heap).
    const bool src_in_psram = src != NULL && esp_ptr_external_ram(src);
    const bool use_chunked =
        (ctx->te_sync_mode || src_in_psram) && height > BSP_LCD_DMA_STAGING_ROWS;
    if (use_chunked)
    {
        const int max_rows = BSP_LCD_DMA_STAGING_ROWS;
        const size_t max_pixels = (size_t)width * max_rows;
        if (!bsp_rotation_panel_ensure_buffer(ctx, max_pixels * 2))
        {
            ESP_LOGE(TAG, "Unable to allocate %" PRIu32 " px DMA staging buffer",
                     (uint32_t)(max_pixels * 2));
            return ESP_ERR_NO_MEM;
        }

        for (int y = 0; y < height;)
        {
            const int rows = (height - y) > max_rows ? max_rows : (height - y);
            const size_t chunk_pixels = (size_t)width * rows;
            uint16_t *staging = ctx->rotation_buffer + ((size_t)ctx->staging_slot * max_pixels);
            ctx->staging_slot ^= 1;
            bsp_dma_copy_rgb565(staging, src + ((size_t)y * width), chunk_pixels, ctx->te_sync_mode);
            esp_err_t err = esp_lcd_panel_draw_bitmap(ctx->target,
                                                      x_start,
                                                      y_start + y,
                                                      x_end,
                                                      y_start + y + rows,
                                                      staging);
            if (err != ESP_OK)
            {
                return err;
            }
            y += rows;
        }

        // Every staged draw emits a callback. The adapter's first callback is
        // not proof that the final chunk has completed. Keep all staging memory
        // alive until the SPI driver has returned the final queued transaction.
        drain_err = esp_lcd_panel_io_tx_param(io_handle, -1, NULL, 0);
        if (drain_err == ESP_OK && ctx->te_sync_mode && width == BSP_LCD_H_RES && height == BSP_LCD_V_RES) {
            printsphere_dma_frame_done();
        }
        return drain_err;
    }

    if (!bsp_rotation_panel_ensure_buffer(ctx, pixels))
    {
        ESP_LOGE(TAG, "Unable to allocate %" PRIu32 " px DMA staging buffer",
                 (uint32_t)pixels);
        return ESP_ERR_NO_MEM;
    }

    bsp_dma_copy_rgb565(ctx->rotation_buffer, src, pixels, ctx->te_sync_mode);
    esp_err_t err = esp_lcd_panel_draw_bitmap(ctx->target, x_start, y_start, x_end, y_end,
                                              ctx->rotation_buffer);
    if (err != ESP_OK) return err;
    return esp_lcd_panel_io_tx_param(io_handle, -1, NULL, 0);
}
