#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <stdlib.h>
#include <dirent.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_random.h"
#include "esp_vfs.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_http_client.h"
#include "jpeg_decoder.h"
#include "esp_codec_dev.h"
#include "bsp/esp-bsp.h"
#include "bsp/display.h"
#include "lvgl.h"
#include "mp3dec.h"
#include "esp_sntp.h"
#include "esp_crt_bundle.h"

#define RELAY_GPIO GPIO_NUM_20
LV_FONT_DECLARE(font_ru_24);
LV_FONT_DECLARE(font_clock);

#define SLIDE_COUNT_MAX 5
static uint8_t *slide_data[SLIDE_COUNT_MAX] = {0};
static int slide_count = 0;
static int current_slide = 0;
static lv_obj_t *slide_img = NULL;
static lv_timer_t *slideshow_timer = NULL;
static lv_img_dsc_t slide_img_dsc;

static int swipe_start_x = -1;
static int swipe_start_y = -1;
static int64_t swipe_start_t = 0;
#define SWIPE_THRESHOLD  200
#define SWIPE_TIME_LIMIT 500

static void write_log(const char *msg);
static lv_timer_t *clock_timer = NULL;
static lv_obj_t *clock_label = NULL;
static lv_obj_t *date_label = NULL;
static lv_coord_t clock_pos_x = 300;
static lv_coord_t clock_pos_y = 200;

static lv_obj_t *video_canvas = NULL;
static lv_obj_t *status_label = NULL;
static uint8_t *out_buf = NULL;
static uint8_t *snapshot_jpeg_buf = NULL;
static size_t snapshot_jpeg_size = 0;
static int face_counter = 1;
static volatile bool is_video_active = false;
static char gallery_files[20][64];
static int gallery_count = 0;
static int gallery_index = 0;

static lv_timer_t *idle_timer = NULL;
#define IDLE_TIMEOUT_MS 60000

static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

/* === РАДИО: состояние === */
static bool s_radio_playing = false;
static volatile uint32_t s_radio_gen = 0;
static int s_current_station = -1;

/* === ГРОМКОСТЬ === */
static int s_volume = 70;
static volatile bool s_ptt_active = false;
static TaskHandle_t ptt_task_handle = NULL;
/* === МЕЛОДИЯ ВЫЗОВА === */
#define MAX_RINGTONES 40
static char s_ringtone[64] = "ring1.wav";
static char s_ringtones[MAX_RINGTONES][64];
static int  s_ringtone_count = 0;
static esp_codec_dev_handle_t s_wav_codec = NULL;
static int  s_melody_page = 0;
static esp_codec_dev_handle_t s_active_codec = NULL;
static lv_obj_t *s_vol_percent_label = NULL;

static const char *s_station_names[] = {
    "Русское Радио",
    "Шансон",
    "Наше Радио",
    "Вести FM",
    "Радио MV",
};
static const char *s_station_urls[] = {
    "http://23.105.238.4/rusradio128.mp3",
    "http://5.101.51.219:8041/chanson256.mp3",
    "https://nashe1.hostingradio.ru/nashe-128.mp3",
    "https://icecast-vgtrk.cdnvideo.ru/vestifm_mp3_192kbps",
    "http://radiomv.hostingradio.ru/radiomv128.mp3",
};
#define STATION_COUNT 5

typedef struct {
    int idx;
    uint32_t gen;
} radio_start_args_t;
static lv_obj_t* create_transparent_btn(lv_obj_t *parent, const char *text, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, lv_event_cb_t cb);
static void snap_btn_cb(lv_event_t *e);
static void save_photo_cb(lv_event_t *e);
static void retake_photo_cb(lv_event_t *e);
static void show_main_screen(lv_event_t *e);
static void show_call_screen(lv_event_t *e);
static void show_config_screen(lv_event_t *e);
static void show_melody_screen(lv_event_t *e);
static void show_radio_screen(lv_event_t *e);
static void reset_idle_timer(void);
static void video_stream_task(void *pvParameters);
static void show_preview_screen(lv_event_t *e);
static void show_preview_screen(lv_event_t *e) {
    is_video_active = false;
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x101820), 0);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "ПРОВЕРЬТЕ ФОТО");
    lv_obj_set_style_text_font(title, &font_ru_24, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 10);

    video_canvas = lv_canvas_create(scr);
    lv_obj_set_pos(video_canvas, 192, 60);
    lv_canvas_set_buffer(video_canvas, out_buf, 640, 480, LV_IMG_CF_TRUE_COLOR);

    lv_obj_t *btn_save = create_transparent_btn(scr, "ОСТАВИТЬ", 200, 550, 250, 50, NULL);
    lv_obj_set_style_border_color(btn_save, lv_color_hex(0x00FF00), 0);
    lv_obj_add_event_cb(btn_save, save_photo_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_retake = create_transparent_btn(scr, "ПЕРЕСНЯТЬ", 574, 550, 250, 50, NULL);
    lv_obj_set_style_border_color(btn_retake, lv_color_hex(0xFFAA00), 0);
    lv_obj_add_event_cb(btn_retake, retake_photo_cb, LV_EVENT_CLICKED, NULL);
}

static void snap_btn_cb(lv_event_t *e) {
    write_log("Запрос фото с S3");
    ESP_LOGI("CAM", "Останавливаем видео для снимка...");
    
    is_video_active = false;
    vTaskDelay(pdMS_TO_TICKS(2000));
    
    esp_http_client_config_t cfg = { .url = "http://192.168.4.2/photo", .timeout_ms = 15000 };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    
    if (!client || esp_http_client_open(client, 0) != ESP_OK) {
        ESP_LOGE("CAM", "Нет связи с камерой");
        is_video_active = true;
        return;
    }
    
    int content_length = esp_http_client_fetch_headers(client);
    if (content_length <= 0) {
        ESP_LOGE("CAM", "Пустой ответ");
        esp_http_client_close(client); esp_http_client_cleanup(client);
        is_video_active = true;
        return;
    }
    
    if (snapshot_jpeg_buf) heap_caps_free(snapshot_jpeg_buf);
    snapshot_jpeg_buf = heap_caps_malloc(content_length, MALLOC_CAP_SPIRAM);
    
    int total = 0, read_len;
    while (total < content_length) {
        read_len = esp_http_client_read(client, (char*)snapshot_jpeg_buf + total, content_length - total);
        if (read_len <= 0) break;
        total += read_len;
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    
    if (total != content_length) {
        is_video_active = true;
        return;
    }
    snapshot_jpeg_size = total;
    
    char filename[32];
    snprintf(filename, sizeof(filename), "/sdcard/face_%d.jpg", face_counter);
    
    FILE *f = fopen(filename, "wb");
    if (f) {
        fwrite(snapshot_jpeg_buf, 1, snapshot_jpeg_size, f);
        fclose(f);
        ESP_LOGI("CAM", "УСПЕХ! Сохранено: %s", filename);
        face_counter++;
    } else {
        ESP_LOGE("CAM", "ОШИБКА: Не могу создать %s (Код: %d)", filename, errno);
    }
    
    bsp_display_lock(0);
    esp_jpeg_image_cfg_t jpeg_cfg = {
        .indata = snapshot_jpeg_buf, .indata_size = snapshot_jpeg_size,
        .outbuf = out_buf, .outbuf_size = 640 * 480 * 2,
        .out_format = JPEG_IMAGE_FORMAT_RGB565, .out_scale = JPEG_IMAGE_SCALE_0,
        .flags = { .swap_color_bytes = 0 },
    };
    esp_jpeg_image_output_t img_info;
    esp_jpeg_decode(&jpeg_cfg, &img_info);
    show_preview_screen(NULL);
    bsp_display_unlock();
}


static void snap_btn_cb(lv_event_t *e);
static void save_photo_cb(lv_event_t *e);
static void retake_photo_cb(lv_event_t *e);
static void radio_task(void *pv);
static void radio_btn_cb(lv_event_t *e);
static void stop_radio(void);
static void show_gallery_screen(lv_event_t *e);
static void gallery_prev_cb(lv_event_t *e);
static void gallery_next_cb(lv_event_t *e);
static void gallery_delete_cb(lv_event_t *e);
static void mic_echo_task(void *pv);
static void ptt_btn_cb(lv_event_t *e);
static void stop_radio(void);

static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI("WIFI", "IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void write_log(const char *msg) {
    time_t now; struct tm timeinfo; time(&now); localtime_r(&now, &timeinfo);
    FILE *f = fopen("/sdcard/doorbell.log", "a");
    if (f) {
        fprintf(f, "[%02d.%02d.%04d %02d:%02d:%02d] %s\n",
                timeinfo.tm_mday, timeinfo.tm_mon + 1, timeinfo.tm_year + 1900,
                timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec, msg);
        fclose(f);
    }
}

static esp_err_t mount_sdcard(void) {
    sd_pwr_ctrl_ldo_config_t ldo = { .ldo_chan_id = 4 };
    sd_pwr_ctrl_handle_t handle = NULL;
    esp_err_t ret = sd_pwr_ctrl_new_on_chip_ldo(&ldo, &handle);
    if (ret != ESP_OK) return ret;
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.pwr_ctrl_handle = handle;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4; slot.clk = GPIO_NUM_43; slot.cmd = GPIO_NUM_44;
    slot.d0 = GPIO_NUM_39; slot.d1 = GPIO_NUM_40; slot.d2 = GPIO_NUM_41; slot.d3 = GPIO_NUM_42;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    esp_vfs_fat_sdmmc_mount_config_t mnt = { .format_if_mount_failed = false, .max_files = 5, .allocation_unit_size = 16 * 1024 };
    sdmmc_card_t *card;
    return esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mnt, &card);
}

