#include "bsp_touch.h"

#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"

#include "bsp_board.h"

static const char *TAG = "bsp_touch";

#define TOUCH_BUS_LOCK_TIMEOUT_MS 100
#define TOUCH_SETTLE_US           40
#define TOUCH_MAX_SAMPLES         9
#define TOUCH_SAMPLES             CONFIG_DMC_TOUCH_SAMPLES
#define TOUCH_NVS_NS              "touch_cal"
#define TOUCH_NVS_KEY             "cal_mv_v1"

#ifdef CONFIG_DMC_TOUCH_SWAP_XY
#define CFG_TOUCH_SWAP_XY true
#else
#define CFG_TOUCH_SWAP_XY false
#endif

#ifdef CONFIG_DMC_TOUCH_INVERT_X
#define CFG_TOUCH_INVERT_X true
#else
#define CFG_TOUCH_INVERT_X false
#endif

#ifdef CONFIG_DMC_TOUCH_INVERT_Y
#define CFG_TOUCH_INVERT_Y true
#else
#define CFG_TOUCH_INVERT_Y false
#endif

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static adc_channel_t s_ch_xm;
static adc_channel_t s_ch_yp;
static bool s_inited;

static const adc_oneshot_chan_cfg_t s_chan_cfg = {
    .atten = ADC_ATTEN_DB_12,
    .bitwidth = ADC_BITWIDTH_12,
};

static bsp_touch_cal_t s_cal = {
    .left = BSP_TOUCH_CAL_LEFT,
    .right = BSP_TOUCH_CAL_RIGHT,
    .top = BSP_TOUCH_CAL_TOP,
    .bottom = BSP_TOUCH_CAL_BOTTOM,
    .z_threshold = BSP_TOUCH_PRESSURE_THRESHOLD,
    .swap_xy = CFG_TOUCH_SWAP_XY,
    .invert_x = CFG_TOUCH_INVERT_X,
    .invert_y = CFG_TOUCH_INVERT_Y,
};

/* Verified eFuse-linearized mV baseline for this 2.4" ILI9341 shield (used to repair corrupted NVS cal). */
static const bsp_touch_cal_t s_baseline_cal = {
    .left = 463,
    .right = 2956,
    .top = 3040,
    .bottom = 466,
    .z_threshold = BSP_TOUCH_PRESSURE_THRESHOLD,
    .swap_xy = true,
    .invert_x = false,
    .invert_y = false,
};

static bool is_cal_sane(const bsp_touch_cal_t *c)
{
    if (c == NULL) {
        return false;
    }
    int span_x = abs((int)c->right - (int)c->left);
    int span_y = abs((int)c->bottom - (int)c->top);
    if (span_x < 1400 || span_y < 1400) {
        return false;
    }
    if (c->left < -500 || c->left > 4500 || c->right < -500 || c->right > 4500 ||
        c->top < -500 || c->top > 4500 || c->bottom < -500 || c->bottom > 4500) {
        return false;
    }
    if (c->z_threshold < 100 || c->z_threshold > 3500) {
        return false;
    }
    return true;
}

/** @brief Drive a GPIO as digital push-pull output at the given logic level (de-inits RTC/analog). */
static void set_pin_output(int gpio_num, int level)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << gpio_num),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
    gpio_set_level(gpio_num, level);
}

/** @brief Float a GPIO as high-impedance digital input with no pull resistors. */
static void set_pin_highz(int gpio_num)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << gpio_num),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
}

