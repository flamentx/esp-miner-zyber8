#include <string.h>
#include <stdio.h>
#include <math.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_mac.h"
#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "global_state.h"
#include "screen.h"
#include "nvs_config.h"
#include "display.h"

typedef enum {
    SCR_SELF_TEST,
    SCR_OVERHEAT,
    SCR_SETUP,
    SCR_LOGO,
    SCR_MINING_STAT,
    SCR_DEVICE_INFO,
    SCR_NETWORK,
    MAX_SCREENS,
} screen_t;

#define SCR_CAROUSEL_START SCR_MINING_STAT
#define SCR_CAROUSEL_END   SCR_NETWORK

#define SCREEN_UPDATE_MS     500
#define LOGO_DELAY_COUNT     (5000 / SCREEN_UPDATE_MS)
#define CAROUSEL_DELAY_COUNT (10000 / SCREEN_UPDATE_MS)

extern const lv_image_dsc_t bg_logo;
extern const lv_image_dsc_t bg_mining_stat;
extern const lv_image_dsc_t bg_setup;
extern const lv_image_dsc_t bg_network;
extern const lv_image_dsc_t bg_device_info;
extern const lv_image_dsc_t bg_overheat;

extern const lv_font_t font_XinYin_reg10;
extern const lv_font_t font_XinYin_reg12;
extern const lv_font_t font_XinYin_reg13;
extern const lv_font_t font_XinYin_reg14;
extern const lv_font_t font_XinYin_reg18;
extern const lv_font_t font_XinYin_reg22;

static const char * TAG = "screen_zyber";

static lv_obj_t * screens[MAX_SCREENS];
static int current_screen = -1;
static uint32_t current_screen_counter = 0;

static GlobalState * GLOBAL_STATE;
static char mac_str[18] = "";

static lv_obj_t * ui_lbSetupSSID;
static lv_obj_t * ui_lbSetupIP;

static lv_obj_t * ui_lbMiningHashrate;
static lv_obj_t * ui_lbMiningTarget;
static lv_obj_t * ui_lbMiningBD;
static lv_obj_t * ui_lbMiningAR;
static lv_obj_t * ui_lbBlockFound;

static lv_obj_t * ui_lbDIVin;
static lv_obj_t * ui_lbDIVout;
static lv_obj_t * ui_lbDIIout;
static lv_obj_t * ui_lbDIPwr;
static lv_obj_t * ui_lbDIFanPerc;
static lv_obj_t * ui_lbDITemp;

static lv_obj_t * ui_lbNWSSID;
static lv_obj_t * ui_lbNWIP;
static lv_obj_t * ui_lbNWMAC;
static lv_obj_t * ui_lbNWPool;
static lv_obj_t * ui_lbNWAddr;

static lv_obj_t * ui_lbOHIP;

static lv_obj_t * self_test_message_label;
static lv_obj_t * self_test_result_label;
static lv_obj_t * self_test_finished_label;

static const char * hashSuffixes[] = {" H/s", " KH/s", " MH/s", " GH/s", " TH/s", " PH/s", " EH/s"};
static const char * countSuffixes[] = {"", " K", " M", " G", " T", " P", " E"};

static char * hashToStr(char * ret, size_t len, double hashrate_ghs)
{
    if (hashrate_ghs <= 0) {
        snprintf(ret, len, "0 H/s");
        return ret;
    }
    int power = (int)floor(log10(hashrate_ghs * 1e9) / 3.0);
    if (power < 0) power = 0;
    if (power > 6) power = 6;

    const char * suffix = hashSuffixes[power];
    double scaled_value = hashrate_ghs * 1e9 / pow(1000.0, power);
    if (scaled_value < 10.0) {
        snprintf(ret, len, "%.2f%s", scaled_value, suffix);
    } else if (scaled_value < 100.0) {
        snprintf(ret, len, "%.1f%s", scaled_value, suffix);
    } else {
        snprintf(ret, len, "%.0f%s", scaled_value, suffix);
    }
    return ret;
}