static void load_slides(void) {
    DIR *dir = opendir("/sdcard/images");
    if (!dir) return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && slide_count < SLIDE_COUNT_MAX) {
        if (!strstr(ent->d_name, ".rgb") && !strstr(ent->d_name, ".RGB")) continue;
        char path[64];
        snprintf(path, sizeof(path), "/sdcard/images/%s", ent->d_name);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        uint32_t sz = 1024 * 600 * 2;
        uint8_t *buf = (uint8_t*)heap_caps_aligned_alloc(16, sz, MALLOC_CAP_SPIRAM);
        if (!buf) { fclose(f); continue; }
        if (fread(buf, 1, sz, f) == sz) {
            slide_data[slide_count++] = buf;
        } else {
            heap_caps_free(buf);
        }
        fclose(f);
    }
    closedir(dir);
    if (slide_count > 0) {
        slide_img_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
        slide_img_dsc.header.w = 1024;
        slide_img_dsc.header.h = 600;
        slide_img_dsc.data_size = 1024 * 600 * 2;
        slide_img_dsc.data = slide_data[0];
    }
}

static void next_slide_cb(lv_timer_t *t) {
    if (slide_count == 0 || !slide_img) return;
    current_slide = (current_slide + 1) % slide_count;
    slide_img_dsc.data = slide_data[current_slide];
    lv_obj_invalidate(slide_img);
}

static void idle_timeout_cb(lv_timer_t *t) {
    bsp_display_lock(0);
    show_main_screen(NULL);
    bsp_display_unlock();
    idle_timer = NULL;
}

static void reset_idle_timer(void) {
    if (idle_timer) { lv_timer_del(idle_timer); idle_timer = NULL; }
    idle_timer = lv_timer_create(idle_timeout_cb, IDLE_TIMEOUT_MS, NULL);
    lv_timer_set_repeat_count(idle_timer, 1);
}

static void swipe_handler(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_event_get_indev(e);
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (code == LV_EVENT_PRESSING) {
        if (swipe_start_x < 0) { swipe_start_x = p.x; swipe_start_y = p.y; swipe_start_t = lv_tick_get(); }
    } else if (code == LV_EVENT_RELEASED) {
        if (swipe_start_x >= 0) {
            int dx = p.x - swipe_start_x;
            int dy = p.y - swipe_start_y;
            int64_t dt = lv_tick_get() - swipe_start_t;
            if (dt < SWIPE_TIME_LIMIT && abs(dx) > SWIPE_THRESHOLD && abs(dx) > abs(dy) * 2) {
                reset_idle_timer();
                if (dx > 0) show_main_screen(NULL); else show_call_screen(NULL);
            }
            swipe_start_x = -1;
        }
    } else if (code == LV_EVENT_CLICKED) { swipe_start_x = -1; }
}