/** @brief Switch a shared RTC pin into ADC1 analog mode and take a median-filtered raw reading. */
static esp_err_t read_adc_median_raw(adc_channel_t ch, int count, int *out_median)
{
    if (count < 1) {
        count = 1;
    } else if (count > TOUCH_MAX_SAMPLES) {
        count = TOUCH_MAX_SAMPLES;
    }

    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, ch, &s_chan_cfg), TAG, "adc config ch %d", ch);
    esp_rom_delay_us(TOUCH_SETTLE_US);

    int samples[TOUCH_MAX_SAMPLES];
    for (int i = 0; i < count; i++) {
        ESP_RETURN_ON_ERROR(adc_oneshot_read(s_adc, ch, &samples[i]), TAG, "adc read ch %d", ch);
    }

    /* Insertion sort (tiny array <= 9) and pick the median. */
    for (int i = 1; i < count; i++) {
        int key = samples[i];
        int j = i - 1;
        while (j >= 0 && samples[j] > key) {
            samples[j + 1] = samples[j];
            j--;
        }
        samples[j + 1] = key;
    }

    *out_median = samples[count / 2];
    return ESP_OK;
}

/** @brief Convert raw 12-bit ADC reading to eFuse-linearized millivolts when calibration is active. */
static int raw_to_linear_units(int raw)
{
    if (s_cali != NULL) {
        int mv = 0;
        if (adc_cali_raw_to_voltage(s_cali, raw, &mv) == ESP_OK) {
            return mv;
        }
    }
    return raw;
}

/** @brief Measure contact pressure Z in [0, 4095] (higher = firmer touch). */
static esp_err_t measure_pressure_locked(uint16_t *out_z)
{
    set_pin_highz(BSP_PIN_TOUCH_XM);
    set_pin_highz(BSP_PIN_TOUCH_YP);
    set_pin_output(BSP_PIN_TOUCH_XP, 0);
    set_pin_output(BSP_PIN_TOUCH_YM, 1);

    int z1 = 0;
    int z2 = 0;
    ESP_RETURN_ON_ERROR(read_adc_median_raw(s_ch_xm, 3, &z1), TAG, "read z1");
    ESP_RETURN_ON_ERROR(read_adc_median_raw(s_ch_yp, 3, &z2), TAG, "read z2");

    int z = 4095 - (z2 - z1);
    if (z < 0) {
        z = 0;
    } else if (z > 4095) {
        z = 4095;
    }

    *out_z = (uint16_t)z;
    return ESP_OK;
}

/** @brief Map a value linearly from [in_min, in_max] to [0, out_max] with clamping. */
static int16_t map_clamped(int val, int in_min, int in_max, int out_max)
{
    if (in_max == in_min) {
        return 0;
    }
    int32_t num = (int32_t)(val - in_min) * out_max;
    int32_t den = (int32_t)(in_max - in_min);
    int32_t mapped = num / den;
    if (mapped < 0) {
        mapped = 0;
    } else if (mapped > out_max) {
        mapped = out_max;
    }
    return (int16_t)mapped;
}

