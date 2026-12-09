// Stealth - ESP32-S3 Touch AMOLED 1.8
//
// The frame is rasterised in horizontal bands held in internal SRAM rather
// than as one PSRAM framebuffer. Two reasons, both measured on this board:
//
//   * DMA reading a PSRAM framebuffer while the CPU rasterises into the other
//     one saturates the PSRAM bus and the SPI peripheral underruns.
//   * Rasterising into internal SRAM avoids cache misses on every blended
//     pixel, which is most of what this renderer does.
//
// Two band buffers ping-pong: one is being filled while the other is in
// flight, so drawing and transfer overlap without ever sharing a bus.
//
// Band height is a tradeoff: every band costs a synchronous window-set round
// trip to the panel before its pixels can stream, so fewer, larger bands mean
// less protocol overhead and longer uninterrupted DMA runs. Measured on this
// board, going from 14 bands to 4 was worth 34.5 -> 50 FPS - more than every
// CPU-side optimisation combined. 112 rows is 82KB per buffer, 161KB for the
// pair, which internal RAM has room for.
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "audio.h"
#include "board.h"
#include "button.h"
#include "game.h"
#include "scores.h"
#include "gfx.h"
#include "imu.h"
#include "touch.h"

static const char *TAG = "stealth";

_Static_assert(LCD_V_RES % LCD_BAND_H == 0, "band height must divide the panel height");

static uint32_t fnv_u32(uint32_t h, uint32_t v)
{
    return (h ^ v) * 16777619u;
}

static uint16_t         *s_band[2];
static SemaphoreHandle_t s_flush_done;

static bool IRAM_ATTR on_trans_done(esp_lcd_panel_io_handle_t io,
                                    esp_lcd_panel_io_event_data_t *ev,
                                    void *ctx)
{
    (void)io; (void)ev; (void)ctx;
    BaseType_t hp_task_woken = pdFALSE;
    xSemaphoreGiveFromISR(s_flush_done, &hp_task_woken);
    return hp_task_woken == pdTRUE;
}

