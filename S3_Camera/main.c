// Распиновка проекта (дверь):
// GPIO 1, 2  — зарезервировано: сканер отпечатков (UART RX/TX)
// GPIO 21    — кнопка звонка (на GND, подтяжка вверх, конденсатор 100 нФ)
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "esp_http_server.h"
#include "esp_camera.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "driver/gpio.h"
#include "esp_http_client.h"

// Пины камеры
#define CAM_PIN_PWDN    -1
#define CAM_PIN_RESET   -1
#define CAM_PIN_XCLK    15
#define CAM_PIN_SIOD    4
#define CAM_PIN_SIOC    5
#define CAM_PIN_D7      16
#define CAM_PIN_D6      17
#define CAM_PIN_D5      18
#define CAM_PIN_D4      12
#define CAM_PIN_D3      10
#define CAM_PIN_D2      8
#define CAM_PIN_D1      9
#define CAM_PIN_D0      11
#define CAM_PIN_VSYNC   6
#define CAM_PIN_HREF    7
#define CAM_PIN_PCLK    13

// Пины для SD-карты
#define SD_PIN_CLK      39
#define SD_PIN_CMD      38
#define SD_PIN_D0       40
// Пин кнопки звонка
#define DOORBELL_GPIO     GPIO_NUM_21
#define P4_DOORBELL_URL   "http://192.168.4.3/doorbell"   // ← впиши IP твоего P4

static const char *TAG = "CAM";

// ДВА сервера: порт 80 — короткие запросы (страница, /photo для малины и телефона),
// порт 81 — /stream (MJPEG-поток для монитора P4). Каждый httpd живёт в своём
// отдельном потоке, поэтому поток на 81-м никогда не блокирует /photo на 80-м.
static httpd_handle_t short_httpd = NULL;
static httpd_handle_t stream_httpd = NULL;

#define SHORT_PORT         80
#define STREAM_PORT        81
#define WATCHDOG_PERIOD_MS 30000
#define WATCHDOG_MAX_FAILS 3

static const char STREAM_BOUNDARY[] = "--123456789000000000000987654321";

static camera_config_t camera_config = {
    .pin_pwdn = CAM_PIN_PWDN,
    .pin_reset = CAM_PIN_RESET,
    .pin_xclk = CAM_PIN_XCLK,
    .pin_sccb_sda = CAM_PIN_SIOD,
    .pin_sccb_scl = CAM_PIN_SIOC,
    .pin_d7 = CAM_PIN_D7,
    .pin_d6 = CAM_PIN_D6,
    .pin_d5 = CAM_PIN_D5,
    .pin_d4 = CAM_PIN_D4,
    .pin_d3 = CAM_PIN_D3,
    .pin_d2 = CAM_PIN_D2,
    .pin_d1 = CAM_PIN_D1,
    .pin_d0 = CAM_PIN_D0,
    .pin_vsync = CAM_PIN_VSYNC,
    .pin_href = CAM_PIN_HREF,
    .pin_pclk = CAM_PIN_PCLK,
    .xclk_freq_hz = 10000000,
    .ledc_timer = LEDC_TIMER_0,
    .ledc_channel = LEDC_CHANNEL_0,
    .pixel_format = PIXFORMAT_JPEG,
    .frame_size = FRAMESIZE_VGA,
    .jpeg_quality = 12,
    .fb_count = 2,
    .grab_mode = CAMERA_GRAB_LATEST,
    .fb_location = CAMERA_FB_IN_PSRAM,
};

// --- Монтирование SD-карты ---
static esp_err_t mount_sdcard(void) {
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024
    };
    sdmmc_card_t *card;
    const char mount_point[] = "/sdcard";

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;

    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 1;
    slot_config.clk = SD_PIN_CLK;
    slot_config.cmd = SD_PIN_CMD;
    slot_config.d0  = SD_PIN_D0;

    ESP_LOGI(TAG, "Mounting filesystem...");
    esp_err_t ret = esp_vfs_fat_sdmmc_mount(mount_point, &host, &slot_config, &mount_config, &card);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount filesystem: %s", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "SD Card mounted successfully");
    sdmmc_card_print_info(stdout, card);
    return ESP_OK;
}

// --- Инициализация и перезапуск камеры ---
static esp_err_t init_camera(void) {
    esp_err_t err = esp_camera_init(&camera_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera init failed with error 0x%x", err);
        return err;
    }
    ESP_LOGI(TAG, "Камера инициализирована");
    return ESP_OK;
}

static void reinit_camera(void) {
    ESP_LOGW(TAG, "Перезапускаю камеру...");
    esp_camera_deinit();
    vTaskDelay(pdMS_TO_TICKS(500));
    if (init_camera() == ESP_OK) {
        ESP_LOGI(TAG, "Камера перезапущена успешно");
    } else {
        ESP_LOGE(TAG, "Камера НЕ восстановилась");
    }
}

