#include "touch.h"

#include "board.h"
#include "esp_log.h"

static const char *TAG = "touch";

static i2c_master_dev_handle_t s_dev = NULL;

esp_err_t touch_init(void)
{
    uint8_t addr;
    switch (board_rev()) {
    case BOARD_REV_V2_CO5300_CST816: addr = 0x15; break;
    case BOARD_REV_V1_SH8601_FT3168: addr = 0x38; break;
    default:
        ESP_LOGW(TAG, "unknown board revision, touch disabled");
        return ESP_ERR_NOT_FOUND;
    }

    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = addr,
        .scl_speed_hz    = BOARD_I2C_HZ,
    };
    esp_err_t err = i2c_master_bus_add_device(board_i2c(), &cfg, &s_dev);
    if (err == ESP_OK) ESP_LOGI(TAG, "touch ready at 0x%02x", addr);
    return err;
}

typedef enum {
    TOUCH_UP = 0,
    TOUCH_DOWN,
    TOUCH_ERR,
} touch_read_t;

// Reads the first contact point, distinguishing a clean lift from a bus error
// or out-of-range coordinate so transient glitches do not mimic a release.
static touch_read_t read_point(int16_t *x, int16_t *y)
{
    if (!s_dev) return TOUCH_UP;

    uint8_t reg = 0x02, buf[5];
    // 8ms, not 20: this runs inside the frame loop, and at 50fps a wedged
    // controller holding the bus for 20ms would halve the framerate rather
    // than simply dropping one sample.
    if (i2c_master_transmit_receive(s_dev, &reg, 1, buf, sizeof(buf), 8) != ESP_OK) {
        return TOUCH_ERR;
    }
    if ((buf[0] & 0x0F) == 0) return TOUCH_UP;

    const int16_t px = (int16_t)(((buf[1] & 0x0F) << 8) | buf[2]);
    const int16_t py = (int16_t)(((buf[3] & 0x0F) << 8) | buf[4]);

    // Guard against the occasional garbage frame during finger lift.
    if (px >= LCD_H_RES || py >= LCD_V_RES) return TOUCH_ERR;

    *x = px;
    *y = py;
    return TOUCH_DOWN;
}

void touch_poll(touch_state_t *st, uint32_t now_ms)
{
    static int s_err_run = 0;

    int16_t x = 0, y = 0;
    const touch_read_t res = read_point(&x, &y);

    bool down_now = false;
    switch (res) {
    case TOUCH_DOWN:
        s_err_run = 0;
        down_now = true;
        break;
    case TOUCH_UP:
        s_err_run = 0;
        down_now = false;
        break;
    case TOUCH_ERR:
        // Hold the last contact across up to two dropped frames so a transient
        // I2C timeout or lift-edge garbage sample never fires a phantom release
        // (which throws a bomb). Longer runs mean the chip is gone: release.
        if (st->down && ++s_err_run <= 2) {
            x = st->x;
            y = st->y;
            down_now = true;
        } else {
            down_now = false;
        }
        break;
    }

    st->pressed  = down_now && !st->down;
    st->released = !down_now && st->down;

    if (st->pressed) {
        st->down_x  = x;
        st->down_y  = y;
        st->down_ms = now_ms;
    }
    if (down_now) {
        st->x = x;
        st->y = y;
    }
    st->down = down_now;
}
