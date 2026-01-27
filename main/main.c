#include <stdio.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "driver/i2c.h"
#include "esp_sleep.h"
#include "driver/rtc_io.h"
#include "esp_timer.h"

static const char *TAG = "NILORE";

// ==================== USER SETTINGS ====================
// IMPORTANT: Replace these with your actual credentials
#define WIFI_SSID       "YOUR_SSID_HERE"
#define WIFI_PASS       "YOUR_PASSWORD_HERE"
#define AIO_USERNAME    "YOUR_ADAFRUIT_USERNAME"
#define AIO_KEY         "YOUR_ADAFRUIT_API_KEY"
#define ADAFRUIT_HOST   "io.adafruit.com"

// AP Mode Configuration (for button press - no internet needed)
#define AP_SSID         "NILORE-WEATHER"
#define AP_PASS         "CHANGE_ME_SECURE_PASS"
#define AP_MAX_CONN     4

// WiFi Credentials Storage
#define MAX_WIFI_CREDENTIALS 10

// BMP280 I2C pins
#define I2C_SDA         21
#define I2C_SCL         22
#define BMP280_ADDR     0x76

// SSD1306 OLED settings
#define OLED_ADDR       0x3C
#define OLED_WIDTH      128
#define OLED_HEIGHT     64

// Deep sleep settings
#define BUTTON_GPIO     32
#define SLEEP_TIME_SEC  (10 * 60)  // 10 minutes in seconds
// =======================================================

static int32_t t_fine;
static uint16_t dig_T1, dig_P1;
static int16_t  dig_T2, dig_T3, dig_P2, dig_P3, dig_P4, dig_P5, dig_P6, dig_P7, dig_P8, dig_P9;
static bool has_internet = false;
static bool wifi_connected = false;

// latest values for web server
static float latest_temp = 0.0f;
static float latest_press = 0.0f;

// Wake-up reason tracking
typedef enum {
    WAKE_UNKNOWN = 0,
    WAKE_TIMER,
    WAKE_BUTTON
} wake_reason_t;

// ========= smoothing buffer for pressure =========
#define AVG_N 5
static float p_buf[AVG_N];
static int   p_idx = 0;
static bool  p_filled = false;

static float smooth_pressure(float new_p)
{
    p_buf[p_idx] = new_p;
    p_idx = (p_idx + 1) % AVG_N;
    if (p_idx == 0) p_filled = true;

    int n = p_filled ? AVG_N : p_idx;
    if (n == 0) return new_p;

    float sum = 0;
    for (int i = 0; i < n; i++) sum += p_buf[i];
    return sum / n;
}

// ========= history buffer (for web graph) =========
#define HIST_SIZE 200   // last 200 samples (~1.1 h at 20 s)
static float hist_temp[HIST_SIZE];
static float hist_press[HIST_SIZE];
static int   hist_idx = 0;
static bool  hist_filled = false;

// ========= NVS storage keys =========
#define NVS_NAMESPACE "weather"
#define NVS_KEY_COUNT "count"
#define NVS_KEY_IDX   "idx"
#define NVS_KEY_TEMP  "temp_%ld"
#define NVS_KEY_PRESS "press_%ld"
#define NVS_KEY_TIME  "time_%ld"
#define MAX_NVS_RECORDS 36  // 36 records = 1 hour at 10 min intervals

/* ==================== NVS DATA LOGGING ==================== */
static void nvs_save_reading(float temp, float press)
{
    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error opening NVS handle: %s", esp_err_to_name(err));
        return;
    }

    // Get current count and index
    int32_t count = 0;
    int32_t idx = 0;
    nvs_get_i32(nvs_handle, NVS_KEY_COUNT, &count);
    nvs_get_i32(nvs_handle, NVS_KEY_IDX, &idx);

    // If we've reached max records (1 hour), reset
    if (count >= MAX_NVS_RECORDS) {
        ESP_LOGI(TAG, "NVS full (1 hour) - resetting");
        nvs_erase_all(nvs_handle);
        count = 0;
        idx = 0;
    }

    // Get current timestamp (seconds since boot)
    uint32_t timestamp = esp_timer_get_time() / 1000000;

    // Save new reading
    char key[16];
    snprintf(key, sizeof(key), NVS_KEY_TEMP, idx);
    nvs_set_i32(nvs_handle, key, (int32_t)(temp * 100));  // Store as int (2 decimals)
    
    snprintf(key, sizeof(key), NVS_KEY_PRESS, idx);
    nvs_set_i32(nvs_handle, key, (int32_t)(press * 10));  // Store as int (1 decimal)
    
    snprintf(key, sizeof(key), NVS_KEY_TIME, idx);
    nvs_set_u32(nvs_handle, key, timestamp);

    // Update count and index
    count++;
    idx = (idx + 1) % MAX_NVS_RECORDS;
    nvs_set_i32(nvs_handle, NVS_KEY_COUNT, count);
    nvs_set_i32(nvs_handle, NVS_KEY_IDX, idx);

    nvs_commit(nvs_handle);
    nvs_close(nvs_handle);

    ESP_LOGI(TAG, "NVS: Saved reading #%ld (Temp: %.2f°C, Press: %.1fhPa)", count, temp, press);
}

static void nvs_load_to_history(void)
{
    nvs_handle_t nvs_handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "NVS empty or not initialized");
        return;
    }

    int32_t count = 0;
    int32_t idx = 0;
    nvs_get_i32(nvs_handle, NVS_KEY_COUNT, &count);
    nvs_get_i32(nvs_handle, NVS_KEY_IDX, &idx);

    if (count == 0) {
        ESP_LOGI(TAG, "No stored readings in NVS");
        nvs_close(nvs_handle);
        return;
    }

    ESP_LOGI(TAG, "Loading %ld readings from NVS to history buffer", count);

    // Load readings into history buffer
    hist_idx = 0;
    hist_filled = false;
    
    int records_to_load = (count < MAX_NVS_RECORDS) ? count : MAX_NVS_RECORDS;
    int32_t start_idx = (idx - records_to_load + MAX_NVS_RECORDS) % MAX_NVS_RECORDS;

    for (int i = 0; i < records_to_load; i++) {
        int32_t nvs_idx = (start_idx + i) % MAX_NVS_RECORDS;
        char key[16];
        int32_t temp_int, press_int;
        
        snprintf(key, sizeof(key), NVS_KEY_TEMP, nvs_idx);
        if (nvs_get_i32(nvs_handle, key, &temp_int) == ESP_OK) {
            hist_temp[hist_idx] = temp_int / 100.0f;
        }
        
        snprintf(key, sizeof(key), NVS_KEY_PRESS, nvs_idx);
        if (nvs_get_i32(nvs_handle, key, &press_int) == ESP_OK) {
            hist_press[hist_idx] = press_int / 10.0f;
            hist_idx++;
            if (hist_idx >= HIST_SIZE) {
                hist_idx = 0;
                hist_filled = true;
                break;
            }
        }
    }

    if (hist_idx >= records_to_load) {
        hist_filled = (hist_idx >= HIST_SIZE);
    }

    nvs_close(nvs_handle);
    ESP_LOGI(TAG, "Loaded %d readings into history buffer", hist_idx);
}