// --- Обработчик MJPEG потока (порт 81) ---
// Живёт в СВОЁМ сервере: соединение держится сколь угодно долго,
// при этом порт 80 (/photo, страница) работает параллельно без задержек.
static esp_err_t stream_handler(httpd_req_t *req) {
    char part_buf[128];
    int fails = 0;

    esp_err_t res = httpd_resp_set_type(req, "multipart/x-mixed-replace;boundary=123456789000000000000987654321");
    if (res != ESP_OK) return res;

    while (true) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            fails++;
            ESP_LOGW(TAG, "Кадр не получен (%d подряд)", fails);
            if (fails >= 3) {
                reinit_camera();
                fails = 0;
            }
            if (fails > 30) { // 30 подряд — камера мертва, прекращаем поток
                ESP_LOGE(TAG, "Камера не оживает, закрываю поток");
                return ESP_FAIL;
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        fails = 0;

        size_t hlen = snprintf(part_buf, sizeof(part_buf),
            "%s\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
            STREAM_BOUNDARY, fb->len);
        res = httpd_resp_send_chunk(req, part_buf, hlen);
        if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);
        if (res == ESP_OK) {
            size_t elen = snprintf(part_buf, sizeof(part_buf), "\r\n%s\r\n", STREAM_BOUNDARY);
            res = httpd_resp_send_chunk(req, part_buf, elen);
        }
        esp_camera_fb_return(fb);
        vTaskDelay(pdMS_TO_TICKS(50));
        if (res != ESP_OK) break;
    }
    return res;
}

// --- Главная страница (порт 80) ---
// Поллинг одиночных кадров /photo: короткие запросы раз в секунду,
// сервер освобождается сразу после каждого — малина и телефон
// не блокируют друг друга.
static esp_err_t index_handler(httpd_req_t *req) {
    const char* html =
        "<!DOCTYPE html><html><head>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Камера</title>"
        "<style>body{margin:0;background:#000;text-align:center}"
        "img{max-width:100%;height:auto}</style>"
        "</head><body>"
        "<img id='cam' src='/photo'>"
        "<script>"
        "setInterval(function(){"
        "document.getElementById('cam').src='/photo?'+Date.now();"
        "},1000);"
        "</script></body></html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// --- Обработчик одиночного снимка (порт 80) ---
static esp_err_t photo_handler(httpd_req_t *req) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        ESP_LOGW(TAG, "Кадр не получен — перезапускаю камеру");
        reinit_camera();
        vTaskDelay(pdMS_TO_TICKS(200));
        fb = esp_camera_fb_get();
        if (!fb) {
            ESP_LOGE(TAG, "Камера не дала кадр даже после перезапуска");
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
    }
    size_t len = fb->len;
    uint8_t *buf = (uint8_t *)fb->buf;
    httpd_resp_set_type(req, "image/jpeg");
    esp_err_t res = httpd_resp_send(req, (const char *)buf, len);
    esp_camera_fb_return(fb);
    ESP_LOGI(TAG, "Отправлен снимок: %u байт", (unsigned)len);
    return res;
}

// --- Проверка: слушает ли сервер свой порт ---
static bool http_server_alive(uint16_t port) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return false;

    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0) fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr("192.168.4.2");

    int r = connect(sock, (struct sockaddr *)&addr, sizeof(addr));
    bool ok = (r == 0);
    if (!ok && errno == EINPROGRESS) {
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(sock, &wset);
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        if (select(sock + 1, NULL, &wset, NULL, &tv) > 0) {
            int err = 0;
            socklen_t len = sizeof(err);
            getsockopt(sock, SOL_SOCKET, SO_ERROR, &err, &len);
            ok = (err == 0);
        }
    }
    close(sock);
    return ok;
}

// --- Запуск веб-серверов (два инстанса httpd) ---
// ВАЖНО: у каждого инстанса httpd, помимо рабочего порта, есть СЛУЖЕБНЫЙ
// контрольный порт (ctrl_port). По умолчанию он одинаков (32768), поэтому
// второму серверу задаём свой — иначе bind падает с errno 112 (address in use).
static void start_camera_server(void) {
    if (short_httpd == NULL) {
        httpd_config_t cfg80 = HTTPD_DEFAULT_CONFIG();
        cfg80.server_port = SHORT_PORT;
        cfg80.ctrl_port = 32768;
        cfg80.lru_purge_enable = true;

        httpd_uri_t index_uri = { .uri = "/", .method = HTTP_GET, .handler = index_handler, .user_ctx = NULL };
        httpd_uri_t photo_uri = { .uri = "/photo", .method = HTTP_GET, .handler = photo_handler, .user_ctx = NULL };

        esp_err_t err = httpd_start(&short_httpd, &cfg80);
        if (err != ESP_OK) {
            short_httpd = NULL;
            ESP_LOGE(TAG, "httpd_start (порт 80) ОШИБКА: %s (0x%x)", esp_err_to_name(err), err);
        } else {
            if (httpd_register_uri_handler(short_httpd, &index_uri) != ESP_OK)
                ESP_LOGE(TAG, "Не зарегистрирован /");
            if (httpd_register_uri_handler(short_httpd, &photo_uri) != ESP_OK)
                ESP_LOGE(TAG, "Не зарегистрирован /photo");
            ESP_LOGI(TAG, "HTTP-сервер: порт %d — страница и /photo", SHORT_PORT);
        }
    }

    if (stream_httpd == NULL) {
        httpd_config_t cfg81 = HTTPD_DEFAULT_CONFIG();
        cfg81.server_port = STREAM_PORT;
        cfg81.ctrl_port = 32769; // свой контрольный порт — иначе конфликт с сервером 80
        cfg81.lru_purge_enable = true;
        cfg81.stack_size = 8192; // запас под длинные чанки потока

        httpd_uri_t stream_uri = { .uri = "/stream", .method = HTTP_GET, .handler = stream_handler, .user_ctx = NULL };

        esp_err_t err = httpd_start(&stream_httpd, &cfg81);
        if (err != ESP_OK) {
            stream_httpd = NULL;
            ESP_LOGE(TAG, "httpd_start (порт 81) ОШИБКА: %s (0x%x)", esp_err_to_name(err), err);
        } else {
            if (httpd_register_uri_handler(stream_httpd, &stream_uri) != ESP_OK)
                ESP_LOGE(TAG, "Не зарегистрирован /stream");
            ESP_LOGI(TAG, "HTTP-сервер: порт %d — /stream для монитора", STREAM_PORT);
        }
    }
}