/** @brief Run a one-shot, zero-contention electrical diagnostic across the 4 resistive touch pins. */
static void log_boot_diagnostics(void)
{
    if (bsp_bus_lock(pdMS_TO_TICKS(TOUCH_BUS_LOCK_TIMEOUT_MS)) != ESP_OK) {
        ESP_LOGW(TAG, "Touch diag skipped: bus lock timeout");
        return;
    }

    int z1_40 = -1, z2_40 = -1, z1_500 = -1, z2_500 = -1;
    int rx_raw = -1, ry_raw = -1;
    int rev_xm = -1, rev_yp = -1;
    int low_xm = -1, low_yp = -1, hi_xm = -1, hi_yp = -1;

    /* 1) Normal pressure measurement (XP=0, YM=1) at 40 us and after +500 us */
    set_pin_output(BSP_PIN_TOUCH_XP, 0);
    set_pin_output(BSP_PIN_TOUCH_YM, 1);
    (void)read_adc_median_raw(s_ch_xm, 3, &z1_40);
    (void)read_adc_median_raw(s_ch_yp, 3, &z2_40);
    esp_rom_delay_us(500);
    (void)read_adc_median_raw(s_ch_xm, 3, &z1_500);
    (void)read_adc_median_raw(s_ch_yp, 3, &z2_500);

    /* 2) Normal raw_x (XP=1, XM=0, YM=HiZ -> YP) and raw_y (YP=1, YM=0, XP=HiZ -> XM) */
    set_pin_highz(BSP_PIN_TOUCH_YM);
    set_pin_output(BSP_PIN_TOUCH_XP, 1);
    set_pin_output(BSP_PIN_TOUCH_XM, 0);
    (void)read_adc_median_raw(s_ch_yp, TOUCH_SAMPLES, &rx_raw);

    set_pin_highz(BSP_PIN_TOUCH_XP);
    set_pin_output(BSP_PIN_TOUCH_YP, 1);
    set_pin_output(BSP_PIN_TOUCH_YM, 0);
    (void)read_adc_median_raw(s_ch_xm, TOUCH_SAMPLES, &ry_raw);

    /* 3) Reverse-polarity isolation (XP=1, YM=0, XM & YP ADC) */
    set_pin_highz(BSP_PIN_TOUCH_XM);
    set_pin_highz(BSP_PIN_TOUCH_YP);
    set_pin_output(BSP_PIN_TOUCH_XP, 1);
    set_pin_output(BSP_PIN_TOUCH_YM, 0);
    (void)read_adc_median_raw(s_ch_xm, 3, &rev_xm);
    (void)read_adc_median_raw(s_ch_yp, 3, &rev_yp);

    /* 4) Continuity & rail-short checks (pre-charge/pre-discharge with zero contention) */
    set_pin_highz(BSP_PIN_TOUCH_XP);
    set_pin_highz(BSP_PIN_TOUCH_YM);
    set_pin_highz(BSP_PIN_TOUCH_YP);
    set_pin_output(BSP_PIN_TOUCH_XM, 1);
    esp_rom_delay_us(10);
    set_pin_highz(BSP_PIN_TOUCH_XM);
    set_pin_output(BSP_PIN_TOUCH_XP, 0);
    set_pin_output(BSP_PIN_TOUCH_YM, 0);
    set_pin_output(BSP_PIN_TOUCH_YP, 0);
    (void)read_adc_median_raw(s_ch_xm, 3, &low_xm);

    set_pin_highz(BSP_PIN_TOUCH_XP);
    set_pin_highz(BSP_PIN_TOUCH_YM);
    set_pin_highz(BSP_PIN_TOUCH_XM);
    set_pin_output(BSP_PIN_TOUCH_YP, 1);
    esp_rom_delay_us(10);
    set_pin_highz(BSP_PIN_TOUCH_YP);
    set_pin_output(BSP_PIN_TOUCH_XP, 0);
    set_pin_output(BSP_PIN_TOUCH_YM, 0);
    set_pin_output(BSP_PIN_TOUCH_XM, 0);
    (void)read_adc_median_raw(s_ch_yp, 3, &low_yp);

    set_pin_highz(BSP_PIN_TOUCH_XP);
    set_pin_highz(BSP_PIN_TOUCH_YM);
    set_pin_highz(BSP_PIN_TOUCH_YP);
    set_pin_output(BSP_PIN_TOUCH_XM, 0);
    esp_rom_delay_us(10);
    set_pin_highz(BSP_PIN_TOUCH_XM);
    set_pin_output(BSP_PIN_TOUCH_XP, 1);
    set_pin_output(BSP_PIN_TOUCH_YM, 1);
    set_pin_output(BSP_PIN_TOUCH_YP, 1);
    (void)read_adc_median_raw(s_ch_xm, 3, &hi_xm);

    set_pin_highz(BSP_PIN_TOUCH_XP);
    set_pin_highz(BSP_PIN_TOUCH_YM);
    set_pin_highz(BSP_PIN_TOUCH_XM);
    set_pin_output(BSP_PIN_TOUCH_YP, 0);
    esp_rom_delay_us(10);
    set_pin_highz(BSP_PIN_TOUCH_YP);
    set_pin_output(BSP_PIN_TOUCH_XP, 1);
    set_pin_output(BSP_PIN_TOUCH_YM, 1);
    set_pin_output(BSP_PIN_TOUCH_XM, 1);
    (void)read_adc_median_raw(s_ch_yp, 3, &hi_yp);

    bsp_bus_restore_lcd();
    bsp_bus_unlock();

    int z_40 = 4095 - (z2_40 - z1_40);
    int z_500 = 4095 - (z2_500 - z1_500);
    ESP_LOGI(TAG, "Touch diag: z40=%d (z1=%d z2=%d) z500=%d (z1=%d z2=%d) | raw_x=%d(%dmV) raw_y=%d(%dmV)",
             z_40, z1_40, z2_40, z_500, z1_500, z2_500,
             rx_raw, raw_to_linear_units(rx_raw), ry_raw, raw_to_linear_units(ry_raw));
    ESP_LOGI(TAG, "Touch diag iso: rev(xm=%d yp=%d) all_low(xm=%d yp=%d) all_hi(xm=%d yp=%d)",
             rev_xm, rev_yp, low_xm, low_yp, hi_xm, hi_yp);
}