/* ==================== WIFI EVENT HANDLER ==================== */
static void event_handler(void* arg, esp_event_base_t event_base,
                          int32_t event_id, void* event_data)
{
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        has_internet = true;
        wifi_connected = true;
        ESP_LOGI(TAG, "WiFi Connected - IP obtained");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        has_internet = false;
        wifi_connected = false;
        ESP_LOGI(TAG, "WiFi disconnected");
    }
}

/* ==================== BMP280 INIT ==================== */
static void bmp280_init(void)
{
    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = I2C_SDA,
        .scl_io_num = I2C_SCL,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000,
    };
    i2c_param_config(I2C_NUM_0, &conf);
    i2c_driver_install(I2C_NUM_0, conf.mode, 0, 0, 0);

    uint8_t data[24];
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (BMP280_ADDR << 1) | 0x00, true);
    i2c_master_write_byte(cmd, 0x88, true);
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (BMP280_ADDR << 1) | 0x01, true);
    i2c_master_read(cmd, data, 24, I2C_MASTER_LAST_NACK);
    i2c_master_stop(cmd);
    i2c_master_cmd_begin(I2C_NUM_0, cmd, 1000 / portTICK_PERIOD_MS);
    i2c_cmd_link_delete(cmd);

    dig_T1 = data[1] << 8 | data[0];
    dig_T2 = data[3] << 8 | data[2];
    dig_T3 = data[5] << 8 | data[4];
    dig_P1 = data[7] << 8 | data[6];
    dig_P2 = data[9] << 8 | data[8];
    dig_P3 = data[11] << 8 | data[10];
    dig_P4 = data[13] << 8 | data[12];
    dig_P5 = data[15] << 8 | data[14];
    dig_P6 = data[17] << 8 | data[16];
    dig_P7 = data[19] << 8 | data[18];
    dig_P8 = data[21] << 8 | data[20];
    dig_P9 = data[23] << 8 | data[22];

    // normal mode, temp x2, press x16
    cmd = i2c_cmd_link_create();
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (BMP280_ADDR << 1) | 0x00, true);
    i2c_master_write_byte(cmd, 0xF4, true);
    i2c_master_write_byte(cmd, 0x57, true);
    i2c_master_stop(cmd);
    i2c_master_cmd_begin(I2C_NUM_0, cmd, 1000 / portTICK_PERIOD_MS);
    i2c_cmd_link_delete(cmd);

    ESP_LOGI(TAG, "BMP280 initialized");
}

/* ==================== OLED DISPLAY FUNCTIONS ==================== */
static void oled_send_command(uint8_t cmd)
{
    i2c_cmd_handle_t i2c_cmd = i2c_cmd_link_create();
    i2c_master_start(i2c_cmd);
    i2c_master_write_byte(i2c_cmd, (OLED_ADDR << 1) | 0x00, true);
    i2c_master_write_byte(i2c_cmd, 0x00, true);  // command mode
    i2c_master_write_byte(i2c_cmd, cmd, true);
    i2c_master_stop(i2c_cmd);
    i2c_master_cmd_begin(I2C_NUM_0, i2c_cmd, 1000 / portTICK_PERIOD_MS);
    i2c_cmd_link_delete(i2c_cmd);
}

static void oled_send_data(uint8_t *data, size_t len)
{
    i2c_cmd_handle_t i2c_cmd = i2c_cmd_link_create();
    i2c_master_start(i2c_cmd);
    i2c_master_write_byte(i2c_cmd, (OLED_ADDR << 1) | 0x00, true);
    i2c_master_write_byte(i2c_cmd, 0x40, true);  // data mode
    i2c_master_write(i2c_cmd, data, len, true);
    i2c_master_stop(i2c_cmd);
    i2c_master_cmd_begin(I2C_NUM_0, i2c_cmd, 1000 / portTICK_PERIOD_MS);
    i2c_cmd_link_delete(i2c_cmd);
}

static void oled_init(void)
{
    vTaskDelay(pdMS_TO_TICKS(100));
    
    oled_send_command(0xAE);  // display off
    oled_send_command(0xD5);  // set display clock divide
    oled_send_command(0x80);
    oled_send_command(0xA8);  // set multiplex
    oled_send_command(0x3F);
    oled_send_command(0xD3);  // set display offset
    oled_send_command(0x00);
    oled_send_command(0x40);  // set start line
    oled_send_command(0x8D);  // charge pump
    oled_send_command(0x14);
    oled_send_command(0x20);  // memory mode
    oled_send_command(0x00);  // horizontal
    oled_send_command(0xA1);  // segment remap
    oled_send_command(0xC8);  // com scan dec
    oled_send_command(0xDA);  // set com pins
    oled_send_command(0x12);
    oled_send_command(0x81);  // set contrast
    oled_send_command(0xCF);
    oled_send_command(0xD9);  // set precharge
    oled_send_command(0xF1);
    oled_send_command(0xDB);  // set vcom detect
    oled_send_command(0x40);
    oled_send_command(0xA4);  // display all on resume
    oled_send_command(0xA6);  // normal display
    oled_send_command(0xAF);  // display on
    
    ESP_LOGI(TAG, "OLED initialized");
}

static void oled_clear(void)
{
    uint8_t zero[128] = {0};
    for (int page = 0; page < 8; page++) {
        oled_send_command(0xB0 + page);  // set page
        oled_send_command(0x00);         // lower column
        oled_send_command(0x10);         // upper column
        oled_send_data(zero, 128);
    }
}

