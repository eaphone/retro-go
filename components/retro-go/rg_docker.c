/*
 * rg_docker.c - boot-time dock detection (control board UART)
 *
 * Protocol reference: aiAgent/docs/controlboard-uart.md
 *
 *   frame: A5 5A LEN TYPE SEQ PAYLOAD CRC16
 *   CRC16/CCITT-FALSE over LEN, TYPE, SEQ, PAYLOAD (poly 0x1021, init 0xFFFF)
 *   115200 8N1
 *
 * hw_mode.kind is bits 1:0 (0 = undefined, 1 = car, 2 = base, 3 = reserved).
 * A non-zero kind means the factory (aiAgent) image should run.
 */

#include "rg_docker.h"
#include "rg_system.h"

#if defined(DOCKER_MODE_PIN) && defined(DOCKERUART_RX) && defined(DOCKERUART_TX)

#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/uart.h>
#include <driver/gpio.h>
#include <esp_timer.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <nvs.h>
#include <nvs_flash.h>

#define CB_UART             UART_NUM_1
#define CB_BAUD             115200
#define CB_HDR0             0xA5
#define CB_HDR1             0x5A
#define CB_MAX_PAYLOAD      64

#define CB_TYPE_PING        0x01
#define CB_TYPE_TEST        0x0A
#define CB_TYPE_GET_CAPS    0x0E
#define CB_TYPE_HELLO       0x85
#define CB_TYPE_TEST_RESP   0x86
#define CB_TYPE_CAPS        0x87

/* The dual-boot bootloader (aiAgent) looks for "AIA1" in otadata. */
#define AIAGENT_OTA_MAGIC   0x41494131u

/* aiAgent app_mode_t values (main.c). */
#define AIAGENT_MODE_AGENT       0
#define AIAGENT_MODE_USB_DISPLAY 2
#define AIAGENT_MODE_CAR         3

/* ESP32-S3 native USB D-/D+. A docked USB host pulls at least one line high. */
#define DOCKER_USB_PIN_DM   GPIO_NUM_19
#define DOCKER_USB_PIN_DP   GPIO_NUM_20

static uint8_t s_frame[7 + CB_MAX_PAYLOAD];
static size_t s_frame_len;
static int s_hw_mode = -1;

static uint32_t s_rx_bytes;
static uint32_t s_rx_frames;
static uint32_t s_tx_frames;
static uint32_t s_crc_errors;
static uint8_t s_last_type;
static uint8_t s_last_seq;
static uint8_t s_last_len;
static uint8_t s_last_payload[16];

static bool docker_handshake(char *info, size_t info_size);

static volatile bool s_debug_active = false;
static volatile bool s_monitor_active = false;
static bool s_monitor_started = false;
static void rg_docker_start_monitor(void);

/* Auto-boot into aiAgent is disabled for now.  Detection still records the
 * mode that would be used so the UART debug view can display it. */
static bool s_auto_switch_aiagent = true;
static volatile int s_pending_aiagent_mode = -1;

static void set_pending_aiagent_mode(int mode)
{
    s_pending_aiagent_mode = mode;
}

static const char *pending_aiagent_label(void)
{
    switch (s_pending_aiagent_mode) {
    case AIAGENT_MODE_AGENT:       return "AGENT";
    case AIAGENT_MODE_USB_DISPLAY: return "USB";
    case AIAGENT_MODE_CAR:         return "CAR";
    default:                       return "-";
    }
}

static void set_aiagent_boot_mode(int mode)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("docker", NVS_READWRITE, &h);

    if (err == ESP_ERR_NVS_NOT_INITIALIZED) {
        nvs_flash_init();
        err = nvs_open("docker", NVS_READWRITE, &h);
    }
    if (err == ESP_OK) {
        nvs_set_i32(h, "boot_mode", mode);
        nvs_commit(h);
        nvs_close(h);
    }
}

/*
 * A docked USB host pulls D- or D+ high. When that is the case, aiAgent
 * should start directly in USB Display mode instead of its normal Agent mode.
 */
static bool docker_usb_display_attached(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << DOCKER_USB_PIN_DM) | (1ULL << DOCKER_USB_PIN_DP),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    rg_task_delay(5);

    int dm = gpio_get_level(DOCKER_USB_PIN_DM);
    int dp = gpio_get_level(DOCKER_USB_PIN_DP);

    /* Leave the USB pins in their reset state for the next firmware. */
    gpio_reset_pin(DOCKER_USB_PIN_DM);
    gpio_reset_pin(DOCKER_USB_PIN_DP);

    RG_LOGI("docker: USB detect D-=%d D+=%d -> %s", dm, dp,
            (dm || dp) ? "USB display" : "agent");
    return dm || dp;
}