static void add_swipe_detector(lv_obj_t *scr) {
    lv_obj_t *overlay = lv_obj_create(scr);
    lv_obj_set_size(overlay, 1024, 600);
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_clear_flag(overlay, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(overlay, swipe_handler, LV_EVENT_ALL, NULL);
    lv_obj_move_to_index(overlay, 0);
}

static void update_clock_cb(lv_timer_t *timer) {
    time_t now; struct tm timeinfo; time(&now); localtime_r(&now, &timeinfo);
    if (clock_label) lv_label_set_text_fmt(clock_label, "%02d:%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
    if (date_label) lv_label_set_text_fmt(date_label, "%02d.%02d.%04d", timeinfo.tm_mday, timeinfo.tm_mon + 1, timeinfo.tm_year + 1900);
    static int cnt = 0; cnt++;
    if (cnt >= 10) {
        cnt = 0;
        lv_coord_t w = lv_obj_get_width(lv_scr_act());
        lv_coord_t h = lv_obj_get_height(lv_scr_act());
        lv_coord_t cw = lv_obj_get_width(clock_label);
        lv_coord_t mx = w - cw - 30, my = h - 180 - 20;
        if (mx < 20) mx = 20;
        if (my < 20) my = 20;
        clock_pos_x = lv_rand(20, mx);
        clock_pos_y = lv_rand(20, my);
        lv_obj_set_pos(clock_label, clock_pos_x, clock_pos_y);
        if (date_label) lv_obj_set_pos(date_label, clock_pos_x + 120, clock_pos_y + 130);
    }
}

static void create_clock(lv_obj_t *scr) {
    clock_label = lv_label_create(scr);
    lv_obj_set_style_text_font(clock_label, &font_clock, 0);
    lv_obj_set_style_text_color(clock_label, lv_color_white(), 0);
    lv_obj_set_pos(clock_label, clock_pos_x, clock_pos_y);
    lv_obj_add_flag(clock_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(clock_label, show_call_screen, LV_EVENT_CLICKED, NULL);
    date_label = lv_label_create(scr);
    lv_obj_set_style_text_font(date_label, &font_ru_24, 0);
    lv_obj_set_style_text_color(date_label, lv_color_hex(0xAAAAAA), 0);
    lv_obj_set_pos(date_label, clock_pos_x + 120, clock_pos_y + 130);
    clock_timer = lv_timer_create(update_clock_cb, 1000, NULL);
    update_clock_cb(clock_timer);
}

static lv_obj_t* create_transparent_btn(lv_obj_t *parent, const char *text, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, lv_event_cb_t cb) {
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn, 2, 0);
    lv_obj_set_style_border_color(btn, lv_color_white(), 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_60, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x00AAFF), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, lv_color_hex(0x00AAFF), LV_STATE_PRESSED);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &font_ru_24, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_center(label);
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

static lv_obj_t* create_stop_btn(lv_obj_t *parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h, lv_event_cb_t cb) {
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn, 2, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(0xFF4444), 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_60, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0xFF0000), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, lv_color_hex(0xFF0000), LV_STATE_PRESSED);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, "СТОП");
    lv_obj_set_style_text_font(label, &font_ru_24, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_center(label);
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

static void open_btn_cb(lv_event_t *e) {
    write_log("Открытие двери");
    gpio_set_level(RELAY_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(RELAY_GPIO, 0);
    reset_idle_timer();
}
static void answer_btn_cb(lv_event_t *e) { reset_idle_timer(); }
static void save_photo_cb(lv_event_t *e) {
    ESP_LOGI("CAM", "Фото оставлено.");
    if (snapshot_jpeg_buf) { heap_caps_free(snapshot_jpeg_buf); snapshot_jpeg_buf = NULL; }
    show_call_screen(NULL);
}

static void retake_photo_cb(lv_event_t *e) {
    ESP_LOGI("CAM", "Переснимаем...");
    if (snapshot_jpeg_buf) { heap_caps_free(snapshot_jpeg_buf); snapshot_jpeg_buf = NULL; }
    snap_btn_cb(NULL); 
}

static void reject_btn_cb(lv_event_t *e) { reset_idle_timer(); show_main_screen(NULL); }
static void call_btn_cb(lv_event_t *e) { reset_idle_timer(); show_call_screen(NULL); }
static void config_btn_cb(lv_event_t *e) { reset_idle_timer(); show_config_screen(NULL); }

static void brightness_slider_cb(lv_event_t *e) {
    lv_obj_t *slider = lv_event_get_target(e);
    int val = lv_slider_get_value(slider);
    bsp_display_brightness_set(val);
}

static void volume_slider_cb(lv_event_t *e) {
    lv_obj_t *slider = lv_event_get_target(e);
    int val = lv_slider_get_value(slider);
    s_volume = val;
    if (s_active_codec) {
        esp_codec_dev_set_out_vol(s_active_codec, val);
    }
    if (s_vol_percent_label) {
        lv_label_set_text_fmt(s_vol_percent_label, "%d%%", val);
    }
    nvs_handle_t h;
    if (nvs_open("storage", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "volume", val);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void scan_ringtones(void) {
    s_ringtone_count = 0;
    DIR *dir = opendir("/sdcard/sounds");
    if (!dir) {
        ESP_LOGW("RING", "No /sdcard/sounds folder");
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && s_ringtone_count < MAX_RINGTONES) {
        const char *n = ent->d_name;
        int len = strlen(n);
        if (len < 5) continue;
        if (strcasecmp(n + len - 4, ".wav") != 0) continue;
        strncpy(s_ringtones[s_ringtone_count], n, 63);
        s_ringtones[s_ringtone_count][63] = 0;
        s_ringtone_count++;
    }
    closedir(dir);
    ESP_LOGI("RING", "Found %d melodies", s_ringtone_count);
}

static bool play_wav(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { ESP_LOGE("WAV", "Open failed: %s", path); return false; }
    uint8_t hdr[44];
    if (fread(hdr, 1, 44, f) != 44) { fclose(f); return false; }
    if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        ESP_LOGE("WAV", "Not WAV");
        fclose(f); return false;
    }
    uint16_t channels = hdr[22] | (hdr[23] << 8);
    uint32_t rate     = hdr[24] | (hdr[25] << 8) | (hdr[26] << 16) | ((uint32_t)hdr[27] << 24);
    uint16_t bits     = hdr[34] | (hdr[35] << 8);
    ESP_LOGI("WAV", "%s: %u Hz, %u ch, %u bits", path, rate, channels, bits);

    if (!s_wav_codec) {
        s_wav_codec = bsp_audio_codec_speaker_init();
        if (!s_wav_codec) { ESP_LOGE("WAV", "No codec"); fclose(f); return false; }
    }

    esp_codec_dev_sample_info_t fs = { .sample_rate = rate, .channel = channels, .bits_per_sample = 16 };
    esp_codec_dev_open(s_wav_codec, &fs);
    esp_codec_dev_set_out_vol(s_wav_codec, s_volume);

    uint8_t buf[2048];
    size_t n;
    if (bits == 8) {
        int16_t out[2048];
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
            int samples = (int)n;
            for (int i = 0; i < samples; i++) {
                out[i] = (int16_t)(((int)buf[i] - 128) << 8);
            }
            esp_codec_dev_write(s_wav_codec, out, samples * sizeof(int16_t));
        }
    } else {
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
            esp_codec_dev_write(s_wav_codec, buf, n);
        }
    }
    esp_codec_dev_close(s_wav_codec);
    fclose(f);
    return true;
}

static void melody_btn_cb(lv_event_t *e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_ringtone_count) return;

    if (s_radio_playing) {
        stop_radio();
        s_current_station = -1;
        for (int i = 0; i < 50 && s_active_codec != NULL; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
   }

    strncpy(s_ringtone, s_ringtones[idx], sizeof(s_ringtone) - 1);
    s_ringtone[sizeof(s_ringtone) - 1] = 0;

    nvs_handle_t h;
    if (nvs_open("storage", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "ringtone", s_ringtone);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI("RING", "Selected: %s", s_ringtone);

    char path[96];
    snprintf(path, sizeof(path), "/sdcard/sounds/%s", s_ringtone);
    play_wav(path);

    show_melody_screen(NULL);
}

static void melody_prev_page_cb(lv_event_t *e) {
    if (s_melody_page > 0) { s_melody_page--; show_melody_screen(NULL); }
}
static void melody_next_page_cb(lv_event_t *e) {
    s_melody_page++; show_melody_screen(NULL);
}
static void melody_delete_cb(lv_event_t *e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_ringtone_count) return;

    char path[96];
    snprintf(path, sizeof(path), "/sdcard/sounds/%s", s_ringtones[idx]);
    if (remove(path) == 0) {
        ESP_LOGI("RING", "Deleted: %s", path);
    } else {
        ESP_LOGE("RING", "Delete failed: %s", path);
    }

    if (strcmp(s_ringtones[idx], s_ringtone) == 0) {
        strcpy(s_ringtone, "ring1.wav");
        nvs_handle_t h;
        if (nvs_open("storage", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, "ringtone", s_ringtone);
            nvs_commit(h);
            nvs_close(h);
        }
    }
    show_melody_screen(NULL);
}

static void show_melody_screen(lv_event_t *e) {
    is_video_active = false;
    if (idle_timer) { lv_timer_del(idle_timer); idle_timer = NULL; }
    scan_ringtones();
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    video_canvas = NULL;
    status_label = NULL;
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x101820), 0);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "МЕЛОДИЯ ВЫЗОВА");
    lv_obj_set_style_text_font(title, &font_ru_24, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 20);

    if (s_ringtone_count == 0) {
        lv_obj_t *lbl = lv_label_create(scr);
        lv_label_set_text(lbl, "Нет файлов в /sdcard/sounds/\nКладите .wav (PCM 16-bit)");
        lv_obj_set_style_text_font(lbl, &font_ru_24, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xFF6666), 0);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
    } else {
        int total_pages = (s_ringtone_count + 5) / 6;
        if (s_melody_page >= total_pages) s_melody_page = total_pages - 1;
        if (s_melody_page < 0) s_melody_page = 0;

        int start = s_melody_page * 6;
        int end = start + 6;
        if (end > s_ringtone_count) end = s_ringtone_count;

        for (int i = start; i < end; i++) {
            int row = i - start;
            bool selected = (strcmp(s_ringtones[i], s_ringtone) == 0);

            lv_obj_t *btn = lv_btn_create(scr);
            lv_obj_set_size(btn, 620, 60);
            lv_obj_set_pos(btn, 100, 80 + row * 65);
            lv_obj_set_style_bg_color(btn, selected ? lv_color_hex(0x28A745) : lv_color_hex(0x1E508A), 0);
            lv_obj_set_style_radius(btn, 10, 0);
            lv_obj_t *lbl = lv_label_create(btn);
            lv_label_set_text(lbl, s_ringtones[i]);
            lv_obj_set_style_text_font(lbl, &font_ru_24, 0);
            lv_obj_center(lbl);
            lv_obj_add_event_cb(btn, melody_btn_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);

            lv_obj_t *del = lv_btn_create(scr);
            lv_obj_set_size(del, 70, 60);
            lv_obj_set_pos(del, 730, 80 + row * 65);
            lv_obj_set_style_bg_color(del, lv_color_hex(0xCC0000), 0);
            lv_obj_set_style_radius(del, 10, 0);
            lv_obj_t *xl = lv_label_create(del);
            lv_label_set_text(xl, "X");
            lv_obj_set_style_text_color(xl, lv_color_white(), 0);
            lv_obj_center(xl);
            lv_obj_add_event_cb(del, melody_delete_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
        }

        if (s_melody_page > 0) {
            lv_obj_t *prev = lv_btn_create(scr);
            lv_obj_set_size(prev, 150, 45);
            lv_obj_set_pos(prev, 100, 470);
            lv_obj_set_style_bg_color(prev, lv_color_hex(0x1E508A), 0);
            lv_obj_t *pl = lv_label_create(prev);
            lv_label_set_text_fmt(pl, "< %d/%d", s_melody_page, total_pages);
            lv_obj_set_style_text_color(pl, lv_color_white(), 0);
            lv_obj_center(pl);
            lv_obj_add_event_cb(prev, melody_prev_page_cb, LV_EVENT_CLICKED, NULL);
        }
        if (s_melody_page < total_pages - 1) {
            lv_obj_t *next = lv_btn_create(scr);
            lv_obj_set_size(next, 150, 45);
            lv_obj_set_pos(next, 570, 470);
            lv_obj_set_style_bg_color(next, lv_color_hex(0x1E508A), 0);
            lv_obj_t *nl = lv_label_create(next);
            lv_label_set_text_fmt(nl, "%d/%d >", s_melody_page + 2, total_pages);
            lv_obj_set_style_text_color(nl, lv_color_white(), 0);
            lv_obj_center(nl);
            lv_obj_add_event_cb(next, melody_next_page_cb, LV_EVENT_CLICKED, NULL);
        }
    }

    lv_obj_t *btn_back = create_transparent_btn(scr, "НАЗАД", 410, 500, 200, 65, NULL);
    lv_obj_add_event_cb(btn_back, show_config_screen, LV_EVENT_CLICKED, NULL);
    reset_idle_timer();
}
static void mic_echo_task(void *pv) {
    ESP_LOGI("PTT", "Mic/Spk init...");
    esp_codec_dev_handle_t codec = bsp_audio_codec_speaker_init();
    esp_codec_dev_sample_info_t fs = { .sample_rate = 16000, .channel = 1, .bits_per_sample = 16 };
    esp_codec_dev_open(codec, &fs);
    esp_codec_dev_set_out_vol(codec, s_volume);

    int16_t *buf = heap_caps_malloc(1024 * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI("PTT", "Started speaking...");

    while (s_ptt_active) {
        int ret = esp_codec_dev_read(codec, buf, 1024 * sizeof(int16_t));
        if (ret == 0) {
            esp_codec_dev_write(codec, buf, 1024 * sizeof(int16_t));
        }
    }

    ESP_LOGI("PTT", "Stopped speaking.");
    esp_codec_dev_close(codec);
    heap_caps_free(buf);
    ptt_task_handle = NULL;
    vTaskDelete(NULL);
}

static void ptt_btn_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_PRESSED) {
        if (ptt_task_handle != NULL) return;
        if (s_radio_playing) {
            stop_radio();
            s_current_station = -1;
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        s_ptt_active = true;
        xTaskCreate(mic_echo_task, "ptt_task", 4096, NULL, 8, &ptt_task_handle);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_ptt_active = false;
    }
}