// Simple 8x8 font (ASCII 32-127)
static const uint8_t font8x8[][8] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, // space
    {0x00, 0x00, 0x5F, 0x00, 0x00, 0x00, 0x00, 0x00}, // !
    {0x00, 0x07, 0x00, 0x07, 0x00, 0x00, 0x00, 0x00}, // "
    {0x14, 0x7F, 0x14, 0x7F, 0x14, 0x00, 0x00, 0x00}, // #
    {0x24, 0x2A, 0x7F, 0x2A, 0x12, 0x00, 0x00, 0x00}, // $
    {0x23, 0x13, 0x08, 0x64, 0x62, 0x00, 0x00, 0x00}, // %
    {0x36, 0x49, 0x56, 0x20, 0x50, 0x00, 0x00, 0x00}, // &
    {0x00, 0x08, 0x07, 0x03, 0x00, 0x00, 0x00, 0x00}, // '
    {0x00, 0x1C, 0x22, 0x41, 0x00, 0x00, 0x00, 0x00}, // (
    {0x00, 0x41, 0x22, 0x1C, 0x00, 0x00, 0x00, 0x00}, // )
    {0x2A, 0x1C, 0x7F, 0x1C, 0x2A, 0x00, 0x00, 0x00}, // *
    {0x08, 0x08, 0x3E, 0x08, 0x08, 0x00, 0x00, 0x00}, // +
    {0x00, 0x80, 0x70, 0x30, 0x00, 0x00, 0x00, 0x00}, // ,
    {0x08, 0x08, 0x08, 0x08, 0x08, 0x00, 0x00, 0x00}, // -
    {0x00, 0x00, 0x60, 0x60, 0x00, 0x00, 0x00, 0x00}, // .
    {0x20, 0x10, 0x08, 0x04, 0x02, 0x00, 0x00, 0x00}, // /
    {0x3E, 0x51, 0x49, 0x45, 0x3E, 0x00, 0x00, 0x00}, // 0
    {0x00, 0x42, 0x7F, 0x40, 0x00, 0x00, 0x00, 0x00}, // 1
    {0x72, 0x49, 0x49, 0x49, 0x46, 0x00, 0x00, 0x00}, // 2
    {0x21, 0x41, 0x49, 0x4D, 0x33, 0x00, 0x00, 0x00}, // 3
    {0x18, 0x14, 0x12, 0x7F, 0x10, 0x00, 0x00, 0x00}, // 4
    {0x27, 0x45, 0x45, 0x45, 0x39, 0x00, 0x00, 0x00}, // 5
    {0x3C, 0x4A, 0x49, 0x49, 0x31, 0x00, 0x00, 0x00}, // 6
    {0x41, 0x21, 0x11, 0x09, 0x07, 0x00, 0x00, 0x00}, // 7
    {0x36, 0x49, 0x49, 0x49, 0x36, 0x00, 0x00, 0x00}, // 8
    {0x46, 0x49, 0x49, 0x29, 0x1E, 0x00, 0x00, 0x00}, // 9
    {0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00}, // :
    {0x00, 0x40, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00}, // ;
    {0x00, 0x08, 0x14, 0x22, 0x41, 0x00, 0x00, 0x00}, // <
    {0x14, 0x14, 0x14, 0x14, 0x14, 0x00, 0x00, 0x00}, // =
    {0x00, 0x41, 0x22, 0x14, 0x08, 0x00, 0x00, 0x00}, // >
    {0x02, 0x01, 0x59, 0x09, 0x06, 0x00, 0x00, 0x00}, // ?
    {0x3E, 0x41, 0x5D, 0x59, 0x4E, 0x00, 0x00, 0x00}, // @
    {0x7C, 0x12, 0x11, 0x12, 0x7C, 0x00, 0x00, 0x00}, // A
    {0x7F, 0x49, 0x49, 0x49, 0x36, 0x00, 0x00, 0x00}, // B
    {0x3E, 0x41, 0x41, 0x41, 0x22, 0x00, 0x00, 0x00}, // C
    {0x7F, 0x41, 0x41, 0x41, 0x3E, 0x00, 0x00, 0x00}, // D
    {0x7F, 0x49, 0x49, 0x49, 0x41, 0x00, 0x00, 0x00}, // E
    {0x7F, 0x09, 0x09, 0x09, 0x01, 0x00, 0x00, 0x00}, // F
    {0x3E, 0x41, 0x41, 0x51, 0x73, 0x00, 0x00, 0x00}, // G
    {0x7F, 0x08, 0x08, 0x08, 0x7F, 0x00, 0x00, 0x00}, // H
    {0x00, 0x41, 0x7F, 0x41, 0x00, 0x00, 0x00, 0x00}, // I
    {0x20, 0x40, 0x41, 0x3F, 0x01, 0x00, 0x00, 0x00}, // J
    {0x7F, 0x08, 0x14, 0x22, 0x41, 0x00, 0x00, 0x00}, // K
    {0x7F, 0x40, 0x40, 0x40, 0x40, 0x00, 0x00, 0x00}, // L
    {0x7F, 0x02, 0x1C, 0x02, 0x7F, 0x00, 0x00, 0x00}, // M
    {0x7F, 0x04, 0x08, 0x10, 0x7F, 0x00, 0x00, 0x00}, // N
    {0x3E, 0x41, 0x41, 0x41, 0x3E, 0x00, 0x00, 0x00}, // O
    {0x7F, 0x09, 0x09, 0x09, 0x06, 0x00, 0x00, 0x00}, // P
    {0x3E, 0x41, 0x51, 0x21, 0x5E, 0x00, 0x00, 0x00}, // Q
    {0x7F, 0x09, 0x19, 0x29, 0x46, 0x00, 0x00, 0x00}, // R
    {0x26, 0x49, 0x49, 0x49, 0x32, 0x00, 0x00, 0x00}, // S
    {0x03, 0x01, 0x7F, 0x01, 0x03, 0x00, 0x00, 0x00}, // T
    {0x3F, 0x40, 0x40, 0x40, 0x3F, 0x00, 0x00, 0x00}, // U
    {0x1F, 0x20, 0x40, 0x20, 0x1F, 0x00, 0x00, 0x00}, // V
    {0x3F, 0x40, 0x38, 0x40, 0x3F, 0x00, 0x00, 0x00}, // W
    {0x63, 0x14, 0x08, 0x14, 0x63, 0x00, 0x00, 0x00}, // X
    {0x03, 0x04, 0x78, 0x04, 0x03, 0x00, 0x00, 0x00}, // Y
    {0x61, 0x59, 0x49, 0x4D, 0x43, 0x00, 0x00, 0x00}, // Z
    {0x00, 0x7F, 0x41, 0x41, 0x41, 0x00, 0x00, 0x00}, // [
    {0x02, 0x04, 0x08, 0x10, 0x20, 0x00, 0x00, 0x00}, // backslash
    {0x00, 0x41, 0x41, 0x41, 0x7F, 0x00, 0x00, 0x00}, // ]
    {0x04, 0x02, 0x01, 0x02, 0x04, 0x00, 0x00, 0x00}, // ^
    {0x40, 0x40, 0x40, 0x40, 0x40, 0x00, 0x00, 0x00}, // _
    {0x00, 0x03, 0x07, 0x08, 0x00, 0x00, 0x00, 0x00}, // `
    {0x20, 0x54, 0x54, 0x78, 0x40, 0x00, 0x00, 0x00}, // a
    {0x7F, 0x28, 0x44, 0x44, 0x38, 0x00, 0x00, 0x00}, // b
    {0x38, 0x44, 0x44, 0x44, 0x28, 0x00, 0x00, 0x00}, // c
    {0x38, 0x44, 0x44, 0x28, 0x7F, 0x00, 0x00, 0x00}, // d
    {0x38, 0x54, 0x54, 0x54, 0x18, 0x00, 0x00, 0x00}, // e
    {0x00, 0x08, 0x7E, 0x09, 0x02, 0x00, 0x00, 0x00}, // f
    {0x18, 0xA4, 0xA4, 0x9C, 0x78, 0x00, 0x00, 0x00}, // g
    {0x7F, 0x08, 0x04, 0x04, 0x78, 0x00, 0x00, 0x00}, // h
    {0x00, 0x44, 0x7D, 0x40, 0x00, 0x00, 0x00, 0x00}, // i
    {0x20, 0x40, 0x40, 0x3D, 0x00, 0x00, 0x00, 0x00}, // j
    {0x7F, 0x10, 0x28, 0x44, 0x00, 0x00, 0x00, 0x00}, // k
    {0x00, 0x41, 0x7F, 0x40, 0x00, 0x00, 0x00, 0x00}, // l
    {0x7C, 0x04, 0x78, 0x04, 0x78, 0x00, 0x00, 0x00}, // m
    {0x7C, 0x08, 0x04, 0x04, 0x78, 0x00, 0x00, 0x00}, // n
    {0x38, 0x44, 0x44, 0x44, 0x38, 0x00, 0x00, 0x00}, // o
    {0xFC, 0x18, 0x24, 0x24, 0x18, 0x00, 0x00, 0x00}, // p
    {0x18, 0x24, 0x24, 0x18, 0xFC, 0x00, 0x00, 0x00}, // q
    {0x7C, 0x08, 0x04, 0x04, 0x08, 0x00, 0x00, 0x00}, // r
    {0x48, 0x54, 0x54, 0x54, 0x24, 0x00, 0x00, 0x00}, // s
    {0x04, 0x04, 0x3F, 0x44, 0x24, 0x00, 0x00, 0x00}, // t
    {0x3C, 0x40, 0x40, 0x20, 0x7C, 0x00, 0x00, 0x00}, // u
    {0x1C, 0x20, 0x40, 0x20, 0x1C, 0x00, 0x00, 0x00}, // v
    {0x3C, 0x40, 0x30, 0x40, 0x3C, 0x00, 0x00, 0x00}, // w
    {0x44, 0x28, 0x10, 0x28, 0x44, 0x00, 0x00, 0x00}, // x
    {0x4C, 0x90, 0x90, 0x90, 0x7C, 0x00, 0x00, 0x00}, // y
    {0x44, 0x64, 0x54, 0x4C, 0x44, 0x00, 0x00, 0x00}, // z
    {0x00, 0x08, 0x36, 0x41, 0x00, 0x00, 0x00, 0x00}, // {
    {0x00, 0x00, 0x77, 0x00, 0x00, 0x00, 0x00, 0x00}, // |
    {0x00, 0x41, 0x36, 0x08, 0x00, 0x00, 0x00, 0x00}, // }
    {0x02, 0x01, 0x02, 0x04, 0x02, 0x00, 0x00, 0x00}, // ~
};