// --- Сторож ---
static void watchdog_task(void *arg) {
    int fails = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(WATCHDOG_PERIOD_MS));

        bool ok80 = http_server_alive(SHORT_PORT);
        bool ok81 = http_server_alive(STREAM_PORT);

        if (ok80 && ok81) {
            fails = 0;
            ESP_LOGI(TAG, "Watchdog: оба сервера отвечают");
            continue;
        }

        fails++;
        ESP_LOGW(TAG, "Watchdog: порт80=%s, порт81=%s (%d/%d)",
                 ok80 ? "OK" : "НЕТ", ok81 ? "OK" : "НЕТ", fails, WATCHDOG_MAX_FAILS);

        if (short_httpd != NULL) {
            httpd_stop(short_httpd);
            short_httpd = NULL;
        }
        if (stream_httpd != NULL) {
            httpd_stop(stream_httpd);
            stream_httpd = NULL;
        }
        start_camera_server();

        if (http_server_alive(SHORT_PORT) && http_server_alive(STREAM_PORT)) {
            ESP_LOGI(TAG, "Watchdog: серверы перезапущены успешно");
            fails = 0;
        } else if (fails >= WATCHDOG_MAX_FAILS) {
            ESP_LOGE(TAG, "Watchdog: сервер не поднимается, перезагрузка платы");
            esp_restart();
        }
    }
}

static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG, "Reconnecting to WiFi...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
    }
}
static void doorbell_task(void *pv) {
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << DOORBELL_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);

    bool sent = false;
    int stable = 0;

    while (1) {
        if (gpio_get_level(DOORBELL_GPIO) == 0) { // Нажата (замкнута на GND)
            if (++stable >= 3 && !sent) {         // 60 мс debounce
                sent = true;
                ESP_LOGI("BELL", "Doorbell pressed! Отправляем на P4...");
                esp_http_client_config_t cfg = { .url = P4_DOORBELL_URL, .timeout_ms = 2000 };
                esp_http_client_handle_t c = esp_http_client_init(&cfg);
                if (c) {
                    esp_http_client_perform(c);
                    esp_http_client_cleanup(c);
                }
            }
        } else {
            stable = 0;
            sent = false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    mount_sdcard();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    // Статический IP
    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta_netif) {
        esp_netif_ip_info_t ip_info;
        ip_info.ip.addr = esp_ip4addr_aton("192.168.4.2");
        ip_info.gw.addr = esp_ip4addr_aton("192.168.4.1");
        ip_info.netmask.addr = esp_ip4addr_aton("255.255.255.0");
        esp_netif_dhcpc_stop(sta_netif);
        esp_netif_set_ip_info(sta_netif, &ip_info);
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = "Doorbell_Home",
            .password = "password123",
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);

    // Камера
    if (init_camera() != ESP_OK) {
        ESP_LOGE(TAG, "Камера не поднялась при старте — дальше смысла нет");
        return;
    }

    start_camera_server();
    vTaskDelay(pdMS_TO_TICKS(500));
    ESP_LOGI(TAG, "Проверка порта 80: %s", http_server_alive(SHORT_PORT) ? "OK" : "НЕ ОТВЕЧАЕТ!");
    ESP_LOGI(TAG, "Проверка порта 81: %s", http_server_alive(STREAM_PORT) ? "OK" : "НЕ ОТВЕЧАЕТ!");

    xTaskCreate(watchdog_task, "http_watchdog", 4096, NULL, 5, NULL);

    ESP_LOGI(TAG, "Camera server started. Page: http://192.168.4.2/ (поллинг /photo), stream: http://192.168.4.2:81/stream");
    xTaskCreate(doorbell_task, "doorbell_task", 4096, NULL, 5, NULL);
}