esp_err_t bsp_touch_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    adc_unit_t unit_xm = ADC_UNIT_1;
    adc_unit_t unit_yp = ADC_UNIT_1;
    ESP_RETURN_ON_ERROR(adc_oneshot_io_to_channel(BSP_PIN_TOUCH_XM, &unit_xm, &s_ch_xm),
                        TAG, "XM GPIO%d is not an ADC pin", BSP_PIN_TOUCH_XM);
    ESP_RETURN_ON_ERROR(adc_oneshot_io_to_channel(BSP_PIN_TOUCH_YP, &unit_yp, &s_ch_yp),
                        TAG, "YP GPIO%d is not an ADC pin", BSP_PIN_TOUCH_YP);
    ESP_RETURN_ON_FALSE(unit_xm == ADC_UNIT_1 && unit_yp == ADC_UNIT_1, ESP_ERR_INVALID_ARG,
                        TAG, "Touch ADC pins must be on ADC1 (Wi-Fi safe)");

    const adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = ADC_UNIT_1,
        .clk_src = ADC_RTC_CLK_SRC_DEFAULT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_cfg, &s_adc), TAG, "adc_oneshot_new_unit");

#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    const adc_cali_line_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_cali_create_scheme_line_fitting(&cali_cfg, &s_cali) == ESP_OK) {
        ESP_LOGI(TAG, "ADC1 eFuse line-fitting calibration enabled (linearized mV)");
    } else {
        ESP_LOGW(TAG, "ADC1 line-fitting calibration unavailable; falling back to raw counts");
        s_cali = NULL;
    }
#endif

    s_inited = true;

    if (bsp_touch_load_calibration() == ESP_OK) {
        ESP_LOGI(TAG, "Loaded touch calibration from NVS: L=%d R=%d T=%d B=%d swap=%d invX=%d invY=%d",
                 s_cal.left, s_cal.right, s_cal.top, s_cal.bottom,
                 s_cal.swap_xy, s_cal.invert_x, s_cal.invert_y);
    } else {
        ESP_LOGI(TAG, "Using default touch calibration (no NVS record yet)");
    }

    ESP_LOGI(TAG, "Touch ADC1 ready: XM=GPIO%d(ch%d), YP=GPIO%d(ch%d), XP=GPIO%d, YM=GPIO%d | thresh=%u",
             BSP_PIN_TOUCH_XM, s_ch_xm, BSP_PIN_TOUCH_YP, s_ch_yp,
             BSP_PIN_TOUCH_XP, BSP_PIN_TOUCH_YM, s_cal.z_threshold);
    log_boot_diagnostics();
    return ESP_OK;
}