static void oled_draw_char(uint8_t x, uint8_t page, char c)
{
    if (c < 32 || c > 126) c = 32;
    uint8_t index = c - 32;
    
    oled_send_command(0xB0 + page);
    oled_send_command(0x00 + (x & 0x0F));
    oled_send_command(0x10 + ((x >> 4) & 0x0F));
    oled_send_data((uint8_t*)font8x8[index], 8);
}

static void oled_draw_string(uint8_t x, uint8_t page, const char *str)
{
    while (*str && x < OLED_WIDTH) {
        oled_draw_char(x, page, *str);
        x += 8;
        str++;
    }
}

static void oled_update_display(float temp, float press)
{
    char buf[32];
    
    // Clear display
    oled_clear();
    
    // Title
    oled_draw_string(10, 0, "NILORE WEATHER");
    
    // Temperature
    oled_draw_string(5, 3, "Temp:");
    snprintf(buf, sizeof(buf), "%.2f C", temp);
    oled_draw_string(50, 3, buf);
    
    // Pressure
    oled_draw_string(5, 5, "Press:");
    snprintf(buf, sizeof(buf), "%.1f hPa", press);
    oled_draw_string(50, 5, buf);
    
    // Status indicator
    if (has_internet) {
        oled_draw_string(90, 7, "WIFI");
    } else {
        oled_draw_string(90, 7, "----");
    }
}

/* ==================== GET TEMPERATURE ==================== */
static float get_temperature(void)
{
    uint8_t d[3];
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (BMP280_ADDR << 1) | 0x00, true);
    i2c_master_write_byte(cmd, 0xFA, true);
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (BMP280_ADDR << 1) | 0x01, true);
    i2c_master_read(cmd, d, 3, I2C_MASTER_LAST_NACK);
    i2c_master_stop(cmd);
    i2c_master_cmd_begin(I2C_NUM_0, cmd, 1000 / portTICK_PERIOD_MS);
    i2c_cmd_link_delete(cmd);

    int32_t adc_T = (d[0] << 12) | (d[1] << 4) | (d[2] >> 4);

    int32_t var1 = ((((adc_T >> 3) - ((int32_t)dig_T1 << 1))) * ((int32_t)dig_T2)) >> 11;
    int32_t var2 = (((adc_T >> 4) - ((int32_t)dig_T1)) * (((adc_T >> 4) - ((int32_t)dig_T1)) >> 12) * ((int32_t)dig_T3)) >> 14;
    t_fine = var1 + var2;

    int32_t T = (t_fine * 5 + 128) >> 8;
    return T / 100.0f;
}