static void show_config_screen(lv_event_t *e) {
    s_vol_percent_label = NULL;
    is_video_active = false;
    if (clock_timer) { lv_timer_del(clock_timer); clock_timer = NULL; }
    if (idle_timer) { lv_timer_del(idle_timer); idle_timer = NULL; }
    if (slideshow_timer) { lv_timer_del(slideshow_timer); slideshow_timer = NULL; }
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    video_canvas = NULL;
    status_label = NULL;
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x101820), 0);
    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "НАСТРОЙКИ");
    lv_obj_set_style_text_font(title, &font_ru_24, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 20);

    lv_obj_t *lbl = lv_label_create(scr);
    lv_label_set_text(lbl, "Яркость:");
    lv_obj_set_style_text_font(lbl, &font_ru_24, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_set_pos(lbl, 100, 100);
    lv_obj_t *slider = lv_slider_create(scr);
    lv_obj_set_width(slider, 400);
    lv_obj_set_pos(slider, 100, 145);
    lv_slider_set_range(slider, 10, 100);
    lv_slider_set_value(slider, 100, LV_ANIM_OFF);
    lv_obj_add_event_cb(slider, brightness_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *lblv = lv_label_create(scr);
    lv_label_set_text(lblv, "Громкость:");
    lv_obj_set_style_text_font(lblv, &font_ru_24, 0);
    lv_obj_set_style_text_color(lblv, lv_color_white(), 0);
    lv_obj_set_pos(lblv, 100, 210);
    lv_obj_t *sliderv = lv_slider_create(scr);
    lv_obj_set_width(sliderv, 400);
    lv_obj_set_pos(sliderv, 100, 255);
    lv_slider_set_range(sliderv, 0, 100);
    lv_slider_set_value(sliderv, s_volume, LV_ANIM_OFF);
    lv_obj_add_event_cb(sliderv, volume_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *wifi = lv_label_create(scr);
    lv_label_set_text(wifi, "Сеть: Doorbell_Home\nПароль: password123");
    lv_obj_set_style_text_font(wifi, &font_ru_24, 0);
    lv_obj_set_style_text_color(wifi, lv_color_hex(0xAAAAAA), 0);
    lv_obj_set_pos(wifi, 100, 340);
    lv_obj_t *btn_ptt = create_transparent_btn(scr, "ГОВОРИТЬ", 350, 380, 300, 70, NULL);
    lv_obj_set_style_border_color(btn_ptt, lv_color_hex(0xFFAA00), 0);
    lv_obj_set_style_border_width(btn_ptt, 3, 0);
    lv_obj_add_event_cb(btn_ptt, ptt_btn_cb, LV_EVENT_ALL, NULL);
    lv_obj_t *btn_melody = create_transparent_btn(scr, "МЕЛОДИЯ", 200, 480, 220, 70, NULL);
    lv_obj_add_event_cb(btn_melody, show_melody_screen, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn = create_transparent_btn(scr, "НАЗАД", 600, 480, 200, 70, NULL);
    lv_obj_add_event_cb(btn, show_main_screen, LV_EVENT_CLICKED, NULL);
}

static void show_call_screen(lv_event_t *e) {
    s_vol_percent_label = NULL;
    is_video_active = false;
    if (slideshow_timer) { lv_timer_del(slideshow_timer); slideshow_timer = NULL; }
    if (clock_timer) { lv_timer_del(clock_timer); clock_timer = NULL; }
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x101820), 0);
    video_canvas = lv_canvas_create(scr);
    lv_obj_set_pos(video_canvas, 20, 60);
    lv_canvas_set_buffer(video_canvas, out_buf, 640, 480, LV_IMG_CF_TRUE_COLOR);
    lv_obj_set_style_bg_color(video_canvas, lv_color_hex(0x202020), 0);
    lv_obj_set_style_bg_opa(video_canvas, LV_OPA_COVER, 0);
    status_label = lv_label_create(scr);
    lv_label_set_text(status_label, "ОТКРЫТО");
    lv_obj_set_style_text_font(status_label, &font_ru_24, 0);
    lv_obj_set_style_text_color(status_label, lv_color_white(), 0);
    lv_obj_align(status_label, LV_ALIGN_LEFT_MID, 150, -50);
    lv_obj_add_flag(status_label, LV_OBJ_FLAG_HIDDEN);
    create_transparent_btn(scr, "ОТВЕТИТЬ", 720, 50, 280, 90, answer_btn_cb);
    create_transparent_btn(scr, "ОТКРЫТЬ", 720, 170, 280, 90, open_btn_cb);
	 create_transparent_btn(scr, "СНЯТЬ ФОТО", 720, 410, 280, 90, snap_btn_cb);
    lv_obj_t *btn_rej = create_transparent_btn(scr, "ОТКЛОНИТЬ", 720, 290, 280, 90, NULL);
    lv_obj_add_event_cb(btn_rej, reject_btn_cb, LV_EVENT_CLICKED, NULL);
    create_transparent_btn(scr, "КОНФИГ", 790, 500, 140, 60, config_btn_cb);
    is_video_active = true;
    add_swipe_detector(scr);
    reset_idle_timer();
}
static void scan_gallery(void) {
    gallery_count = 0;
    DIR *dir = opendir("/sdcard");
    if (!dir) return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && gallery_count < 20) {
        int len = strlen(ent->d_name);
        if (len > 4 && (strcasecmp(ent->d_name + len - 4, ".jpg") == 0)) {
            strncpy(gallery_files[gallery_count], ent->d_name, 63);
            gallery_files[gallery_count][63] = 0;
            gallery_count++;
        }
    }
    closedir(dir);
}