static uint16_t crc16_ccitt_false(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    while (len--) {
        crc ^= (uint16_t)(*data++) << 8;
        for (int i = 0; i < 8; i++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

static void handle_frame(uint8_t type, const uint8_t *payload, uint8_t len)
{
    int hw = -1;

    if (type == CB_TYPE_HELLO && len >= 9)
        hw = payload[8];
    else if (type == CB_TYPE_TEST_RESP && len >= 11)
        hw = payload[10];
    else if (type == CB_TYPE_CAPS && len >= 9)
        hw = payload[8];

    if (hw >= 0) {
        s_hw_mode = hw;
        RG_LOGI("docker: CB hw_mode=0x%02X (type=0x%02X)", hw, type);
    }
}

static void feed_byte(uint8_t b)
{
    s_rx_bytes++;

    if (s_frame_len == 0 && b != CB_HDR0)
        return;

    if (s_frame_len == 1 && b != CB_HDR1) {
        s_frame[0] = CB_HDR0;
        s_frame_len = (b == CB_HDR0) ? 1 : 0;
        return;
    }

    s_frame[s_frame_len++] = b;

    if (s_frame_len == 3 && s_frame[2] > CB_MAX_PAYLOAD) {
        s_frame_len = 0;
        return;
    }

    if (s_frame_len >= 3) {
        size_t need = 7 + s_frame[2];
        if (s_frame_len == need) {
            uint16_t crc = crc16_ccitt_false(&s_frame[2], need - 2);
            uint16_t got = s_frame[need - 2] | ((uint16_t)s_frame[need - 1] << 8);
            if (crc == got) {
                s_rx_frames++;
                s_last_type = s_frame[3];
                s_last_seq = s_frame[4];
                s_last_len = s_frame[2];
                memcpy(s_last_payload, &s_frame[5],
                       s_last_len < sizeof(s_last_payload) ? s_last_len : sizeof(s_last_payload));
                handle_frame(s_frame[3], &s_frame[5], s_frame[2]);
            } else {
                s_crc_errors++;
            }
            s_frame_len = 0;
        }
    }
}

static void send_frame(uint8_t type, uint8_t seq, const uint8_t *payload, uint8_t len)
{
    uint8_t buf[7 + CB_MAX_PAYLOAD];
    buf[0] = CB_HDR0;
    buf[1] = CB_HDR1;
    buf[2] = len;
    buf[3] = type;
    buf[4] = seq;
    if (payload && len)
        memcpy(&buf[5], payload, len);
    uint16_t crc = crc16_ccitt_false(&buf[2], 3 + len);
    buf[5 + len] = crc & 0xFF;
    buf[6 + len] = (crc >> 8) & 0xFF;
    uart_write_bytes(CB_UART, buf, 7 + len);
    s_tx_frames++;
}

static bool wait_for_hw(int timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (esp_timer_get_time() < deadline) {
        uint8_t b;
        int n = uart_read_bytes(CB_UART, &b, 1, pdMS_TO_TICKS(10));
        if (n == 1)
            feed_byte(b);
        if (s_hw_mode >= 0)
            return true;
    }
    return false;
}

static void reset_pin(gpio_num_t pin)
{
    gpio_reset_pin(pin);
    gpio_set_direction(pin, GPIO_MODE_INPUT);
    gpio_set_pull_mode(pin, GPIO_FLOATING);
}

static bool request_aiagent_boot(void)
{
    const esp_partition_t *factory = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, "factory");
    if (!factory) {
        RG_LOGW("docker: no factory (aiAgent) partition; staying in retro-go");
        return false;
    }

    const esp_partition_t *otadata = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
    if (!otadata) {
        RG_LOGW("docker: no otadata partition; staying in retro-go");
        return false;
    }

    uint32_t magic = AIAGENT_OTA_MAGIC;
    esp_err_t err = esp_partition_erase_range(otadata, 0, otadata->size);
    if (err == ESP_OK)
        err = esp_partition_write(otadata, 0, &magic, sizeof(magic));
    if (err != ESP_OK) {
        RG_LOGE("docker: aiAgent boot request failed: 0x%X", err);
        return false;
    }
    return true;
}

bool rg_docker_check_and_switch(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << DOCKER_MODE_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    gpio_config(&io);
    rg_task_delay(5);

    if (gpio_get_level(DOCKER_MODE_PIN) == 0) {
        rg_docker_start_monitor();
        return false;
    }

    RG_LOGI("docker: DOCKER_MODE_PIN high, probing control board...");

    uart_config_t cfg = {
        .baud_rate = CB_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    if (uart_driver_install(CB_UART, 1024, 1024, 0, NULL, 0) != ESP_OK) {
        RG_LOGE("docker: uart install failed");
        rg_docker_start_monitor();
        return false;
    }
    uart_param_config(CB_UART, &cfg);
    uart_set_pin(CB_UART, DOCKERUART_TX, DOCKERUART_RX,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    gpio_set_pull_mode(DOCKERUART_RX, GPIO_PULLUP_ONLY);
    uart_flush_input(CB_UART);

    /* Prefer the current ASCII protocol: PING, then INFO.  A car control
     * board switches to aiAgent and starts car mode inside docker_handshake. */
    char ascii_info[128];
    if (docker_handshake(ascii_info, sizeof(ascii_info))) {
        RG_LOGI("docker: ASCII control board (info=%s)", ascii_info);
        uart_driver_delete(CB_UART);
        reset_pin(DOCKERUART_RX);
        reset_pin(DOCKERUART_TX);
        gpio_set_direction(DOCKER_MODE_PIN, GPIO_MODE_INPUT);
        gpio_set_pull_mode(DOCKER_MODE_PIN, GPIO_PULLDOWN_ONLY);
        rg_docker_start_monitor();
        return false;
    }

    s_frame_len = 0;
    s_hw_mode = -1;

    uint8_t seq = 1;
    for (int i = 0; i < 3 && s_hw_mode < 0; i++) {
        send_frame(CB_TYPE_TEST, seq++, NULL, 0);
        wait_for_hw(200);
    }

    if (s_hw_mode < 0) {
        send_frame(CB_TYPE_GET_CAPS, seq++, NULL, 0);
        wait_for_hw(250);
    }

    if (s_hw_mode < 0) {
        /* The CB broadcasts HELLO periodically after power-up. */
        wait_for_hw(300);
    }

    bool switch_to_aiagent = (s_hw_mode >= 0) && ((s_hw_mode & 0x03) != 0);

    if (switch_to_aiagent) {
        int kind = s_hw_mode & 0x03;
        int mode = AIAGENT_MODE_AGENT;

        if (kind == 1) {
            mode = AIAGENT_MODE_CAR;
        } else if (kind == 2) {
            /* base/dock: USB display if a host is attached, otherwise Agent. */
            mode = docker_usb_display_attached()
                       ? AIAGENT_MODE_AGENT
                       : AIAGENT_MODE_USB_DISPLAY;
        }

        set_pending_aiagent_mode(mode);
        RG_LOGI("docker: would switch to aiAgent mode %d (auto disabled)", mode);

        if (s_auto_switch_aiagent) {
            set_aiagent_boot_mode(mode);
            if (request_aiagent_boot()) {
                RG_LOGI("docker: hw_mode.kind=%d -> booting aiAgent", kind);
                esp_restart();
            }
        }
    }

    uart_driver_delete(CB_UART);
    reset_pin(DOCKERUART_RX);
    reset_pin(DOCKERUART_TX);
    gpio_set_direction(DOCKER_MODE_PIN, GPIO_MODE_INPUT);
    gpio_set_pull_mode(DOCKER_MODE_PIN, GPIO_PULLDOWN_ONLY);

    RG_LOGI("docker: staying in retro-go (hw_mode=%d)", s_hw_mode);
    rg_docker_start_monitor();
    return false;
}

static bool docker_read_line(char *out, size_t out_size, int timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    size_t len = 0;

    while (esp_timer_get_time() < deadline) {
        uint8_t b;
        if (uart_read_bytes(CB_UART, &b, 1, pdMS_TO_TICKS(5)) == 1) {
            if (b == '\r' || b == '\n') {
                if (len > 0) {
                    out[len] = '\0';
                    return true;
                }
            } else if (len < out_size - 1) {
                out[len++] = (char)b;
            }
        }
    }
    if (len > 0) {
        out[len] = '\0';
        return true;
    }
    return false;
}

static bool docker_handshake(char *info, size_t info_size)
{
    char line[128];

    info[0] = '\0';
    uart_flush_input(CB_UART);

    for (int attempt = 0; attempt < 3; attempt++) {
        uart_write_bytes(CB_UART, "PING\r\n", 6);

        int64_t deadline = esp_timer_get_time() + 250000;
        while (esp_timer_get_time() < deadline) {
            if (!docker_read_line(line, sizeof(line), 150))
                break;

            if (strcmp(line, "PONG") != 0)
                continue;

            uart_write_bytes(CB_UART, "INFO\r\n", 6);
            int64_t info_deadline = esp_timer_get_time() + 300000;
            while (esp_timer_get_time() < info_deadline) {
                if (!docker_read_line(line, sizeof(line), 150))
                    break;
                if (strncmp(line, "CB INFO", 7) == 0) {
                    strncpy(info, line, info_size - 1);
                    info[info_size - 1] = '\0';

                    /* Car: aiAgent starts directly in car mode. Dock: normal
                     * Agent mode, unless a USB host is attached, in which case
                     * aiAgent starts in USB Display mode.  Automatic boot is
                     * currently disabled; just record the target for the
                     * UART debug view. */
                    if (strstr(info, "KIND=CAR") != NULL) {
                        set_pending_aiagent_mode(AIAGENT_MODE_CAR);
                        if (s_auto_switch_aiagent) {
                            set_aiagent_boot_mode(AIAGENT_MODE_CAR);
                            if (request_aiagent_boot())
                                esp_restart();
                        }
                    } else if (strstr(info, "KIND=DOCK") != NULL) {
                        int mode = docker_usb_display_attached()
                                       ? AIAGENT_MODE_AGENT
                                       : AIAGENT_MODE_USB_DISPLAY;
                        set_pending_aiagent_mode(mode);
                        RG_LOGI("docker: KIND=DOCK -> aiAgent mode %d (auto disabled)", mode);
                        if (s_auto_switch_aiagent) {
                            set_aiagent_boot_mode(mode);
                            if (request_aiagent_boot())
                                esp_restart();
                        }
                    }
                    return true;
                }
                if (strcmp(line, "ERR") == 0) {
                    strncpy(info, "INFO ERR (no INFO command)", info_size - 1);
                    info[info_size - 1] = '\0';
                    return true;
                }
            }
            strncpy(info, "PONG (no INFO response)", info_size - 1);
            info[info_size - 1] = '\0';
            return true;
        }
    }

    return false;
}

static void docker_monitor_task(void *arg)
{
    (void)arg;

    uart_config_t cfg = {
        .baud_rate = CB_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    for (;;) {
        if (s_debug_active || s_monitor_active) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        if (gpio_get_level(DOCKER_MODE_PIN) == 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        s_monitor_active = true;

        if (uart_driver_install(CB_UART, 1024, 1024, 0, NULL, 0) == ESP_OK) {
            uart_param_config(CB_UART, &cfg);
            uart_set_pin(CB_UART, DOCKERUART_TX, DOCKERUART_RX,
                         UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
            gpio_set_pull_mode(DOCKERUART_RX, GPIO_PULLUP_ONLY);
            uart_flush_input(CB_UART);

            char info[128];
            docker_handshake(info, sizeof(info));

            uart_driver_delete(CB_UART);
            reset_pin(DOCKERUART_RX);
            reset_pin(DOCKERUART_TX);
        }

        s_monitor_active = false;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void rg_docker_start_monitor(void)
{
    if (s_monitor_started)
        return;
    s_monitor_started = true;
    xTaskCreatePinnedToCore(docker_monitor_task, "docker_mon", 4096, NULL, 1, NULL, 0);
}

void rg_docker_debug_run(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << DOCKER_MODE_PIN) |
                        (1ULL << DOCKERUART_RX) |
                        (1ULL << DOCKERUART_TX),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&io);

    /* 19/20 are USB D-/D+ on the S3; only enable the input path so their
     * levels can be sampled without assigning them to a new peripheral. */
    gpio_input_enable(GPIO_NUM_19);
    gpio_input_enable(GPIO_NUM_20);

    s_debug_active = true;
    for (int i = 0; i < 40 && s_monitor_active; i++)
        rg_task_delay(50);

    bool uart_ok = false;
    uart_config_t cfg = {
        .baud_rate = CB_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(CB_UART, 1024, 1024, 0, NULL, 0);
    if (err == ESP_OK) {
        uart_param_config(CB_UART, &cfg);
        uart_set_pin(CB_UART, DOCKERUART_TX, DOCKERUART_RX,
                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
        gpio_set_pull_mode(DOCKERUART_RX, GPIO_PULLUP_ONLY);
        gpio_input_enable(DOCKERUART_TX);
        uart_flush_input(CB_UART);
        uart_ok = true;
    }

    char last[128] = "";
    char info[128] = "MODE LOW";
    char line[128];
    int line_len = 0;
    unsigned rx_bytes = 0, rx_lines = 0, tx_lines = 0;

    char buf[512];

    bool linked = false;
    int last_mode = -1;
    int64_t next_try = 0;
    uint32_t last_keys = 0;

    for (;;) {
        int mode = gpio_get_level(DOCKER_MODE_PIN);

        if (mode != last_mode) {
            last_mode = mode;
            next_try = 0;
        }

        if (!mode) {
            linked = false;
            snprintf(info, sizeof(info), "MODE LOW");
        } else if (uart_ok && !linked && esp_timer_get_time() >= next_try) {
            if (docker_handshake(info, sizeof(info))) {
                linked = true;
            } else {
                linked = false;
                snprintf(info, sizeof(info), "HANDSHAKE FAIL");
                next_try = esp_timer_get_time() + 2000000;
            }
        }

        if (uart_ok) {
            uint8_t b;
            while (uart_read_bytes(CB_UART, &b, 1, 0) == 1) {
                rx_bytes++;
                if (b == '\r' || b == '\n') {
                    if (line_len > 0) {
                        line[line_len] = '\0';
                        strncpy(last, line, sizeof(last) - 1);
                        last[sizeof(last) - 1] = '\0';
                        if (strncmp(line, "CB INFO", 7) == 0) {
                            strncpy(info, line, sizeof(info) - 1);
                            info[sizeof(info) - 1] = '\0';
                            linked = true;
                        }
                        rx_lines++;
                        line_len = 0;
                    }
                } else if (line_len < (int)sizeof(line) - 1) {
                    line[line_len++] = (char)b;
                }
            }
        }

        int rx = gpio_get_level(DOCKERUART_RX);
        int tx = gpio_get_level(DOCKERUART_TX);
        int gpio19 = gpio_get_level(GPIO_NUM_19);
        int gpio20 = gpio_get_level(GPIO_NUM_20);

        const char *link_status = !uart_ok ? "UART FAIL" :
                                  !mode     ? "MODE LOW"  :
                                  linked    ? "OK"        : "WAIT";

        snprintf(buf, sizeof(buf),
                 "UART DEBUG (ASCII)%s 115200\n"
                 "MODE=%d:%d  RX=%d:%d  TX=%d:%d\n"
                 "GPIO19=%d  GPIO20=%d\n"
                 "LINK: %s  AI: %s\n"
                 "INFO: %.72s\n"
                 "RX %u/%u  TX %u\n"
                 "last: %.48s\n"
                 "A=PING START=STOP B=exit",
                 uart_ok ? "" : " (UART FAILED)",
                 DOCKER_MODE_PIN, mode,
                 DOCKERUART_RX, rx,
                 DOCKERUART_TX, tx,
                 gpio19, gpio20,
                 link_status, pending_aiagent_label(),
                 info,
                 rx_bytes, rx_lines, tx_lines,
                 last);
        rg_gui_draw_message("%s", buf);

        uint32_t keys = rg_input_read_gamepad();
        if (keys & RG_KEY_B)
            break;

        uint32_t pressed = keys & ~last_keys;
        last_keys = keys;

        if (uart_ok && (pressed & RG_KEY_A)) {
            uart_write_bytes(CB_UART, "PING\r\n", 6);
            tx_lines++;
        }
        if (uart_ok && (pressed & RG_KEY_START)) {
            uart_write_bytes(CB_UART, "STOP\r\n", 6);
            tx_lines++;
        }
        if (uart_ok && (pressed & RG_KEY_SELECT)) {
            uart_write_bytes(CB_UART, "LED 30 1\r\n", 10);
            tx_lines++;
        }

        rg_task_delay(50);
    }

    if (uart_ok)
        uart_driver_delete(CB_UART);
    reset_pin(DOCKERUART_RX);
    reset_pin(DOCKERUART_TX);
    gpio_set_direction(DOCKER_MODE_PIN, GPIO_MODE_INPUT);
    gpio_set_pull_mode(DOCKER_MODE_PIN, GPIO_PULLDOWN_ONLY);
    s_debug_active = false;
}

#else

bool rg_docker_check_and_switch(void)
{
    return false;
}

void rg_docker_debug_run(void)
{
    rg_gui_draw_message("UART debug\n\nDOCKER pins not defined");
    rg_task_delay(1500);
}

#endif