static char * countToStr(char * ret, size_t len, uint64_t value, bool roundup)
{
    if (value == 0) {
        snprintf(ret, len, "0");
        return ret;
    }
    int power = (int)floor(log10((double)value) / 3.0);
    if (power < 0) power = 0;
    if (power > 6) power = 6;

    const char * suffix = countSuffixes[power];
    double scaled_value = (double)value / pow(1000.0, power);
    if (roundup) {
        snprintf(ret, len, "%.0f%s", scaled_value, suffix);
    } else if (scaled_value < 10.0) {
        snprintf(ret, len, "%.2f%s", scaled_value, suffix);
    } else if (scaled_value < 100.0) {
        snprintf(ret, len, "%.1f%s", scaled_value, suffix);
    } else {
        snprintf(ret, len, "%.0f%s", scaled_value, suffix);
    }
    return ret;
}

static lv_obj_t * createDefaultLabel(lv_obj_t * parent, uint32_t color, lv_text_align_t align, const lv_font_t * font, int32_t x, int32_t y)
{
    lv_obj_t * label = lv_label_create(parent);
    lv_obj_set_width(label, LV_SIZE_CONTENT);
    lv_obj_set_height(label, LV_SIZE_CONTENT);
    lv_obj_set_style_text_opa(label, 255, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(label, lv_color_hex(color), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_align(label, align, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_x(label, x);
    lv_obj_set_y(label, y);
    return label;
}

static lv_obj_t * createDefaultImage(lv_obj_t * parent, const void * src)
{
    lv_obj_t * img = lv_image_create(parent);
    lv_image_set_src(img, src);
    lv_obj_set_width(img, LV_SIZE_CONTENT);
    lv_obj_set_height(img, LV_SIZE_CONTENT);
    lv_obj_set_align(img, LV_ALIGN_CENTER);
    lv_obj_add_flag(img, LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_remove_flag(img, LV_OBJ_FLAG_SCROLLABLE);
    return img;
}

static lv_obj_t * create_scr_self_test(void)
{
    lv_obj_t * scr = lv_obj_create(NULL);
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(scr, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    lv_obj_t * label1 = lv_label_create(scr);
    lv_label_set_text(label1, "ZYBER 8G SELF TEST");

    self_test_message_label = lv_label_create(scr);
    self_test_result_label = lv_label_create(scr);
    self_test_finished_label = lv_label_create(scr);
    lv_obj_set_width(self_test_finished_label, LV_HOR_RES);
    lv_obj_add_flag(self_test_finished_label, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_long_mode(self_test_finished_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(self_test_finished_label, "Self test finished. Hold BOOT button for 2s to reset.");

    return scr;
}

static lv_obj_t * create_scr_overheat(SystemModule * module)
{
    lv_obj_t * scr = lv_obj_create(NULL);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    createDefaultImage(scr, &bg_overheat);

    ui_lbOHIP = createDefaultLabel(scr, 0x000000, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg13, 100, 92);
    lv_label_set_text_fmt(ui_lbOHIP, "IP: %s", module->ip_addr_str);
    return scr;
}

static lv_obj_t * create_scr_setup(SystemModule * module)
{
    lv_obj_t * scr = lv_obj_create(NULL);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    createDefaultImage(scr, &bg_setup);

    ui_lbSetupSSID = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg14, 142, 69);
    lv_label_set_text(ui_lbSetupSSID, module->ap_ssid);

    ui_lbSetupIP = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg14, 142, 112);
    lv_label_set_text(ui_lbSetupIP, "192.168.4.1");
    return scr;
}

static lv_obj_t * create_scr_logo(void)
{
    lv_obj_t * scr = lv_obj_create(NULL);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    createDefaultImage(scr, &bg_logo);
    return scr;
}

static lv_obj_t * create_scr_mining_stat(SystemModule * module)
{
    lv_obj_t * scr = lv_obj_create(NULL);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    createDefaultImage(scr, &bg_mining_stat);

    ui_lbMiningHashrate = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_CENTER, &font_XinYin_reg22, 6, 106);
    lv_obj_set_size(ui_lbMiningHashrate, 184, 64);
    int fontHeight = lv_font_get_line_height(&font_XinYin_reg22);
    int verPad = (64 - fontHeight) / 2;
    lv_obj_set_style_pad_top(ui_lbMiningHashrate, verPad, 0);
    lv_label_set_text(ui_lbMiningHashrate, "0 H/s");

    ui_lbMiningTarget = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg12, 265, 58);
    lv_label_set_text(ui_lbMiningTarget, "--");

    ui_lbMiningBD = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg12, 265, 85);
    lv_label_set_text(ui_lbMiningBD, module->best_session_diff_string);

    ui_lbMiningAR = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg12, 265, 110);
    lv_label_set_text(ui_lbMiningAR, "0/0");

    ui_lbBlockFound = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg12, 265, 135);
    lv_label_set_text_fmt(ui_lbBlockFound, "%d", module->block_found);
    return scr;
}