/* ==================== GET PRESSURE (SEALEVEL-ADJUSTED + SMOOTHED) ==================== */
static float get_pressure_sealevel(void)
{
    uint8_t d[3];
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (BMP280_ADDR << 1) | 0x00, true);
    i2c_master_write_byte(cmd, 0xF7, true);
    i2c_master_start(cmd);
    i2c_master_write_byte(cmd, (BMP280_ADDR << 1) | 0x01, true);
    i2c_master_read(cmd, d, 3, I2C_MASTER_LAST_NACK);
    i2c_master_stop(cmd);
    i2c_master_cmd_begin(I2C_NUM_0, cmd, 1000 / portTICK_PERIOD_MS);
    i2c_cmd_link_delete(cmd);

    int32_t adc_P = (d[0] << 12) | (d[1] << 4) | (d[2] >> 4);

    int64_t var1 = ((int64_t)t_fine) - 128000;
    int64_t var2 = var1 * var1 * (int64_t)dig_P6;
    var2 = var2 + ((var1 * (int64_t)dig_P5) << 17);
    var2 = var2 + (((int64_t)dig_P4) << 35);
    var1 = ((var1 * var1 * (int64_t)dig_P3) >> 8) + ((var1 * (int64_t)dig_P2) << 12);
    var1 = (((((int64_t)1) << 47) + var1)) * ((int64_t)dig_P1) >> 33;

    if (var1 == 0) {
        return 0;
    }

    int64_t p = 1048576 - adc_P;
    p = (((p << 31) - var2) * 3125) / var1;
    var1 = (((int64_t)dig_P9) * (p >> 13) * (p >> 13)) >> 25;
    var2 = (((int64_t)dig_P8) * p) >> 19;
    p = ((p + var1 + var2) >> 8) + (((int64_t)dig_P7) << 4);

    float hPa = p / 25600.0f;
    return hPa / powf(1.0f - (750.0f / 44330.0f), 5.255f);
}

/* ==================== UPLOAD TO ADAFRUIT IO (HTTP) ==================== */
static void upload_data(float temp, float press)
{
    char path[100];
    char payload[64];
    char length_str[10];

    esp_http_client_config_t config = {
        .host = ADAFRUIT_HOST,
        .port = 80,
        .path = "/",
        .timeout_ms = 15000,
    };

    esp_http_client_handle_t client;
    esp_err_t err;
    int status;

    // TEMPERATURE → feed key: temperature
    snprintf(path, sizeof(path), "/api/v2/%s/feeds/temperature/data", AIO_USERNAME);
    snprintf(payload, sizeof(payload), "{\"value\":%.2f}", temp);
    sprintf(length_str, "%d", (int)strlen(payload));

    config.path = path;
    client = esp_http_client_init(&config);
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "X-AIO-Key", AIO_KEY);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Content-Length", length_str);
    esp_http_client_set_post_field(client, payload, strlen(payload));
    err = esp_http_client_perform(client);
    status = esp_http_client_get_status_code(client);
    if (err == ESP_OK && (status == 200 || status == 201)) {
        ESP_LOGI(TAG, "UPLOADED Temp: %.2f °C", temp);
    } else {
        ESP_LOGW(TAG, "Temp upload failed: %s (status: %d)", esp_err_to_name(err), status);
    }
    esp_http_client_cleanup(client);

    // PRESSURE → feed key: preesure
    snprintf(path, sizeof(path), "/api/v2/%s/feeds/preesure/data", AIO_USERNAME);
    snprintf(payload, sizeof(payload), "{\"value\":%.1f}", press);
    sprintf(length_str, "%d", (int)strlen(payload));

    config.path = path;
    client = esp_http_client_init(&config);
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "X-AIO-Key", AIO_KEY);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Content-Length", length_str);
    esp_http_client_set_post_field(client, payload, strlen(payload));
    err = esp_http_client_perform(client);
    status = esp_http_client_get_status_code(client);
    if (err == ESP_OK && (status == 200 || status == 201)) {
        ESP_LOGI(TAG, "UPLOADED Pressure: %.1f hPa", press);
    } else {
        ESP_LOGW(TAG, "Pressure upload failed: %s (status: %d)", esp_err_to_name(err), status);
    }
    esp_http_client_cleanup(client);
}

/* ==================== /data JSON HANDLER (PRESSURE) ==================== */
static esp_err_t data_get_handler(httpd_req_t *req)
{
    // Load latest data from NVS before serving
    nvs_load_to_history();

    char buf[HIST_SIZE * 8];
    int len = 0;

    buf[len++] = '[';

    int n = hist_filled ? HIST_SIZE : hist_idx;
    for (int i = 0; i < n; i++) {
        int idx = hist_filled ? (hist_idx + i) % HIST_SIZE : i;
        len += snprintf(buf + len, sizeof(buf) - len,
                        (i == n - 1) ? "%.2f" : "%.2f,",
                        hist_press[idx]);
        if (len >= (int)sizeof(buf) - 10) break;
    }

    buf[len++] = ']';
    buf[len] = '\0';

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ==================== /temp_data JSON HANDLER (TEMPERATURE) ==================== */
static esp_err_t temp_data_get_handler(httpd_req_t *req)
{
    nvs_load_to_history();

    char buf[HIST_SIZE * 8];
    int len = 0;
    buf[len++] = '[';

    int n = hist_filled ? HIST_SIZE : hist_idx;
    for (int i = 0; i < n; i++) {
        int idx = hist_filled ? (hist_idx + i) % HIST_SIZE : i;
        len += snprintf(buf + len, sizeof(buf) - len,
                        (i == n - 1) ? "%.2f" : "%.2f,",
                        hist_temp[idx]);
        if (len >= (int)sizeof(buf) - 10) break;
    }

    buf[len++] = ']';
    buf[len] = '\0';

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ==================== /clear HANDLER (DELETE ALL NVS DATA) ==================== */
static esp_err_t clear_data_handler(httpd_req_t *req)
{
    nvs_handle_t nvs_handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs_handle) == ESP_OK) {
        nvs_erase_all(nvs_handle);
        nvs_commit(nvs_handle);
        nvs_close(nvs_handle);
        
        // Clear in-memory history
        hist_idx = 0;
        hist_filled = false;
        memset(hist_temp, 0, sizeof(hist_temp));
        memset(hist_press, 0, sizeof(hist_press));
        
        ESP_LOGI(TAG, "All sensor data cleared from NVS");
        httpd_resp_send(req, "OK - Data cleared", 17);
    } else {
        httpd_resp_send(req, "ERROR", 5);
    }
    return ESP_OK;
}