esp_err_t bsp_touch_read(bsp_touch_point_t *out)
{
    ESP_RETURN_ON_FALSE(s_inited, ESP_ERR_INVALID_STATE, TAG, "not initialised");
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "null out");

    memset(out, 0, sizeof(*out));

    ESP_RETURN_ON_ERROR(bsp_bus_lock(pdMS_TO_TICKS(TOUCH_BUS_LOCK_TIMEOUT_MS)), TAG, "bus lock");

    esp_err_t ret = ESP_OK;
    uint16_t z = 0;
    int raw_x = 0;
    int raw_y = 0;
    uint16_t z_confirm = 0;

    /* 1) Check initial contact pressure */
    ESP_GOTO_ON_ERROR(measure_pressure_locked(&z), cleanup, TAG, "pressure read");
    out->z = z;

    if (z >= s_cal.z_threshold) {
        /* 2) Measure portrait X: drive XP=HIGH, XM=LOW; float YM; read ADC on YP */
        set_pin_highz(BSP_PIN_TOUCH_YM);
        set_pin_output(BSP_PIN_TOUCH_XP, 1);
        set_pin_output(BSP_PIN_TOUCH_XM, 0);
        ESP_GOTO_ON_ERROR(read_adc_median_raw(s_ch_yp, TOUCH_SAMPLES, &raw_x), cleanup, TAG, "read raw_x");

        /* 3) Measure portrait Y: drive YP=HIGH, YM=LOW; float XP & XM; read ADC on XM */
        set_pin_highz(BSP_PIN_TOUCH_XP);
        set_pin_highz(BSP_PIN_TOUCH_XM);
        set_pin_output(BSP_PIN_TOUCH_YP, 1);
        set_pin_output(BSP_PIN_TOUCH_YM, 0);
        ESP_GOTO_ON_ERROR(read_adc_median_raw(s_ch_xm, TOUCH_SAMPLES, &raw_y), cleanup, TAG, "read raw_y");

        /* 4) Confirm finger is still down (rejects release-edge flyaway spikes) */
        ESP_GOTO_ON_ERROR(measure_pressure_locked(&z_confirm), cleanup, TAG, "pressure confirm");
        if (z_confirm >= s_cal.z_threshold) {
            out->pressed = true;
            out->raw_x = (int16_t)raw_to_linear_units(raw_x);
            out->raw_y = (int16_t)raw_to_linear_units(raw_y);
            out->z = (uint16_t)((z + z_confirm) / 2U);
        }
    }

cleanup:
    /* Always restore LCD i80 pins before releasing the bus mutex! */
    bsp_bus_restore_lcd();
    bsp_bus_unlock();

    if (ret == ESP_OK && out->pressed) {
        int16_t px = map_clamped(out->raw_x, s_cal.left, s_cal.right,
                                 s_cal.swap_xy ? (BSP_LCD_V_RES - 1) : (BSP_LCD_H_RES - 1));
        int16_t py = map_clamped(out->raw_y, s_cal.top, s_cal.bottom,
                                 s_cal.swap_xy ? (BSP_LCD_H_RES - 1) : (BSP_LCD_V_RES - 1));

        int16_t sx = s_cal.swap_xy ? py : px;
        int16_t sy = s_cal.swap_xy ? px : py;

        if (s_cal.invert_x) {
            sx = (int16_t)((BSP_LCD_H_RES - 1) - sx);
        }
        if (s_cal.invert_y) {
            sy = (int16_t)((BSP_LCD_V_RES - 1) - sy);
        }

        out->x = sx;
        out->y = sy;
    }

    return ret;
}

void bsp_touch_get_calibration(bsp_touch_cal_t *out)
{
    if (out != NULL) {
        *out = s_cal;
    }
}

void bsp_touch_set_calibration(const bsp_touch_cal_t *cal)
{
    if (cal != NULL) {
        s_cal = *cal;
    }
}

esp_err_t bsp_touch_load_calibration(void)
{
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(TOUCH_NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }

    bsp_touch_cal_t loaded = { 0 };
    size_t len = sizeof(loaded);
    err = nvs_get_blob(h, TOUCH_NVS_KEY, &loaded, &len);
    nvs_close(h);

    if (err == ESP_OK && len == sizeof(loaded)) {
        if (!is_cal_sane(&loaded)) {
            ESP_LOGW(TAG, "Corrupted NVS touch cal rejected (L=%d R=%d T=%d B=%d); restoring baseline",
                     loaded.left, loaded.right, loaded.top, loaded.bottom);
            if (bsp_touch_save_calibration(&s_baseline_cal) != ESP_OK) {
                s_cal = s_baseline_cal;
            }
            return ESP_OK;
        }
        s_cal = loaded;
        return ESP_OK;
    }
    return (err == ESP_OK) ? ESP_ERR_INVALID_SIZE : err;
}