static lv_obj_t * create_scr_device_info(void)
{
    lv_obj_t * scr = lv_obj_create(NULL);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    createDefaultImage(scr, &bg_device_info);

    ui_lbDIVin = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg13, 72, 90);
    lv_label_set_text(ui_lbDIVin, "0.0V");

    ui_lbDIVout = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg13, 72, 132);
    lv_label_set_text(ui_lbDIVout, "0.00V");

    ui_lbDIIout = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg13, 173, 90);
    lv_label_set_text(ui_lbDIIout, "0.0A");

    ui_lbDIPwr = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg13, 173, 132);
    lv_label_set_text(ui_lbDIPwr, "0.0W");

    ui_lbDIFanPerc = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg18, 246, 52);
    lv_label_set_text(ui_lbDIFanPerc, "0%");

    ui_lbDITemp = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg18, 246, 102);
    lv_label_set_text(ui_lbDITemp, "0C");
    return scr;
}

static lv_obj_t * create_scr_network_info(void)
{
    lv_obj_t * scr = lv_obj_create(NULL);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    createDefaultImage(scr, &bg_network);

    ui_lbNWIP = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg12, 72, 52);
    lv_label_set_text(ui_lbNWIP, "0.0.0.0");

    ui_lbNWSSID = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg12, 72, 80);
    lv_label_set_text(ui_lbNWSSID, "");

    ui_lbNWPool = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg12, 72, 107);
    lv_label_set_long_mode(ui_lbNWPool, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(ui_lbNWPool, 205);
    lv_label_set_text(ui_lbNWPool, "");

    ui_lbNWMAC = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg10, 212, 52);
    lv_label_set_long_mode(ui_lbNWMAC, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(ui_lbNWMAC, 80);
    lv_label_set_text(ui_lbNWMAC, mac_str);

    ui_lbNWAddr = createDefaultLabel(scr, 0xffffff, LV_TEXT_ALIGN_LEFT, &font_XinYin_reg10, 72, 135);
    lv_label_set_long_mode(ui_lbNWAddr, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(ui_lbNWAddr, 205);
    lv_label_set_text(ui_lbNWAddr, "");
    return scr;
}

static void screen_show(screen_t screen)
{
    if (current_screen != (int)screen) {
        lv_obj_t * scr = screens[screen];
        if (scr) {
            lv_screen_load_anim(scr, LV_SCR_LOAD_ANIM_FADE_ON, 350, 0, false);
        }
        current_screen = (int)screen;
        current_screen_counter = 0;
    }
}

static void screen_update_cb(lv_timer_t * timer)
{
    if (!display_is_on()) {
        return;
    }

    int32_t timeout_min = nvs_config_get_i32(NVS_CONFIG_DISPLAY_TIMEOUT);
    if (timeout_min > 0) {
        if (lv_display_get_inactive_time(NULL) > (uint32_t)(timeout_min * 60 * 1000)) {
            ESP_LOGI(TAG, "Display timeout reached, turning off screen");
            display_on(false);
            return;
        }
    }

    if (GLOBAL_STATE->SELF_TEST_MODULE.is_active) {
        screen_show(SCR_SELF_TEST);
        SelfTestModule * self_test = &GLOBAL_STATE->SELF_TEST_MODULE;
        if (self_test->message) {
            lv_label_set_text(self_test_message_label, self_test->message);
        }
        if (self_test->is_finished) {
            if (self_test->result) {
                lv_label_set_text(self_test_result_label, self_test->result);
            }
            lv_obj_remove_flag(self_test_finished_label, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    SystemModule * module = &GLOBAL_STATE->SYSTEM_MODULE;

    if (module->overheat_mode) {
        char buf[32];
        snprintf(buf, sizeof(buf), "IP: %s", module->ip_addr_str);
        if (strcmp(buf, lv_label_get_text(ui_lbOHIP)) != 0) {
            lv_label_set_text(ui_lbOHIP, buf);
        }
        screen_show(SCR_OVERHEAT);
        return;
    }

    if (module->ap_enabled) {
        if (strcmp(module->ap_ssid, lv_label_get_text(ui_lbSetupSSID)) != 0) {
            lv_label_set_text(ui_lbSetupSSID, module->ap_ssid);
        }
        screen_show(SCR_SETUP);
        return;
    }

    current_screen_counter++;

    if (current_screen < SCR_LOGO) {
        screen_show(SCR_LOGO);
        return;
    }

    if (current_screen == SCR_LOGO) {
        if (LOGO_DELAY_COUNT > current_screen_counter) {
            return;
        }
        screen_show(SCR_CAROUSEL_START);
        return;
    }

    PowerManagementModule * power_management = &GLOBAL_STATE->POWER_MANAGEMENT_MODULE;

    /* Mining stats */
    char hr[16];
    lv_label_set_text(ui_lbMiningHashrate, hashToStr(hr, sizeof(hr), module->current_hashrate));

    char nwTra[12];
    countToStr(nwTra, sizeof(nwTra), GLOBAL_STATE->network_nonce_diff, false);
    if (strcmp(lv_label_get_text(ui_lbMiningTarget), nwTra) != 0) {
        lv_label_set_text(ui_lbMiningTarget, nwTra);
    }

    if (strcmp(lv_label_get_text(ui_lbMiningBD), module->best_session_diff_string) != 0) {
        lv_label_set_text(ui_lbMiningBD, module->best_session_diff_string);
    }

    char an[8];
    char rn[8];
    lv_label_set_text_fmt(ui_lbMiningAR, "%s/%s",
                          countToStr(an, sizeof(an), module->shares_accepted, true),
                          countToStr(rn, sizeof(rn), module->shares_rejected, true));
    lv_label_set_text_fmt(ui_lbBlockFound, "%d", module->block_found);

    /* Device info (EMA-smoothed & refreshed every 2s for readability) */
    static bool di_ema_init = false;
    static float ema_vin = 0, ema_vout = 0, ema_pwr = 0, ema_iout = 0, ema_temp = 0, ema_fan = 0;
    static uint8_t di_refresh_ticks = 0;

    float raw_vin  = power_management->voltage / 1000.0f;
    float raw_vout = power_management->core_voltage / 1000.0f;
    float raw_pwr  = power_management->power;
    float raw_iout = power_management->current / 1000.0f;
    float raw_temp = power_management->chip_temp_avg;
    float raw_fan  = power_management->fan_perc;

    if (!di_ema_init && raw_vin > 0.0f) {
        ema_vin  = raw_vin;
        ema_vout = raw_vout;
        ema_pwr  = raw_pwr;
        ema_iout = raw_iout;
        ema_temp = raw_temp;
        ema_fan  = raw_fan;
        di_ema_init = true;
    } else if (di_ema_init) {
        const float alpha = 0.25f;
        ema_vin  += alpha * (raw_vin  - ema_vin);
        ema_vout += alpha * (raw_vout - ema_vout);
        ema_pwr  += alpha * (raw_pwr  - ema_pwr);
        ema_iout += alpha * (raw_iout - ema_iout);
        if (raw_temp > 0.0f) {
            ema_temp = (ema_temp > 0.0f) ? (ema_temp + alpha * (raw_temp - ema_temp)) : raw_temp;
        }
        ema_fan  += alpha * (raw_fan  - ema_fan);
    }

    if (di_refresh_ticks == 0 || current_screen_counter <= 1) {
        lv_label_set_text_fmt(ui_lbDIVin, "%.1fV", di_ema_init ? ema_vin : raw_vin);
        lv_label_set_text_fmt(ui_lbDIVout, "%.2fV", di_ema_init ? ema_vout : raw_vout);
        lv_label_set_text_fmt(ui_lbDIPwr, "%.1fW", di_ema_init ? ema_pwr : raw_pwr);
        lv_label_set_text_fmt(ui_lbDIIout, "%.1fA", di_ema_init ? ema_iout : raw_iout);
        lv_label_set_text_fmt(ui_lbDITemp, "%.1fC", di_ema_init ? ema_temp : raw_temp);
        lv_label_set_text_fmt(ui_lbDIFanPerc, "%.1f%%", di_ema_init ? ema_fan : raw_fan);
    }
    di_refresh_ticks = (di_refresh_ticks + 1) % 4;

    /* Network info */
    uint16_t active_idx = module->is_using_fallback ? module->secondary_pool_index : module->primary_pool_index;
    const char * pool_url = module->pools[active_idx].url ? module->pools[active_idx].url : "";
    const char * pool_user = module->pools[active_idx].user ? module->pools[active_idx].user : "";

    if (strcmp(lv_label_get_text(ui_lbNWPool), pool_url) != 0) {
        lv_label_set_text(ui_lbNWPool, pool_url);
    }
    if (module->ssid && strcmp(lv_label_get_text(ui_lbNWSSID), module->ssid) != 0) {
        lv_label_set_text(ui_lbNWSSID, module->ssid);
    }
    if (strcmp(lv_label_get_text(ui_lbNWIP), module->ip_addr_str) != 0) {
        lv_label_set_text(ui_lbNWIP, module->ip_addr_str);
    }
    if (strcmp(lv_label_get_text(ui_lbNWAddr), pool_user) != 0) {
        lv_label_set_text(ui_lbNWAddr, pool_user);
    }

    if (!nvs_config_get_bool(NVS_CONFIG_DISPLAY_AUTOSCROLL) || CAROUSEL_DELAY_COUNT > current_screen_counter) {
        return;
    }
    screen_show(current_screen == SCR_CAROUSEL_END ? SCR_CAROUSEL_START : (screen_t)(current_screen + 1));
}

void screen_button_press(void)
{
    if (!display_is_on()) {
        display_on(true);
        return;
    }
    if (current_screen >= SCR_CAROUSEL_START) {
        screen_show(current_screen == SCR_CAROUSEL_END ? SCR_CAROUSEL_START : (screen_t)(current_screen + 1));
    }
}

esp_err_t screen_start(GlobalState * global_state)
{
    GLOBAL_STATE = global_state;

    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    if (GLOBAL_STATE->SYSTEM_MODULE.is_screen_active && lvgl_port_lock(0)) {
        SystemModule * module = &GLOBAL_STATE->SYSTEM_MODULE;

        screens[SCR_SELF_TEST] = create_scr_self_test();
        screens[SCR_OVERHEAT] = create_scr_overheat(module);
        screens[SCR_SETUP] = create_scr_setup(module);
        screens[SCR_LOGO] = create_scr_logo();
        screens[SCR_MINING_STAT] = create_scr_mining_stat(module);
        screens[SCR_DEVICE_INFO] = create_scr_device_info();
        screens[SCR_NETWORK] = create_scr_network_info();

        lv_timer_create(screen_update_cb, SCREEN_UPDATE_MS, NULL);
        lvgl_port_unlock();
    }

    return ESP_OK;
}