/* ==================== ROOT PAGE WITH DUAL GRAPHS ==================== */
static esp_err_t root_get_handler(httpd_req_t *req)
{
    // Load NVS data first
    nvs_load_to_history();

    // Get NVS record count
    nvs_handle_t nvs_handle;
    int32_t nvs_count = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs_handle) == ESP_OK) {
        nvs_get_i32(nvs_handle, NVS_KEY_COUNT, &nvs_count);
        nvs_close(nvs_handle);
    }

    const char *html_template = 
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Nilore Weather</title>"
        "<style>body{font-family:Arial;background:#0a0e27;color:#e0e0e0;margin:0;padding:20px;}"
        "h1{color:#00d4aa;text-align:center;margin-bottom:5px;}"
        ".stats{text-align:center;margin-bottom:20px;}"
        ".stats p{margin:5px;font-size:1.2rem;}"
        ".graph{background:#1a1f3a;padding:15px;margin:20px auto;max-width:700px;"
        "border-radius:8px;box-shadow:0 4px 6px rgba(0,0,0,0.3);}"
        ".graph h3{color:#00d4aa;margin-top:0;}"
        "canvas{width:100%%;height:200px;border-radius:4px;}"
        ".config{background:#1a1f3a;padding:20px;margin:20px auto;max-width:700px;"
        "border-radius:8px;}"
        ".config input{width:100%%;padding:10px;margin:10px 0;border:1px solid #444;"
        "background:#0a0e27;color:#fff;border-radius:4px;}"
        ".config button{width:100%%;padding:12px;background:#00d4aa;color:#000;"
        "border:none;border-radius:4px;font-weight:bold;cursor:pointer;}"
        "</style></head><body>"
        "<h1>🌤 Nilore Weather Station</h1>"
        "<div class='stats'>"
        "<p>🌡 Temperature: <b>%.2f °C</b></p>"
        "<p>🔽 Pressure: <b>%.1f hPa</b></p>"
        "<p style='color:#888;'>📊 %ld readings stored (1 hour window)</p>"
        "</div>"
        "<div style='text-align:center;color:#888;margin:10px;'>"
        "<p style='font-size:0.9rem;'>💡 Refresh page manually to see updated data</p></div>"
        "<div class='graph'><h3>Temperature Trend (°C)</h3>"
        "<canvas id='tGraph'></canvas></div>"
        "<div class='graph'><h3>Pressure Trend (hPa)</h3>"
        "<canvas id='pGraph'></canvas></div>"
        "<div class='config'><h3>WiFi Configuration</h3>"
        "<input id='ssid' placeholder='WiFi SSID'>"
        "<input id='pass' type='password' placeholder='WiFi Password'>"
        "<button onclick='save()'>Save & Connect</button>"
        "<button onclick='clearData()' style='background:#ff4444;margin-top:10px;'>"
        "Clear All Data</button></div>"
        "<script>"
        "async function load(){try{"
        "const r1=await fetch('/temp_data');const t=await r1.json();"
        "const r2=await fetch('/data');const p=await r2.json();"
        "draw('tGraph',t,'#ff6b6b');draw('pGraph',p,'#00d4aa');"
        "}catch(e){}}"
        "function draw(id,data,color){const c=document.getElementById(id);"
        "const ctx=c.getContext('2d');const w=c.width=c.offsetWidth;const h=c.height=200;"
        "ctx.clearRect(0,0,w,h);if(data.length<2)return;"
        "let min=Math.min(...data),max=Math.max(...data);"
        "if(max-min<0.2){min-=0.1;max+=0.1;}"
        "ctx.strokeStyle=color;ctx.lineWidth=2;ctx.beginPath();"
        "for(let i=0;i<data.length;i++){"
        "let x=i*(w-40)/(data.length-1)+20;"
        "let y=h-20-(data[i]-min)/(max-min)*(h-40);"
        "if(i==0)ctx.moveTo(x,y);else ctx.lineTo(x,y);}"
        "ctx.stroke();ctx.fillStyle='#aaa';ctx.font='11px Arial';"
        "ctx.fillText(min.toFixed(1),5,h-5);"
        "ctx.fillText(max.toFixed(1),5,20);}"
        "function save(){const s=document.getElementById('ssid').value;"
        "const p=document.getElementById('pass').value;"
        "fetch('/save?ssid='+encodeURIComponent(s)+'&pass='+encodeURIComponent(p));"
        "alert('Saved! ESP will try to connect on next wake.');}"
        "function clearData(){"
        "if(confirm('Delete all temperature & pressure data from storage?')){"
        "fetch('/clear').then(()=>alert('Data cleared!')).catch(()=>alert('Error!'));}}"
        "load();</script></body></html>";

    char resp[4096];
    snprintf(resp, sizeof(resp), html_template, latest_temp, latest_press, nvs_count);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ==================== SAVE WIFI CREDENTIALS (MAX 10, FIFO) ==================== */