static void gallery_prev_cb(lv_event_t *e) {
    if (gallery_count == 0) return;
    gallery_index--;
    if (gallery_index < 0) gallery_index = gallery_count - 1;
    show_gallery_screen(NULL);
}

static void gallery_next_cb(lv_event_t *e) {
    if (gallery_count == 0) return;
    gallery_index++;
    if (gallery_index >= gallery_count) gallery_index = 0;
    show_gallery_screen(NULL);
}

static void gallery_delete_cb(lv_event_t *e) {
    if (gallery_count == 0) return;
    char path[96];
    snprintf(path, sizeof(path), "/sdcard/%s", gallery_files[gallery_index]);
    remove(path);
    gallery_index = 0;
    show_gallery_screen(NULL);
}

static void show_gallery_screen(lv_event_t *e) {
    is_video_active = false;
    if (slideshow_timer) { lv_timer_del(slideshow_timer); slideshow_timer = NULL; }
    if (clock_timer) { lv_timer_del(clock_timer); clock_timer = NULL; }
    if (idle_timer) { lv_timer_del(idle_timer); idle_timer = NULL; }

    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    video_canvas = NULL;
    status_label = NULL;
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x101820), 0);

    scan_gallery();

    if (gallery_count == 0) {
        lv_obj_t *lbl = lv_label_create(scr);
        lv_label_set_text(lbl, "Фотографий нет :(");
        lv_obj_set_style_text_font(lbl, &font_ru_24, 0);
        lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
        lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
    } else {
        if (gallery_index >= gallery_count) gallery_index = 0;
        
        char path[96];
        snprintf(path, sizeof(path), "/sdcard/%s", gallery_files[gallery_index]);
        
        FILE *f = fopen(path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            uint8_t *jpeg_buf = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
            if (jpeg_buf) {
                fread(jpeg_buf, 1, sz, f);
                bsp_display_lock(0);
                esp_jpeg_image_cfg_t jpeg_cfg = {
                    .indata = jpeg_buf, .indata_size = sz,
                    .outbuf = out_buf, .outbuf_size = 640 * 480 * 2,
                    .out_format = JPEG_IMAGE_FORMAT_RGB565, .out_scale = JPEG_IMAGE_SCALE_0,
                    .flags = { .swap_color_bytes = 0 },
                };
                esp_jpeg_image_output_t img_info;
                esp_jpeg_decode(&jpeg_cfg, &img_info);
                bsp_display_unlock();
                heap_caps_free(jpeg_buf);
            }
            fclose(f);
        }

        video_canvas = lv_canvas_create(scr);
        lv_obj_set_pos(video_canvas, 192, 60);
        lv_canvas_set_buffer(video_canvas, out_buf, 640, 480, LV_IMG_CF_TRUE_COLOR);

        lv_obj_t *title = lv_label_create(scr);
        lv_label_set_text_fmt(title, "ФОТО %d из %d", gallery_index + 1, gallery_count);
        lv_obj_set_style_text_font(title, &font_ru_24, 0);
        lv_obj_set_style_text_color(title, lv_color_white(), 0);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 10);

        create_transparent_btn(scr, "<", 50, 250, 100, 100, gallery_prev_cb);
        create_transparent_btn(scr, ">", 874, 250, 100, 100, gallery_next_cb);
        create_transparent_btn(scr, "УДАЛИТЬ", 50, 500, 150, 60, gallery_delete_cb);
    }

    create_transparent_btn(scr, "НАЗАД", 760, 500, 200, 60, show_main_screen);
}
static void show_main_screen(lv_event_t *e) {
    s_vol_percent_label = NULL;
    is_video_active = false;
    if (slideshow_timer) { lv_timer_del(slideshow_timer); slideshow_timer = NULL; }
    if (clock_timer) { lv_timer_del(clock_timer); clock_timer = NULL; }
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    video_canvas = NULL;
    status_label = NULL;
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x101820), 0);
    if (slide_count > 0) {
        current_slide = 0;
        slide_img = lv_img_create(scr);
        lv_img_set_src(slide_img, &slide_img_dsc);
        lv_obj_set_pos(slide_img, 0, 0);
        lv_obj_set_size(slide_img, 1024, 600);
        lv_obj_t *call_btn = lv_btn_create(scr);
        lv_obj_set_size(call_btn, 90, 90);
        lv_obj_set_pos(call_btn, 920, 490);
        lv_obj_set_style_radius(call_btn, 45, 0);
        lv_obj_set_style_bg_color(call_btn, lv_color_make(0, 150, 0), 0);
        lv_obj_add_event_cb(call_btn, call_btn_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_t *cl = lv_label_create(call_btn);
        lv_label_set_text(cl, LV_SYMBOL_PLAY);
        lv_obj_center(cl);
        if (!s_radio_playing) {
            slideshow_timer = lv_timer_create(next_slide_cb, 4000, NULL);
        }
        clock_pos_x = lv_rand(50, 850); clock_pos_y = lv_rand(50, 500);
        create_clock(scr); add_swipe_detector(scr);
    } else {
        clock_pos_x = lv_rand(50, 850); clock_pos_y = lv_rand(50, 500);
        create_clock(scr); add_swipe_detector(scr);
    }
    lv_obj_t *radio_btn = lv_btn_create(scr);
    lv_obj_set_size(radio_btn, 120, 60);
    lv_obj_set_pos(radio_btn, 20, 20);
    lv_obj_set_style_bg_color(radio_btn, lv_color_make(200, 50, 50), 0);
    lv_obj_add_event_cb(radio_btn, radio_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *rl = lv_label_create(radio_btn);
    lv_label_set_text(rl, "РАДИО");
    lv_obj_set_style_text_font(rl, &font_ru_24, 0);
    lv_obj_center(rl);
	lv_obj_t *gal_btn = lv_btn_create(scr);
    lv_obj_set_size(gal_btn, 150, 60);
    lv_obj_set_pos(gal_btn, 160, 20); // Рядом с кнопкой Радио
    lv_obj_set_style_bg_color(gal_btn, lv_color_make(50, 50, 200), 0); // Синяя
    lv_obj_add_event_cb(gal_btn, show_gallery_screen, LV_EVENT_CLICKED, NULL);
    lv_obj_t *gl = lv_label_create(gal_btn);
    lv_label_set_text(gl, "ГАЛЕРЕЯ");
    lv_obj_set_style_text_font(gl, &font_ru_24, 0);
    lv_obj_center(gl);

    if (s_radio_playing && s_current_station >= 0 && s_current_station < STATION_COUNT) {
        lv_obj_t *pill = lv_label_create(scr);
        lv_label_set_text_fmt(pill, LV_SYMBOL_AUDIO " %s", s_station_names[s_current_station]);
        lv_obj_set_style_text_font(pill, &font_ru_24, 0);
        lv_obj_set_style_text_color(pill, lv_color_hex(0x28A745), 0);
        lv_obj_set_pos(pill, 160, 30);
    }
    reset_idle_timer();
}

static void stop_radio(void) {
    s_radio_gen++;
    s_radio_playing = false;
}

static void station_btn_cb(lv_event_t *e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    stop_radio();
    s_current_station = idx;
    show_radio_screen(NULL);

    radio_start_args_t *args = heap_caps_malloc(sizeof(radio_start_args_t), MALLOC_CAP_INTERNAL);
    if (!args) { ESP_LOGE("RADIO", "malloc args failed"); return; }
    args->idx = idx;
    args->gen = s_radio_gen;
    if (xTaskCreate(radio_task, "radio_task", 16384, args, 8, NULL) != pdPASS) {
        ESP_LOGE("RADIO", "xTaskCreate failed");
        heap_caps_free(args);
    }
}

static void stop_btn_cb(lv_event_t *e) {
    stop_radio();
    s_current_station = -1;
    show_radio_screen(NULL);
}

static void show_radio_screen(lv_event_t *e) {
    s_vol_percent_label = NULL;
    is_video_active = false;
    if (slideshow_timer) { lv_timer_del(slideshow_timer); slideshow_timer = NULL; }
    if (clock_timer) { lv_timer_del(clock_timer); clock_timer = NULL; }
    if (idle_timer) { lv_timer_del(idle_timer); idle_timer = NULL; }
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    video_canvas = NULL;
    status_label = NULL;

    lv_obj_set_style_bg_color(scr, lv_color_hex(0x101820), 0);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "РАДИО");
    lv_obj_set_style_text_font(title, &font_ru_24, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_set_pos(title, 480, 20);

    for (int i = 0; i < STATION_COUNT; i++) {
        lv_obj_t *btn = lv_btn_create(scr);
        lv_obj_set_size(btn, 600, 65);
        lv_obj_set_pos(btn, 212, 85 + i * 75);
        lv_obj_set_style_bg_color(btn, (i == s_current_station) ? lv_color_hex(0x28A745) : lv_color_hex(0x1E508A), 0);
        lv_obj_set_style_radius(btn, 10, 0);
        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, s_station_names[i]);
        lv_obj_set_style_text_font(lbl, &font_ru_24, 0);
        lv_obj_center(lbl);
        lv_obj_add_event_cb(btn, station_btn_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
    }

    lv_obj_t *vol_lbl = lv_label_create(scr);
    lv_label_set_text(vol_lbl, "ЗВУК");
    lv_obj_set_style_text_font(vol_lbl, &font_ru_24, 0);
    lv_obj_set_style_text_color(vol_lbl, lv_color_white(), 0);
    lv_obj_set_size(vol_lbl, 212, 30);
    lv_obj_set_pos(vol_lbl, 812, 20);
    lv_obj_set_style_text_align(vol_lbl, LV_TEXT_ALIGN_CENTER, 0);

    s_vol_percent_label = lv_label_create(scr);
    lv_label_set_text_fmt(s_vol_percent_label, "%d%%", s_volume);
    lv_obj_set_style_text_font(s_vol_percent_label, &font_ru_24, 0);
    lv_obj_set_style_text_color(s_vol_percent_label, lv_color_hex(0x00AAFF), 0);
    lv_obj_set_size(s_vol_percent_label, 212, 30);
    lv_obj_set_pos(s_vol_percent_label, 812, 60);
    lv_obj_set_style_text_align(s_vol_percent_label, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *vol_slider = lv_slider_create(scr);
    lv_obj_set_size(vol_slider, 50, 340);
    lv_obj_set_pos(vol_slider, 893, 110);
    lv_slider_set_range(vol_slider, 0, 100);
    lv_slider_set_value(vol_slider, s_volume, LV_ANIM_OFF);
    lv_obj_add_event_cb(vol_slider, volume_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *btn_stop = create_stop_btn(scr, 212, 500, 200, 65, NULL);
    lv_obj_add_event_cb(btn_stop, stop_btn_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_back = create_transparent_btn(scr, "НАЗАД", 612, 500, 200, 65, NULL);
    lv_obj_add_event_cb(btn_back, show_main_screen, LV_EVENT_CLICKED, NULL);

    reset_idle_timer();
}

static void radio_btn_cb(lv_event_t *e) {
    reset_idle_timer();
    show_radio_screen(NULL);
}

typedef struct {
    uint8_t *buf;
    int buf_size;
    volatile int read_pos;
    volatile int write_pos;
    SemaphoreHandle_t mutex;
    volatile bool producer_done;
    volatile bool stop;
    esp_http_client_handle_t client;
    uint32_t gen;
} radio_ctx_t;

static void radio_producer_task(void *pv) {
    radio_ctx_t *ctx = (radio_ctx_t *)pv;
    uint8_t *temp = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    if (!temp) {
        ESP_LOGE("RADIO", "Producer: temp alloc failed");
        ctx->producer_done = true;
        vTaskDelete(NULL);
        return;
    }

    while (ctx->gen == s_radio_gen && !ctx->stop) {
        xSemaphoreTake(ctx->mutex, portMAX_DELAY);
        int avail = ctx->write_pos - ctx->read_pos;
        int free_space = ctx->buf_size - ctx->write_pos;
        xSemaphoreGive(ctx->mutex);

        if (free_space < 4096 && ctx->read_pos > 0) {
            xSemaphoreTake(ctx->mutex, portMAX_DELAY);
            memmove(ctx->buf, ctx->buf + ctx->read_pos, avail);
            ctx->read_pos = 0;
            ctx->write_pos = avail;
            free_space = ctx->buf_size - ctx->write_pos;
            xSemaphoreGive(ctx->mutex);
        }

        if (free_space < 4096) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        int to_read = free_space > 8192 ? 8192 : free_space;
        int r = esp_http_client_read(ctx->client, (char*)temp, to_read);

        if (ctx->gen != s_radio_gen || ctx->stop) break;

        if (r > 0) {
            xSemaphoreTake(ctx->mutex, portMAX_DELAY);
            memcpy(ctx->buf + ctx->write_pos, temp, r);
            ctx->write_pos += r;
            xSemaphoreGive(ctx->mutex);
        } else if (r == 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
        } else {
            break;
        }
    }

    ctx->producer_done = true;
    heap_caps_free(temp);
    ESP_LOGI("RADIO", "Producer stopped");
    vTaskDelete(NULL);
}

static void radio_task(void *pv) {
    radio_start_args_t *args = (radio_start_args_t *)pv;
    int idx = args->idx;
    uint32_t my_gen = args->gen;
    heap_caps_free(args);

    ESP_LOGI("RADIO", "Station %d: %s (gen %u)", idx, s_station_names[idx], my_gen);
    s_radio_playing = true;

    radio_ctx_t *ctx = heap_caps_malloc(sizeof(radio_ctx_t), MALLOC_CAP_INTERNAL);
    if (!ctx) { ESP_LOGE("RADIO", "ctx alloc failed"); goto fail; }
    memset(ctx, 0, sizeof(radio_ctx_t));
    ctx->buf_size = 262144;
    ctx->buf = heap_caps_malloc(ctx->buf_size, MALLOC_CAP_SPIRAM);
    ctx->mutex = xSemaphoreCreateMutex();
    ctx->gen = my_gen;

    esp_codec_dev_handle_t codec = NULL;
    HMP3Decoder decoder = NULL;
    int16_t *out_buf = NULL;
    bool codec_open = false;
    bool producer_spawned = false;
    int frames = 0;

    if (!ctx->buf || !ctx->mutex) { ESP_LOGE("RADIO", "buf/mutex alloc failed"); goto done; }
    codec = bsp_audio_codec_speaker_init();
    if (!codec) { ESP_LOGE("RADIO", "No codec"); goto done; }
    decoder = MP3InitDecoder();
    if (!decoder) { ESP_LOGE("RADIO", "MP3 init failed"); goto done; }
    out_buf = heap_caps_malloc(2304 * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!out_buf) { ESP_LOGE("RADIO", "out_buf alloc failed"); goto done; }

    esp_http_client_config_t cfg = {
        .url = s_station_urls[idx],
        .timeout_ms = 5000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    ctx->client = esp_http_client_init(&cfg);
    if (!ctx->client || esp_http_client_open(ctx->client, 0) != ESP_OK) {
        ESP_LOGE("RADIO", "HTTP failed");
        goto done;
    }
    esp_http_client_fetch_headers(ctx->client);

    if (xTaskCreate(radio_producer_task, "radio_prod", 8192, ctx, 5, NULL) != pdPASS) {
        ESP_LOGE("RADIO", "Producer spawn failed");
        goto done;
    }
    producer_spawned = true;
 // Пре-буферизация: набираем 64 КБ, прежде чем начать играть
    while (ctx->gen == s_radio_gen) {
        xSemaphoreTake(ctx->mutex, portMAX_DELAY);
        int avail = ctx->write_pos - ctx->read_pos;
        xSemaphoreGive(ctx->mutex);
        if (ctx->producer_done) break;
        if (avail >= 65536) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    int stall_count = 0;
    while (ctx->gen == s_radio_gen) {
        xSemaphoreTake(ctx->mutex, portMAX_DELAY);
        int avail = ctx->write_pos - ctx->read_pos;
        xSemaphoreGive(ctx->mutex);

        if (avail < 16384) {
            if (ctx->producer_done) break;
            vTaskDelay(pdMS_TO_TICKS(10));
            stall_count++;
            if (stall_count > 1000) {
                ESP_LOGW("RADIO", "Consumer stall timeout");
                break;
            }
            continue;
        }
        stall_count = 0;

        xSemaphoreTake(ctx->mutex, portMAX_DELAY);
        uint8_t *in_ptr = ctx->buf + ctx->read_pos;
        int bytes_left = avail;
        int off = MP3FindSyncWord(in_ptr, bytes_left);
        if (off < 0) {
            ctx->read_pos += bytes_left;
            xSemaphoreGive(ctx->mutex);
            continue;
        }
        in_ptr += off;
        bytes_left -= off;
        int err = MP3Decode(decoder, &in_ptr, &bytes_left, out_buf, 0);
        int consumed = avail - bytes_left;
        ctx->read_pos += consumed;
        xSemaphoreGive(ctx->mutex);

        if (err == 0) {
            MP3FrameInfo info;
            MP3GetLastFrameInfo(decoder, &info);
            if (!codec_open) {
                esp_codec_dev_sample_info_t fs = { .sample_rate = info.samprate, .channel = 2, .bits_per_sample = 16 };
                esp_codec_dev_open(codec, &fs);
                esp_codec_dev_set_out_vol(codec, s_volume);
                s_active_codec = codec;
                codec_open = true;
                ESP_LOGI("RADIO", "Playing %d Hz, %d kbps, vol %d%%", info.samprate, info.bitrate, s_volume);
            }
            esp_codec_dev_write(codec, out_buf, info.outputSamps * sizeof(int16_t));
            frames++;
            if (frames % 100 == 0) ESP_LOGI("RADIO", "Frames: %d", frames);
        } else if (err == ERR_MP3_INDATA_UNDERFLOW) {
            vTaskDelay(pdMS_TO_TICKS(5));
        } else {
        }
    }

    ctx->stop = true;
    if (producer_spawned) {
        for (int i = 0; i < 100 && !ctx->producer_done; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

done:
    if (s_active_codec == codec) s_active_codec = NULL;
    if (codec_open) esp_codec_dev_close(codec);
    if (decoder) MP3FreeDecoder(decoder);
    if (out_buf) heap_caps_free(out_buf);

    if (ctx) {
        if (ctx->producer_done) {
            if (ctx->client) { esp_http_client_close(ctx->client); esp_http_client_cleanup(ctx->client); }
            if (ctx->mutex) vSemaphoreDelete(ctx->mutex);
            if (ctx->buf) heap_caps_free(ctx->buf);
            heap_caps_free(ctx);
        } else {
            ESP_LOGE("RADIO", "Producer still running, leaking context");
        }
    }

    if (my_gen == s_radio_gen) s_radio_playing = false;
    ESP_LOGI("RADIO", "Stopped (gen %u, current %u)", my_gen, s_radio_gen);
    vTaskDelete(NULL);
    return;

fail:
    if (my_gen == s_radio_gen) s_radio_playing = false;
    ESP_LOGE("RADIO", "Fatal init error");
    vTaskDelete(NULL);
}

static void video_stream_task(void *pvParameters) {
    esp_http_client_config_t config = { 
        .url = "http://192.168.4.2:81/stream", 
        .timeout_ms = 5000
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    uint8_t *jpeg_buf = heap_caps_malloc(1024 * 100, MALLOC_CAP_SPIRAM);
    uint8_t *stream_buf = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    int stream_len = 0; bool in_jpeg = false; uint8_t last_byte = 0;
    
    while (1) {
        if (!is_video_active) { vTaskDelay(pdMS_TO_TICKS(500)); continue; }
        
        if (esp_http_client_open(client, 0) != ESP_OK) { 
            ESP_LOGE("VIDEO", "Ошибка подключения к потоку камеры!"); 
            vTaskDelay(pdMS_TO_TICKS(2000)); 
            continue; 
        }
        ESP_LOGI("VIDEO", "Подключились к камере, читаем видео...");
        esp_http_client_fetch_headers(client);
        stream_len = 0; in_jpeg = false; last_byte = 0;
        
        while (is_video_active) {
            int read_len = esp_http_client_read(client, (char*)stream_buf, 8192);
            if (read_len == 0) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
            if (read_len < 0) break;
            for (int i = 0; i < read_len; i++) {
                uint8_t b = stream_buf[i];
                if (!in_jpeg) {
                    if (last_byte == 0xFF && b == 0xD8) { in_jpeg = true; jpeg_buf[0] = 0xFF; jpeg_buf[1] = 0xD8; stream_len = 2; }
                } else {
                    jpeg_buf[stream_len++] = b;
                    if (stream_len >= 2 && jpeg_buf[stream_len-2] == 0xFF && jpeg_buf[stream_len-1] == 0xD9) {
                        bsp_display_lock(0);
                        esp_jpeg_image_cfg_t jpeg_cfg = {
                            .indata = jpeg_buf, .indata_size = stream_len, .outbuf = out_buf, .outbuf_size = 640 * 480 * 2,
                            .out_format = JPEG_IMAGE_FORMAT_RGB565, .out_scale = JPEG_IMAGE_SCALE_0,
                            .flags = { .swap_color_bytes = 0 },
                        };
                        esp_jpeg_image_output_t img_info;
                        if (esp_jpeg_decode(&jpeg_cfg, &img_info) == ESP_OK) {
                            if (video_canvas && is_video_active) lv_obj_invalidate(video_canvas);
                        }
                        bsp_display_unlock();
                        in_jpeg = false; stream_len = 0;
                    }
                    if (stream_len >= 1024 * 100) { in_jpeg = false; stream_len = 0; }
                }
                last_byte = b;
            }
        }
        esp_http_client_close(client); vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void restore_call_screen_color_cb(lv_timer_t *t) {
    if (video_canvas) lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0x101820), 0);
    if (status_label) lv_obj_add_flag(status_label, LV_OBJ_FLAG_HIDDEN);
    lv_timer_del(t);
}

static esp_err_t root_get_handler(httpd_req_t *req) {
    const char* html = "<!DOCTYPE html><html><head><meta charset='utf-8'><title>Домофон</title></head><body><h1>Домофон</h1><a href='/open'>ОТКРЫТЬ ДВЕРЬ</a></body></html>";
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t open_get_handler(httpd_req_t *req) {
    write_log("Открытие двери через HTTP");
    gpio_set_level(RELAY_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(RELAY_GPIO, 0);
    httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}



static esp_err_t face_recognized_get_handler(httpd_req_t *req) {
    write_log("Лицо распознано! Дверь открыта.");
    gpio_set_level(RELAY_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(500));
    gpio_set_level(RELAY_GPIO, 0);
    bsp_display_lock(0);
    show_call_screen(NULL);
    if (status_label) {
        lv_label_set_text(status_label, "ОТКРЫТО");
        lv_obj_clear_flag(status_label, LV_OBJ_FLAG_HIDDEN);
    }
    lv_timer_t *timer = lv_timer_create(restore_call_screen_color_cb, 5000, NULL);
    lv_timer_set_repeat_count(timer, 1);
    bsp_display_unlock();
    httpd_resp_send(req, "FACE OK", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}


static esp_err_t set_time_get_handler(httpd_req_t *req) {
    char buf[100]; char date_str[20] = {0}, time_str[20] = {0};
    if (httpd_req_get_url_query_str(req, buf, sizeof(buf)) == ESP_OK) {
        httpd_query_key_value(buf, "date", date_str, sizeof(date_str));
        httpd_query_key_value(buf, "time", time_str, sizeof(time_str));
    }
    httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t logs_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    FILE *f = fopen("/sdcard/doorbell.log", "r");
    if (!f) { httpd_resp_send(req, "Нет логов", HTTPD_RESP_USE_STRLEN); return ESP_OK; }
    char line[128];
    while (fgets(line, sizeof(line), f) != NULL) {
        httpd_resp_send_chunk(req, line, strlen(line));
    }
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}
static void play_doorbell_sound_task(void *pv) {
    // Если играет радио — останавливаем, чтобы не мешало
    if (s_radio_playing) {
        stop_radio();
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    
    char path[96];
    snprintf(path, sizeof(path), "/sdcard/sounds/%s", s_ringtone);
    ESP_LOGI("BELL", "Играем мелодию звонка: %s", path);
    play_wav(path);
    
    vTaskDelete(NULL);
}

static esp_err_t doorbell_get_handler(httpd_req_t *req) {
    write_log("Звонок в дверь!");
    ESP_LOGI("BELL", "Пришел гость, включаем камеру и играем звонок.");
    
    // 1. Останавливаем текущий видеопоток, чтобы освободить процессор для звука
    is_video_active = false;
    vTaskDelay(pdMS_TO_TICKS(200)); 

    // 2. Переключаем экран на видео (он начнет загружаться заново)
    bsp_display_lock(0);
    show_call_screen(NULL);
    bsp_display_unlock();
    
    // 3. Отвечаем камере
    httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
    
    // 4. Запускаем мелодию в фоне с большим стеком (16384)
    xTaskCreate(play_doorbell_sound_task, "doorbell_sound", 16384, NULL, 5, NULL);
    
    return ESP_OK;
}

static void start_webserver(void) {
    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_register_uri_handler(server, &(httpd_uri_t){ .uri = "/", .method = HTTP_GET, .handler = root_get_handler });
        httpd_register_uri_handler(server, &(httpd_uri_t){ .uri = "/open", .method = HTTP_GET, .handler = open_get_handler });
        httpd_register_uri_handler(server, &(httpd_uri_t){ .uri = "/logs", .method = HTTP_GET, .handler = logs_get_handler });
        httpd_register_uri_handler(server, &(httpd_uri_t){ .uri = "/face_recognized", .method = HTTP_GET, .handler = face_recognized_get_handler });
        httpd_register_uri_handler(server, &(httpd_uri_t){ .uri = "/set_time", .method = HTTP_GET, .handler = set_time_get_handler });
        httpd_register_uri_handler(server, &(httpd_uri_t){ .uri = "/doorbell", .method = HTTP_GET, .handler = doorbell_get_handler });
    }
}

static void wifi_init_sta(void) {
    s_wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    // Клиент точки доступа малины: малина .1, камера .2, монитор .3
    wifi_config_t sta = {
        .sta = {
            .ssid = "Doorbell_Home",
            .password = "password123",
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    ESP_ERROR_CHECK(esp_wifi_start());

    // Статический IP вместо DHCP
    ESP_ERROR_CHECK(esp_netif_dhcpc_stop(sta_netif));
    esp_netif_ip_info_t ip_info = { 0 };
    ip_info.ip.addr = ipaddr_addr("192.168.4.3");
    ip_info.gw.addr = ipaddr_addr("192.168.4.1");
    ip_info.netmask.addr = ipaddr_addr("255.255.255.0");
    ESP_ERROR_CHECK(esp_netif_set_ip_info(sta_netif, &ip_info));
    ESP_LOGI("WIFI", "Static IP set: 192.168.4.3");
    // Явно задаём DNS: основной — малина (dnsmasq), запасной — Google
    esp_netif_dns_info_t dns_main = {0};
    dns_main.ip.u_addr.ip4.addr = ipaddr_addr("192.168.4.1");
    dns_main.ip.type = ESP_IPADDR_TYPE_V4;
    esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_MAIN, &dns_main);

    esp_netif_dns_info_t dns_backup = {0};
    dns_backup.ip.u_addr.ip4.addr = ipaddr_addr("8.8.8.8");
    dns_backup.ip.type = ESP_IPADDR_TYPE_V4;
    esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_BACKUP, &dns_backup);


    esp_wifi_set_ps(WIFI_PS_NONE);
}

static void sync_time_ntp(void) {
    ESP_LOGI("NTP", "Starting SNTP sync...");
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.google.com");
    esp_sntp_init();

    time_t now = 0;
    struct tm ti = {0};
    for (int i = 0; i < 120; i++) {
        time(&now);
        localtime_r(&now, &ti);
        if (ti.tm_year > (2020 - 1900)) {
            ESP_LOGI("NTP", "Time synced: %04d-%02d-%02d %02d:%02d:%02d",
                     ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday,
                     ti.tm_hour, ti.tm_min, ti.tm_sec);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    ESP_LOGW("NTP", "Sync timeout — using saved time");
}

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    setenv("TZ", "MSK-3", 1);
    tzset();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    nvs_handle_t handle;
    if (nvs_open("storage", NVS_READONLY, &handle) == ESP_OK) {
        uint32_t saved = 0;
        if (nvs_get_u32(handle, "saved_time", &saved) == ESP_OK && saved > 1600000000) {
            time_t t = (time_t)saved;
            struct timeval now = { .tv_sec = t };
            settimeofday(&now, NULL);
        }
        int32_t vol = 0;
        if (nvs_get_i32(handle, "volume", &vol) == ESP_OK && vol >= 0 && vol <= 100) {
            s_volume = (int)vol;
            ESP_LOGI("BOOT", "Loaded volume from NVS: %d%%", s_volume);
        } else {
            ESP_LOGI("BOOT", "No saved volume, using default: %d%%", s_volume);
        }
        char rt[64] = {0};
        size_t rt_len = sizeof(rt);
        if (nvs_get_str(handle, "ringtone", rt, &rt_len) == ESP_OK && rt[0]) {
            strncpy(s_ringtone, rt, sizeof(s_ringtone) - 1);
            ESP_LOGI("BOOT", "Loaded ringtone: %s", s_ringtone);
        } else {
            ESP_LOGI("BOOT", "No saved ringtone, using default: %s", s_ringtone);
        }
        nvs_close(handle);
    }
    gpio_reset_pin(RELAY_GPIO);
    gpio_set_direction(RELAY_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(RELAY_GPIO, 0);
    out_buf = heap_caps_malloc(640 * 480 * 2, MALLOC_CAP_SPIRAM);
    mount_sdcard();
    load_slides();
    wifi_init_sta();
    sync_time_ntp();
    start_webserver();
    bsp_display_cfg_t cfg = {
        .lvgl_port_cfg = { .task_priority = 4, .task_stack = 16384, .task_affinity = 0, .task_max_sleep_ms = 500, .task_stack_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT, .timer_period_ms = 5 },
        .buffer_size = 1024 * 600,
        .double_buffer = true,
        .flags = { .buff_dma = false, .buff_spiram = true, .sw_rotate = false }
    };
    bsp_display_start_with_config(&cfg);
    bsp_display_backlight_on();
    bsp_display_lock(0);
    show_main_screen(NULL);
    bsp_display_unlock();
    xTaskCreate(video_stream_task, "video_task", 8192, NULL, 5, NULL);
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
}