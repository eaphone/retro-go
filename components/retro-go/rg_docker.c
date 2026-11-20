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
#include <driver/uart.h>
#include <driver/gpio.h>
#include <esp_timer.h>
#include <esp_partition.h>
#include <esp_system.h>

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

static uint8_t s_frame[7 + CB_MAX_PAYLOAD];
static size_t s_frame_len;
static int s_hw_mode = -1;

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
            if (crc == got)
                handle_frame(s_frame[3], &s_frame[5], s_frame[2]);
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

    if (gpio_get_level(DOCKER_MODE_PIN) == 0)
        return false;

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
        return false;
    }
    uart_param_config(CB_UART, &cfg);
    uart_set_pin(CB_UART, DOCKERUART_TX, DOCKERUART_RX,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    gpio_set_pull_mode(DOCKERUART_RX, GPIO_PULLUP_ONLY);
    uart_flush_input(CB_UART);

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

    if (switch_to_aiagent && request_aiagent_boot()) {
        RG_LOGI("docker: hw_mode.kind=%d -> booting aiAgent", s_hw_mode & 0x03);
        esp_restart();
    }

    uart_driver_delete(CB_UART);
    reset_pin(DOCKERUART_RX);
    reset_pin(DOCKERUART_TX);
    gpio_set_direction(DOCKER_MODE_PIN, GPIO_MODE_INPUT);
    gpio_set_pull_mode(DOCKER_MODE_PIN, GPIO_PULLDOWN_ONLY);

    RG_LOGI("docker: staying in retro-go (hw_mode=%d)", s_hw_mode);
    return false;
}

#else

bool rg_docker_check_and_switch(void)
{
    return false;
}

#endif