esp_err_t bsp_touch_save_calibration(const bsp_touch_cal_t *cal)
{
    ESP_RETURN_ON_FALSE(cal != NULL, ESP_ERR_INVALID_ARG, TAG, "null cal");

    nvs_handle_t h = 0;
    ESP_RETURN_ON_ERROR(nvs_open(TOUCH_NVS_NS, NVS_READWRITE, &h), TAG, "nvs_open");

    esp_err_t err = nvs_set_blob(h, TOUCH_NVS_KEY, cal, sizeof(*cal));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err == ESP_OK) {
        s_cal = *cal;
        ESP_LOGI(TAG, "Saved touch calibration to NVS: L=%d R=%d T=%d B=%d swap=%d invX=%d invY=%d",
                 s_cal.left, s_cal.right, s_cal.top, s_cal.bottom,
                 s_cal.swap_xy, s_cal.invert_x, s_cal.invert_y);
    }
    return err;
}

esp_err_t bsp_touch_calibrate_from_corners(const int16_t raw_x[4], const int16_t raw_y[4],
                                           int16_t margin_x, int16_t margin_y)
{
    ESP_RETURN_ON_FALSE(raw_x != NULL && raw_y != NULL, ESP_ERR_INVALID_ARG, TAG, "null corner arrays");

    const int span_x = (BSP_LCD_H_RES - 1) - 2 * margin_x;
    const int span_y = (BSP_LCD_V_RES - 1) - 2 * margin_y;
    ESP_RETURN_ON_FALSE(span_x > 0 && span_y > 0, ESP_ERR_INVALID_ARG, TAG, "invalid margins");

    /* Corner indices: 0=TL, 1=TR, 2=BR, 3=BL */
    int rx_h = abs(((raw_x[1] + raw_x[2]) / 2) - ((raw_x[0] + raw_x[3]) / 2));
    int rx_v = abs(((raw_x[2] + raw_x[3]) / 2) - ((raw_x[0] + raw_x[1]) / 2));
    bool swap_xy = (rx_v > rx_h);

    const int16_t *u = swap_xy ? raw_y : raw_x; /* drives screen X */
    const int16_t *v = swap_xy ? raw_x : raw_y; /* drives screen Y */

    int u_left = (u[0] + u[3]) / 2;
    int u_right = (u[1] + u[2]) / 2;
    int v_top = (v[0] + v[1]) / 2;
    int v_bot = (v[2] + v[3]) / 2;

    /* Extrapolate linearly from inset crosshairs out to exact [0, W-1] and [0, H-1] edges. */
    int u_at_0 = u_left - ((u_right - u_left) * margin_x) / span_x;
    int u_at_max = u_right + ((u_right - u_left) * margin_x) / span_x;
    int v_at_0 = v_top - ((v_bot - v_top) * margin_y) / span_y;
    int v_at_max = v_bot + ((v_bot - v_top) * margin_y) / span_y;

    bsp_touch_cal_t cal = {
        .left = (int16_t)(swap_xy ? v_at_0 : u_at_0),
        .right = (int16_t)(swap_xy ? v_at_max : u_at_max),
        .top = (int16_t)(swap_xy ? u_at_0 : v_at_0),
        .bottom = (int16_t)(swap_xy ? u_at_max : v_at_max),
        .z_threshold = s_cal.z_threshold,
        .swap_xy = swap_xy,
        .invert_x = false,
        .invert_y = false,
    };

    if (!is_cal_sane(&cal)) {
        ESP_LOGW(TAG, "Rejected invalid calibration capture (L=%d R=%d T=%d B=%d); keeping previous",
                 cal.left, cal.right, cal.top, cal.bottom);
        return ESP_ERR_INVALID_RESPONSE;
    }

    return bsp_touch_save_calibration(&cal);
}