static esp_err_t alloc_bands(void)
{
    for (int i = 0; i < 2; i++) {
        s_band[i] = heap_caps_aligned_alloc(64, LCD_BAND_BYTES,
                                            MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (!s_band[i]) {
            ESP_LOGE(TAG, "band buffer %d alloc failed (%u bytes)", i, (unsigned)LCD_BAND_BYTES);
            return ESP_ERR_NO_MEM;
        }
        memset(s_band[i], 0, LCD_BAND_BYTES);
    }
    ESP_LOGI(TAG, "band buffers: 2 x %u bytes internal DMA (%d bands of %d rows)",
             (unsigned)LCD_BAND_BYTES, LCD_BAND_COUNT, LCD_BAND_H);
    return ESP_OK;
}

void app_main(void)
{
    ESP_LOGI(TAG, "Stealth booting");
    ESP_ERROR_CHECK(board_init());
    ESP_LOGI(TAG, "panel up on %s", board_rev_name(board_rev()));

    if (touch_init() != ESP_OK) {
        ESP_LOGW(TAG, "continuing without touch input");
    }
    if (imu_init() != ESP_OK) {
        ESP_LOGW(TAG, "continuing without tilt input - the player cannot move");
    }
    if (audio_init() != ESP_OK) {
        ESP_LOGW(TAG, "continuing without audio");
    }
    if (button_init() != ESP_OK) {
        ESP_LOGW(TAG, "continuing without the menu button");
    }
    // Fingerprint the stage table so records and progress cannot outlive the
    // maps, bomb counts, or guard patrols they were earned on.
    uint32_t set_id = 2166136261u;
    for (int i = 0; i < level_count(); i++) {
        const level_def_t *L = level_get(i);
        for (int r = 0; r < GRID_H; r++) {
            for (const char *c = L->rows[r]; c && *c; c++) {
                set_id = fnv_u32(set_id, (uint32_t)(unsigned char)*c);
            }
        }
        set_id = fnv_u32(set_id, L->bombs);
        set_id = fnv_u32(set_id, L->guard_count);
        for (int g = 0; g < L->guard_count && g < MAX_GUARDS; g++) {
            const guard_def_t *gd = &L->guards[g];
            set_id = fnv_u32(set_id, gd->wp_count);
            for (int w = 0; w < gd->wp_count && w < MAX_WAYPOINTS; w++) {
                set_id = fnv_u32(set_id, gd->wx[w]);
                set_id = fnv_u32(set_id, gd->wy[w]);
            }
            set_id = fnv_u32(set_id, gd->cycle ? 1u : 0u);
            const float dwell = gd->dwell > 0.0f ? gd->dwell : 0.0f;
            set_id = fnv_u32(set_id, (uint32_t)(dwell * 100.0f + 0.5f));
        }
    }
    if (scores_init(set_id) != ESP_OK) {
        ESP_LOGW(TAG, "continuing without saved records");
    }

    s_flush_done = xSemaphoreCreateBinary();
    configASSERT(s_flush_done);
    xSemaphoreGive(s_flush_done);   // nothing in flight yet

    const esp_lcd_panel_io_callbacks_t cbs = { .on_color_trans_done = on_trans_done };
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(board_panel_io(), &cbs, NULL));

    ESP_ERROR_CHECK(alloc_bands());
    board_set_brightness(0xFF);

    static game_t game;
    game_init(&game);
    hud_reset();

    // Start the initials screen on whoever played last, and resume at the
    // furthest unlocked stage.
    scores_load_initials(game.initials);
    int prog = scores_load_progress();
    if (prog < 0) prog = 0;
    if (level_count() > 0 && prog >= level_count()) prog = level_count() - 1;
    game.start_level = prog;
    ESP_LOGI(TAG, "%d stages, last player \"%s\", resume stage %d",
             level_count(), game.initials, game.start_level + 1);

    touch_state_t touch = {0};
    game_input_t  input = {0};

    int64_t  prev_us     = esp_timer_get_time();
    float    fps         = 0.0f;
    uint32_t frame_us    = 0;
    int      cur         = 0;
    bool     first_frame = true;

    ESP_LOGI(TAG, "entering game loop");

    for (;;) {
        const int64_t now_us = esp_timer_get_time();
        float dt = (float)(now_us - prev_us) / 1000000.0f;
        prev_us = now_us;
        // Skip frame 0 (only measures boot-to-loop overhead) so the FPS EMA
        // does not spike on startup.
        if (first_frame) {
            first_frame = false;
        } else if (dt > 0.001f) {
            const float inst = 1.0f / dt;
            fps = (fps > 0.0f) ? (fps * 0.9f + inst * 0.1f) : inst;
        }
        if (dt < 0.0f) dt = 0.0f;
        if (dt > 0.05f) dt = 0.05f;

        touch_poll(&touch, (uint32_t)(now_us / 1000));
        imu_poll();

        float tilt_x = 0.0f, tilt_y = 0.0f;
        imu_tilt(&tilt_x, &tilt_y);

        const bool menu_btn = button_pressed();
        hud_build_input(&input, &touch, tilt_x, tilt_y, menu_btn, &game, dt);
        if (input.recalibrate) imu_level();
        if (input.initials_done) {
            scores_save_initials(game.initials);
            ESP_LOGI(TAG, "playing as \"%s\"", game.initials);
        }
        if (input.menu_toggle) {
            audio_sfx(SFX_ARM);   // menu open/close blip
            ESP_LOGI(TAG, "menu button -> %s", game.menu_open ? "OPEN" : "CLOSED");
        }
        if (input.menu_tapped) {
            static const char *rows[] = { "RESUME", "RE-LEVEL", "RESTART", "QUIT" };
            ESP_LOGI(TAG, "menu tap at (%d,%d) -> %s",
                     input.menu_tap_x, input.menu_tap_y,
                     (input.menu_row >= 0 && input.menu_row < 4)
                         ? rows[input.menu_row] : "MISS");
        }
        const phase_t phase_before = game.phase;
        game_update(&game, dt, &input);

        // Every screen change is logged. When a control appears to do nothing
        // or to go somewhere unexpected, this line settles it immediately
        // rather than requiring a guess about what the input did.
        if (game.phase != phase_before) {
            static const char *PN[] = { "INITIALS", "TITLE", "BRIEF", "PLAY",
                                        "CAUGHT", "CLEAR", "WIN" };
            ESP_LOGI(TAG, "phase %s -> %s (stage %d)",
                     PN[phase_before], PN[game.phase], game.level_idx + 1);
            if (game.phase == GS_WIN) {
                game.start_level = 0;
                scores_save_progress(0);
            }
        }

        // Drain the simulation's one-shot events into sound.
        if (game.events & EV_BOMB_THROW) audio_sfx(SFX_BOMB_THROW);
        if (game.events & EV_BOMB_BURST) audio_sfx(SFX_BOMB_BURST);
        if (game.events & EV_RESCUE)     audio_sfx(SFX_RESCUE);
        if (game.events & EV_DETECT)     audio_sfx(SFX_DETECT);
        if (game.events & EV_SPOTTED)    audio_sfx(SFX_SPOTTED);
        if (game.events & EV_CAUGHT)     audio_sfx(SFX_CAUGHT);
        if (game.events & EV_CLEAR) {
            audio_sfx(SFX_CLEAR);

            // Submit first, then read back: if this run set the record, the
            // read returns the run that was just stored.
            game.rec_is_new = scores_submit(game.level_idx, game.level_time,
                                            game.initials);
            uint16_t rc = 0;
            char who[4] = {0};
            if (scores_get(game.level_idx, &rc, who)) {
                game.rec_centis = rc;
                memcpy(game.rec_who, who, sizeof(game.rec_who));
            } else {
                game.rec_centis = 0;
                game.rec_who[0] = '\0';
            }
            if (game.level_idx + 1 < level_count() &&
                game.level_idx + 1 > game.start_level) {
                game.start_level = game.level_idx + 1;
                scores_save_progress(game.start_level);
            }
            ESP_LOGI(TAG, "stage %d cleared in %.2fs; record %.2fs by %s%s",
                     game.level_idx + 1, (double)game.level_time,
                     (double)(game.rec_centis / 100.0f), game.rec_who,
                     game.rec_is_new ? " (NEW)" : "");
        }

        // The heartbeat tracks the closest guard's certainty, and only while
        // the level is actually being played.
        audio_set_heartbeat_enabled(game.phase == GS_PLAY && !game.menu_open);
        // Music runs through the menus and the level itself, but drops away
        // for the result screens so their stings land in the clear.
        audio_set_music_enabled(game.phase == GS_TITLE || game.phase == GS_BRIEF ||
                                game.phase == GS_PLAY);
        audio_set_tension(game.max_alert);

        game_render_prepare(&game);

        int64_t wait_us = 0;
        for (int b = 0; b < LCD_BAND_COUNT; b++) {
            gfx_surf_t surf = {
                .px     = s_band[cur],
                .w      = LCD_H_RES,
                .h      = LCD_BAND_H,
                .stride = LCD_H_RES,
                .ox     = 0,
                .oy     = b * LCD_BAND_H,
            };

            // Every draw call clips to the surface, so rendering the whole
            // scene per band costs only the geometry that actually lands here.
            game_render(&surf, &game);

            // Wait for the previous band to finish before reusing its buffer.
            //
            // Bounded, not portMAX_DELAY. The only thing that gives this
            // semaphore is the panel's transfer-complete callback, so a
            // transfer that never completes would otherwise wedge the game
            // permanently with no way back. A band period is ~5ms; 250ms means
            // something is genuinely wrong, and pressing on costs at worst one
            // torn band rather than a dead device.
            const int64_t t_wait = esp_timer_get_time();
            if (xSemaphoreTake(s_flush_done, pdMS_TO_TICKS(250)) != pdTRUE) {
                ESP_LOGW(TAG, "panel flush timed out on band %d, continuing", b);
            }
            wait_us += esp_timer_get_time() - t_wait;

            const esp_err_t derr = esp_lcd_panel_draw_bitmap(
                board_panel(), 0, b * LCD_BAND_H,
                LCD_H_RES, (b + 1) * LCD_BAND_H, s_band[cur]);
            if (derr != ESP_OK) {
                // No transfer was queued, so no callback will arrive. Hand the
                // token back or the next wait blocks on a completion that can
                // never happen.
                ESP_LOGE(TAG, "draw_bitmap band %d failed: %s", b,
                         esp_err_to_name(derr));
                xSemaphoreGive(s_flush_done);
            }
            cur ^= 1;
        }

        frame_us = (uint32_t)(esp_timer_get_time() - now_us);

        // Periodic heartbeat: framerate and input state, so the board can be
        // checked over serial without looking at it.
        static int64_t last_stat_us = 0;
        if (now_us - last_stat_us > 2000000) {
            last_stat_us = now_us;
            float rax, ray, raz;
            imu_raw(&rax, &ray, &raz);
            ESP_LOGI(TAG, "fps=%.1f frame=%lums phase=%d lvl=%d touch=%s(%d,%d) "
                          "btn=%s menu=%d "
                          "tilt=(%+.2f,%+.2f) accel=(%+.2f,%+.2f,%+.2f) "
                          "alert=%.2f rescued=%d/%d bombs=%d heap_int=%u stack_free=%u",
                     (double)fps, (unsigned long)(frame_us / 1000),
                     (int)game.phase, game.level_idx + 1,
                     touch.down ? "DOWN" : "up", touch.x, touch.y,
                     button_down() ? "BTN" : "---", game.menu_open ? 1 : 0,
                     (double)tilt_x, (double)tilt_y,
                     (double)rax, (double)ray, (double)raz,
                     (double)game.max_alert, game.rescued, game.hostage_count,
                     game.bombs_left,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
        }

        // Yield to IDLE0 so the task WDT stays fed on CPU-bound frames; when we
        // already blocked >=1ms waiting on SPI DMA, IDLE0 has already run.
        if (wait_us < 1000) {
            vTaskDelay(1);
        }
    }
}