static esp_err_t save_wifi_handler(httpd_req_t *req)
{
    char buf[256];
    int ret = httpd_req_get_url_query_str(req, buf, sizeof(buf));
    if (ret == ESP_OK) {
        char ssid[64] = {0};
        char pass[64] = {0};
        httpd_query_key_value(buf, "ssid", ssid, sizeof(ssid));
        httpd_query_key_value(buf, "pass", pass, sizeof(pass));
        
        if (strlen(ssid) == 0) {
            httpd_resp_send(req, "ERROR: SSID empty", 18);
            return ESP_OK;
        }
        
        nvs_handle_t nvs_handle;
        if (nvs_open("wifi_cfg", NVS_READWRITE, &nvs_handle) == ESP_OK) {
            // Get current count
            int32_t count = 0;
            nvs_get_i32(nvs_handle, "count", &count);
            
            // Check if SSID already exists
            bool found = false;
            for (int i = 0; i < count && i < MAX_WIFI_CREDENTIALS; i++) {
                char key[16];
                char stored_ssid[64] = {0};
                snprintf(key, sizeof(key), "ssid_%d", i);
                size_t len = sizeof(stored_ssid);
                if (nvs_get_str(nvs_handle, key, stored_ssid, &len) == ESP_OK) {
                    if (strcmp(stored_ssid, ssid) == 0) {
                        // Update password for existing SSID
                        snprintf(key, sizeof(key), "pass_%d", i);
                        nvs_set_str(nvs_handle, key, pass);
                        found = true;
                        ESP_LOGI(TAG, "Updated WiFi: %s", ssid);
                        break;
                    }
                }
            }
            
            if (!found) {
                // Add new credential
                if (count >= MAX_WIFI_CREDENTIALS) {
                    // FIFO: Delete oldest (index 0), shift all down
                    for (int i = 0; i < MAX_WIFI_CREDENTIALS - 1; i++) {
                        char old_key[16], new_key[16];
                        char temp_ssid[64], temp_pass[64];
                        
                        // Read from i+1
                        snprintf(old_key, sizeof(old_key), "ssid_%d", i + 1);
                        size_t len = sizeof(temp_ssid);
                        if (nvs_get_str(nvs_handle, old_key, temp_ssid, &len) == ESP_OK) {
                            snprintf(old_key, sizeof(old_key), "pass_%d", i + 1);
                            len = sizeof(temp_pass);
                            nvs_get_str(nvs_handle, old_key, temp_pass, &len);
                            
                            // Write to i
                            snprintf(new_key, sizeof(new_key), "ssid_%d", i);
                            nvs_set_str(nvs_handle, new_key, temp_ssid);
                            snprintf(new_key, sizeof(new_key), "pass_%d", i);
                            nvs_set_str(nvs_handle, new_key, temp_pass);
                        }
                    }
                    count = MAX_WIFI_CREDENTIALS - 1;
                    ESP_LOGI(TAG, "FIFO: Deleted oldest WiFi credential");
                }
                
                // Add new credential at end
                char key[16];
                snprintf(key, sizeof(key), "ssid_%ld", count);
                nvs_set_str(nvs_handle, key, ssid);
                snprintf(key, sizeof(key), "pass_%ld", count);
                nvs_set_str(nvs_handle, key, pass);
                count++;
                nvs_set_i32(nvs_handle, "count", count);
                ESP_LOGI(TAG, "Added WiFi: %s (Total: %ld)", ssid, count);
            }
            
            nvs_commit(nvs_handle);
            nvs_close(nvs_handle);
        }
    }
    
    httpd_resp_send(req, "OK", 2);
    return ESP_OK;
}

static httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.stack_size = 8192;  // Increase from default 4096 to handle NVS operations

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t root = {
            .uri       = "/",
            .method    = HTTP_GET,
            .handler   = root_get_handler,
            .user_ctx  = NULL
        };
        httpd_uri_t data = {
            .uri       = "/data",
            .method    = HTTP_GET,
            .handler   = data_get_handler,
            .user_ctx  = NULL
        };
        httpd_uri_t save = {
            .uri       = "/save",
            .method    = HTTP_GET,
            .handler   = save_wifi_handler,
            .user_ctx  = NULL
        };
        httpd_uri_t temp_data = {
            .uri       = "/temp_data",
            .method    = HTTP_GET,
            .handler   = temp_data_get_handler,
            .user_ctx  = NULL
        };
        httpd_uri_t clear = {
            .uri       = "/clear",
            .method    = HTTP_GET,
            .handler   = clear_data_handler,
            .user_ctx  = NULL
        };
        httpd_register_uri_handler(server, &root);
        httpd_register_uri_handler(server, &data);
        httpd_register_uri_handler(server, &temp_data);
        httpd_register_uri_handler(server, &save);
        httpd_register_uri_handler(server, &clear);
        ESP_LOGI(TAG, "Web server started on /, /data, /temp_data, /save, /clear");
    } else {
        ESP_LOGW(TAG, "Failed to start web server");
    }
    return server;
}

/* ==================== START WIFI AP MODE ==================== */
static void wifi_start_ap(void)
{
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL);

    wifi_config_t ap_config = {
        .ap = {
            .ssid = AP_SSID,
            .ssid_len = strlen(AP_SSID),
            .password = AP_PASS,
            .max_connection = AP_MAX_CONN,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .channel = 1,
        },
    };

    esp_wifi_set_mode(WIFI_MODE_AP);
    esp_wifi_set_config(WIFI_IF_AP, &ap_config);
    esp_wifi_start();

    ESP_LOGI(TAG, "AP Mode started: SSID=%s, Pass=%s", AP_SSID, AP_PASS);
    ESP_LOGI(TAG, "Connect to WiFi and open http://192.168.4.1");
}

/* ==================== WIFI CONNECT WITH TIMEOUT ==================== */
static bool wifi_connect_with_timeout(int timeout_sec)
{
    wifi_connected = false;
    has_internet = false;

    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL);

    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();

    // Try saved credentials first
    nvs_handle_t nvs_handle;
    if (nvs_open("wifi_cfg", NVS_READONLY, &nvs_handle) == ESP_OK) {
        int32_t count = 0;
        nvs_get_i32(nvs_handle, "count", &count);
        
        for (int i = 0; i < count && i < MAX_WIFI_CREDENTIALS; i++) {
            char ssid[64] = {0};
            char pass[64] = {0};
            char key[16];
            
            snprintf(key, sizeof(key), "ssid_%d", i);
            size_t len = sizeof(ssid);
            if (nvs_get_str(nvs_handle, key, ssid, &len) != ESP_OK) continue;
            
            snprintf(key, sizeof(key), "pass_%d", i);
            len = sizeof(pass);
            nvs_get_str(nvs_handle, key, pass, &len);
            
            ESP_LOGI(TAG, "Trying saved WiFi [%d/%ld]: %s", i + 1, count, ssid);
            
            wifi_config_t wifi_config = {0};
            strcpy((char*)wifi_config.sta.ssid, ssid);
            strcpy((char*)wifi_config.sta.password, pass);
            wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
            
            esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
            esp_wifi_connect();
            
            // Wait for connection
            for (int j = 0; j < timeout_sec; j++) {
                vTaskDelay(1000 / portTICK_PERIOD_MS);
                if (wifi_connected && has_internet) {
                    nvs_close(nvs_handle);
                    ESP_LOGI(TAG, "✓ Connected to: %s", ssid);
                    return true;
                }
            }
            
            ESP_LOGW(TAG, "✗ Failed: %s", ssid);
            esp_wifi_disconnect();
            vTaskDelay(500 / portTICK_PERIOD_MS);
        }
        
        nvs_close(nvs_handle);
    }
    
    // Try default hardcoded credentials as fallback
    ESP_LOGI(TAG, "Trying default WiFi: %s", WIFI_SSID);
    wifi_config_t wifi_config = {0};
    strcpy((char*)wifi_config.sta.ssid, WIFI_SSID);
    strcpy((char*)wifi_config.sta.password, WIFI_PASS);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_wifi_connect();

    for (int i = 0; i < timeout_sec; i++) {
        vTaskDelay(1000 / portTICK_PERIOD_MS);
        if (wifi_connected && has_internet) {
            ESP_LOGI(TAG, "✓ Connected to default: %s", WIFI_SSID);
            return true;
        }
    }

    ESP_LOGW(TAG, "All WiFi attempts failed");
    return false;
}

/* ==================== WIFI DISCONNECT ==================== */
static void wifi_disconnect_and_stop(void)
{
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler);
    esp_event_loop_delete_default();
    esp_netif_deinit();
    wifi_connected = false;
    has_internet = false;
    ESP_LOGI(TAG, "WiFi stopped and deinitialized");
}

/* ==================== CHECK WAKEUP REASON ==================== */
static wake_reason_t check_wakeup_reason(void)
{
    esp_sleep_wakeup_cause_t wakeup_reason = esp_sleep_get_wakeup_cause();

    switch (wakeup_reason) {
        case ESP_SLEEP_WAKEUP_TIMER:
            ESP_LOGI(TAG, "Wakeup caused by TIMER (10 min periodic)");
            return WAKE_TIMER;
        
        case ESP_SLEEP_WAKEUP_EXT0:
            ESP_LOGI(TAG, "Wakeup caused by BUTTON (GPIO32)");
            return WAKE_BUTTON;
        
        case ESP_SLEEP_WAKEUP_UNDEFINED:
        default:
            ESP_LOGI(TAG, "First boot or reset");
            return WAKE_UNKNOWN;
    }
}

/* ==================== OLED POWER OFF ==================== */
static void oled_power_off(void)
{
    oled_send_command(0xAE);  // Display OFF
    ESP_LOGI(TAG, "OLED display turned OFF");
}

/* ==================== ENTER DEEP SLEEP ==================== */
static void enter_deep_sleep(void)
{
    ESP_LOGI(TAG, "Entering deep sleep mode...");
    ESP_LOGI(TAG, "Next wakeup: Timer (10 min) or Button (GPIO32)");
    
    // Turn off OLED to save power
    oled_power_off();
    
    // Configure timer wakeup (10 minutes)
    esp_sleep_enable_timer_wakeup(SLEEP_TIME_SEC * 1000000ULL);
    
    // Configure ext0 wakeup (GPIO32, LOW level = button press)
    // RTC GPIO must be configured with pull-up
    rtc_gpio_pullup_en(BUTTON_GPIO);
    rtc_gpio_pulldown_dis(BUTTON_GPIO);
    esp_sleep_enable_ext0_wakeup(BUTTON_GPIO, 0);
    
    // Small delay to ensure logs are printed
    vTaskDelay(pdMS_TO_TICKS(100));
    
    // Enter deep sleep
    esp_deep_sleep_start();
}

/* ==================== APP MAIN ==================== */
void app_main(void)
{
    ESP_LOGI(TAG, "===========================================");
    ESP_LOGI(TAG, "NILORE WEATHER STATION - LOW POWER MODE");
    ESP_LOGI(TAG, "===========================================");
    // Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Configure GPIO32 with pull-up for button (prevents floating state)
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io_conf);

    // Check wakeup reason
    wake_reason_t wakeup = check_wakeup_reason();

    // Initialize I2C and sensors
    bmp280_init();
    vTaskDelay(pdMS_TO_TICKS(500));

    // Read sensor data
    float temp = get_temperature();
    float raw_press = get_pressure_sealevel();
    float press = smooth_pressure(raw_press);
    
    latest_temp = temp;
    latest_press = press;

    // Save to NVS for local logging (persistent across reboots)
    nvs_save_reading(temp, press);

    // Store in history buffer (for immediate web display)
    hist_temp[hist_idx] = temp;
    hist_press[hist_idx] = press;
    hist_idx = (hist_idx + 1) % HIST_SIZE;
    if (hist_idx == 0) hist_filled = true;

    ESP_LOGI(TAG, "Sensor: %.2f °C | %.1f hPa", temp, press);

    // Handle based on wakeup reason
    if (wakeup == WAKE_TIMER || wakeup == WAKE_UNKNOWN) {
        // TIMER WAKEUP: Connect WiFi and upload data
        ESP_LOGI(TAG, "Timer wakeup - uploading data to Adafruit IO");
        
        if (wifi_connect_with_timeout(15)) {
            vTaskDelay(pdMS_TO_TICKS(2000));  // Wait for stable connection
            upload_data(temp, press);
            vTaskDelay(pdMS_TO_TICKS(1000));  // Wait for upload to complete
            wifi_disconnect_and_stop();
        } else {
            ESP_LOGW(TAG, "WiFi failed - skipping upload");
        }

        // Go back to sleep (OLED stays off)
        ESP_LOGI(TAG, "Upload complete - going back to sleep");
        enter_deep_sleep();

    } else if (wakeup == WAKE_BUTTON) {
        // BUTTON WAKEUP: Show on OLED, start AP mode with webserver
        ESP_LOGI(TAG, "Button pressed - starting AP mode for local access");
        
        // Initialize and update OLED
        oled_init();
        oled_update_display(temp, press);
        ESP_LOGI(TAG, "OLED display updated");

        // Start AP mode (no internet required)
        wifi_start_ap();
        vTaskDelay(pdMS_TO_TICKS(2000));
        
        // Start webserver for configuration and data viewing
        start_webserver();
        ESP_LOGI(TAG, "AP Mode: Connect to '%s' (pass: %s)", AP_SSID, AP_PASS);
        ESP_LOGI(TAG, "Open http://192.168.4.1 in browser");
        
        // Keep system awake for 2 minutes for user to view/configure
        ESP_LOGI(TAG, "Staying awake for 2 minutes...");
        vTaskDelay(pdMS_TO_TICKS(120000));  // 2 minutes
        
        // Try to connect to saved/default WiFi and upload if available
        ESP_LOGI(TAG, "Attempting cloud upload before sleep...");
        wifi_disconnect_and_stop();
        vTaskDelay(pdMS_TO_TICKS(500));
        
        if (wifi_connect_with_timeout(15)) {
            upload_data(temp, press);
            wifi_disconnect_and_stop();
            ESP_LOGI(TAG, "Cloud upload successful");
        } else {
            ESP_LOGW(TAG, "No internet - data saved locally only");
        }

        // Go back to sleep
        ESP_LOGI(TAG, "Session timeout - going back to sleep");
        enter_deep_sleep();
    }

    // Should never reach here
    enter_deep_sleep();
}