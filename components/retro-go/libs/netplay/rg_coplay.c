/*
 * rg_coplay.c - CoPlay SPI direct-connect multiplayer
 *
 * Host (SPI master) sends RGB565 frames to the client (SPI slave).
 * The client sends its gamepad state back in the same transactions.
 *
 * Protocol:
 *   - Handshake: 8-byte header-only packet (host HANDSHAKE, client ACK).
 *   - Frame header: 8 bytes: 'C','P', width(le16), height(le16), seq, 0.
 *     The client puts its gamepad state in the first two TX bytes.
 *   - Frame data: N transactions of COPLAY_CHUNK_SIZE bytes (last one shorter).
 *     The client's TX carries the gamepad state in the first two bytes.
 *
 * The client queues several chunk transactions ahead so the host can stream
 * chunks back-to-back without losing the beginning of the next chunk.
 */

#include "rg_system.h"
#include "rg_coplay.h"
#include "rg_docker.h"
#include "rg_display.h"
#include "rg_input.h"
#include "sdkconfig.h"

#include <stdlib.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <driver/spi_master.h>
#include <driver/spi_slave.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include "hal/usb_serial_jtag_ll.h"

#if defined(RG_NET_SPI_HOST)

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
#ifndef COPLAY_SPI_SPEED_HZ
#define COPLAY_SPI_SPEED_HZ         (20 * 1000 * 1000)
#endif

#define COPLAY_QUEUE_DEPTH          3
#define COPLAY_TX_DEPTH             2
#define COPLAY_TIMEOUT_MS           3000
#define COPLAY_HEADER_BYTES         8
#define COPLAY_FRAME_HDR_BYTES      16
#define COPLAY_PALETTE_BYTES        512
#define COPLAY_FRAME_HDR_TOTAL      (COPLAY_FRAME_HDR_BYTES + COPLAY_PALETTE_BYTES)
#define COPLAY_MAGIC0               'C'
#define COPLAY_MAGIC1               'P'
#define COPLAY_INPUT_MAGIC          0xA5

#define HS_IDLE                     0
#define HS_ACTIVE                   1

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static bool coplay_initialized = false;
static volatile bool coplay_connected = false;
/* GPIO3 is both CoPlay CS and DOCKER_MODE_PIN.  While a session is active the
 * dock monitor must not interpret CS activity as a dock request. */
static volatile bool coplay_busy = false;

bool rg_coplay_busy(void)
{
    return coplay_busy;
}

static spi_device_handle_t spi_host_handle;
static spi_host_device_t spi_host = RG_NET_SPI_HOST;

static coplay_gamepad_t client_pending_input = 0;
static uint8_t frame_seq = 0;

// Host-side packed frame (only used when the source surface is not packed).
static uint8_t *host_frame_buf;

// Asynchronous host sender: the emulator only copies a frame into one of
// these buffers and returns; a task pinned to the other core streams it.
typedef struct
{
    int idx;
    uint32_t payload_size;
} coplay_tx_req_t;

static uint8_t *host_tx_buf[COPLAY_TX_DEPTH];
static uint8_t host_tx_hdr[COPLAY_TX_DEPTH][COPLAY_FRAME_HDR_TOTAL];
static QueueHandle_t host_tx_queue;
static QueueHandle_t host_tx_free;
static TaskHandle_t host_tx_task;
static bool host_tx_ready;
static volatile uint16_t client_input_shared;

static void coplay_tx_task(void *arg);
// Palette converted to RGB565 little-endian for the client's surface.
static uint16_t client_palette[256];

static inline uint16_t swap16(uint16_t v)
{
    return (uint16_t)((v << 8) | (v >> 8));
}

// DMA-capable bounce buffers for the client. The display surface may live in
// PSRAM, and SPI slave DMA into PSRAM is not something we want to rely on.
static uint8_t *client_tx_buf;
static uint8_t *client_raw_buf;
static uint8_t *client_rx_buf[COPLAY_QUEUE_DEPTH];
static spi_slave_transaction_t client_trans[COPLAY_QUEUE_DEPTH];

// ---------------------------------------------------------------------------
// USB Serial/JTAG pad handling
// ---------------------------------------------------------------------------
static bool net_uses_usb_pins(void)
{
#if CONFIG_IDF_TARGET_ESP32S3
    // GPIO19 = USB D-, GPIO20 = USB D+
    return (RG_NET_MOSI == 19 || RG_NET_MISO == 19 ||
            RG_NET_MOSI == 20 || RG_NET_MISO == 20);
#elif CONFIG_IDF_TARGET_ESP32P4
    // GPIO24 = USB D-, GPIO25 = USB D+
    return (RG_NET_MOSI == 24 || RG_NET_MISO == 24 ||
            RG_NET_MOSI == 25 || RG_NET_MISO == 25);
#else
    return false;
#endif
}

static void usb_pins_release(void)
{
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    if (net_uses_usb_pins()) {
        RG_LOGI("coplay: releasing USB pads (GPIO%d/%d -> GPIO)",
                RG_NET_MOSI, RG_NET_MISO);

        // Disconnect the USB PHY from the pads: this is the step that actually
        // frees D+/D- (gpio_reset_pin alone leaves the PHY attached).
        usb_serial_jtag_ll_phy_enable_pad(false);

        // Make sure no USB pull-up/pull-down fights the GPIO/SPI signal.
        usb_serial_jtag_pull_override_vals_t no_pulls = {0};
        usb_serial_jtag_ll_phy_enable_pull_override(&no_pulls);

        rg_task_delay(5);
    }
#endif

    gpio_reset_pin(RG_NET_MOSI);
    gpio_reset_pin(RG_NET_MISO);
    gpio_reset_pin(RG_NET_SCK);
    gpio_reset_pin(RG_NET_CS);
    gpio_reset_pin(RG_NET_HS);
}

static void usb_pins_restore(void)
{
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    if (!net_uses_usb_pins())
        return;

    gpio_set_direction(RG_NET_MOSI, GPIO_MODE_INPUT);
    gpio_set_pull_mode(RG_NET_MOSI, GPIO_FLOATING);
    gpio_set_direction(RG_NET_MISO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(RG_NET_MISO, GPIO_FLOATING);

    usb_serial_jtag_ll_phy_disable_pull_override();
    usb_serial_jtag_ll_phy_enable_pad(true);

    RG_LOGI("coplay: USB pads restored");
#endif
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
static void build_header(uint8_t *buf, uint8_t type, uint8_t seq, uint16_t len)
{
    buf[0] = type;
    buf[1] = seq;
    buf[2] = len & 0xFF;
    buf[3] = (len >> 8) & 0xFF;
}

static bool host_handshake(uint8_t *resp)
{
    uint8_t tx[COPLAY_HEADER_BYTES] = {0};
    build_header(tx, COPLAY_PKT_HANDSHAKE, 0, 0);
    memset(resp, 0, COPLAY_HEADER_BYTES);

    spi_transaction_t t = {
        .length = COPLAY_HEADER_BYTES * 8,
        .tx_buffer = tx,
        .rx_buffer = resp,
    };
    return spi_device_transmit(spi_host_handle, &t) == ESP_OK;
}

static esp_err_t client_spi_xfer(spi_slave_transaction_t *t)
{
    esp_err_t ret = spi_slave_transmit(spi_host, t,
                                       pdMS_TO_TICKS(COPLAY_TIMEOUT_MS));
    if (ret != ESP_OK) {
        /* A timed-out slave transaction remains queued.  Don't free/reinit the
         * SPI slave here (repeated DMA realloc aborts in the heap allocator);
         * mark the session dead and let deinit free it exactly once. */
        RG_LOGW("coplay: slave timeout, ending session");
        coplay_connected = false;
    }
    return ret;
}

static bool client_handshake(uint8_t *resp)
{
    uint8_t tx[COPLAY_HEADER_BYTES] = {0};
    build_header(tx, COPLAY_PKT_HANDSHAKE_ACK, 0, 0);
    memset(resp, 0, COPLAY_HEADER_BYTES);

    spi_slave_transaction_t t = {
        .length = COPLAY_HEADER_BYTES * 8,
        .tx_buffer = tx,
        .rx_buffer = resp,
    };
    return client_spi_xfer(&t) == ESP_OK;
}

// ===========================================================================
// Host implementation
// ===========================================================================

void rg_coplay_host_init(void)
{
    if (coplay_initialized)
        return;

    coplay_busy = true;
    usb_pins_release();
    host_frame_buf = rg_alloc(COPLAY_FRAME_SIZE, MEM_SLOW);

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = RG_NET_MOSI,
        .miso_io_num = RG_NET_MISO,
        .sclk_io_num = RG_NET_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = COPLAY_CHUNK_SIZE * 2,
    };

    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = COPLAY_SPI_SPEED_HZ,
        .mode = 0,
        .spics_io_num = RG_NET_CS,
        .queue_size = 3,
        .flags = 0,
    };

    ESP_ERROR_CHECK(spi_bus_initialize(spi_host, &bus_cfg, SPI_DMA_CH_AUTO));
    ESP_ERROR_CHECK(spi_bus_add_device(spi_host, &dev_cfg, &spi_host_handle));

    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << RG_NET_HS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io_conf);
    gpio_set_level(RG_NET_HS, HS_IDLE);

    host_tx_ready = true;
    for (int i = 0; i < COPLAY_TX_DEPTH; i++) {
        host_tx_buf[i] = rg_alloc(COPLAY_FRAME_SIZE, MEM_SLOW);
        if (!host_tx_buf[i])
            host_tx_ready = false;
    }
    if (host_tx_ready) {
        host_tx_queue = xQueueCreate(COPLAY_TX_DEPTH, sizeof(coplay_tx_req_t));
        host_tx_free = xQueueCreate(COPLAY_TX_DEPTH, sizeof(int));
        if (!host_tx_queue || !host_tx_free)
            host_tx_ready = false;
        else {
            for (int i = 0; i < COPLAY_TX_DEPTH; i++)
                xQueueSend(host_tx_free, &i, 0);
            if (xTaskCreatePinnedToCore(coplay_tx_task, "coplay_tx", 6144, NULL, 5,
                                        &host_tx_task, 1) != pdPASS)
                host_tx_ready = false;
        }
    }
    if (!host_tx_ready) {
        if (host_tx_task) { vTaskDelete(host_tx_task); host_tx_task = NULL; }
        if (host_tx_queue) { vQueueDelete(host_tx_queue); host_tx_queue = NULL; }
        if (host_tx_free) { vQueueDelete(host_tx_free); host_tx_free = NULL; }
        for (int i = 0; i < COPLAY_TX_DEPTH; i++) {
            if (host_tx_buf[i]) { free(host_tx_buf[i]); host_tx_buf[i] = NULL; }
        }
        RG_LOGW("coplay: async sender unavailable, using synchronous send");
    }

    frame_seq = 0;
    coplay_initialized = true;
    coplay_connected = false;

    RG_LOGI("coplay: host ready (MOSI=%d MISO=%d SCK=%d CS=%d HS=%d)",
            RG_NET_MOSI, RG_NET_MISO, RG_NET_SCK, RG_NET_CS, RG_NET_HS);
}

bool rg_coplay_wait_for_client(int timeout_ms)
{
    if (!coplay_initialized)
        return false;

    int64_t deadline = (timeout_ms > 0)
        ? rg_system_timer() + (int64_t)timeout_ms * 1000
        : 0;

    do {
        gpio_set_level(RG_NET_HS, HS_ACTIVE);
        rg_task_delay(20);

        uint8_t resp[COPLAY_HEADER_BYTES];
        bool ok = host_handshake(resp);
        gpio_set_level(RG_NET_HS, HS_IDLE);

        if (ok && resp[0] == COPLAY_PKT_HANDSHAKE_ACK) {
            coplay_connected = true;
            RG_LOGI("coplay: client connected");
            return true;
        }

        rg_task_delay(50);
    } while (timeout_ms < 0 || rg_system_timer() < deadline);

    return false;
}

static void send_frame_payload(const uint8_t *payload, uint32_t payload_size)
{
    uint32_t sent = 0;

    while (sent < payload_size) {
        uint32_t chunk_len = payload_size - sent;
        if (chunk_len > COPLAY_CHUNK_SIZE)
            chunk_len = COPLAY_CHUNK_SIZE;

        spi_transaction_t t = {
            .length = chunk_len * 8,
            .tx_buffer = payload + sent,
            .rx_buffer = NULL,
        };

        if (spi_device_transmit(spi_host_handle, &t) != ESP_OK) {
            RG_LOGE("coplay: chunk send failed");
            coplay_connected = false;
            gpio_set_level(RG_NET_HS, HS_IDLE);
            return;
        }

        sent += chunk_len;
    }
}

// Runs on core 1. The emulator's main loop only copies a frame into a TX
// buffer and queues it; the long SPI transfer no longer stalls the host.
static void coplay_tx_task(void *arg)
{
    (void)arg;
    coplay_tx_req_t req;
    uint8_t rx[COPLAY_FRAME_HDR_TOTAL];

    while (xQueueReceive(host_tx_queue, &req, portMAX_DELAY) == pdTRUE) {
        if (coplay_connected) {
            gpio_set_level(RG_NET_HS, HS_ACTIVE);
            memset(rx, 0, sizeof(rx));
            spi_transaction_t ht = {
                .length = COPLAY_FRAME_HDR_TOTAL * 8,
                .tx_buffer = host_tx_hdr[req.idx],
                .rx_buffer = rx,
            };
            if (spi_device_transmit(spi_host_handle, &ht) == ESP_OK) {
                // Only accept the client input if it queued a real header
                // transaction; otherwise the slave returns zeros and a held
                // button would be dropped for one frame (P2 moves slower).
                if (rx[2] == COPLAY_INPUT_MAGIC)
                    client_input_shared = (uint16_t)(rx[0] | ((uint16_t)rx[1] << 8));
                rg_task_delay(10);
                send_frame_payload(host_tx_buf[req.idx], req.payload_size);
            } else {
                RG_LOGE("coplay: frame header send failed");
                coplay_connected = false;
            }
            gpio_set_level(RG_NET_HS, HS_IDLE);
        }
        xQueueSend(host_tx_free, &req.idx, 0);
    }
    vTaskDelete(NULL);
}

void rg_coplay_send_surface(const rg_surface_t *surface, coplay_gamepad_t *client_input)
{
    if (client_input)
        *client_input = (coplay_gamepad_t)client_input_shared;

    if (!coplay_initialized || !coplay_connected || !surface || !surface->data)
        return;

    int w = surface->width;
    int h = surface->height;
    int format = surface->format;
    int bpp = (format & RG_PIXEL_PALETTE) ? 1 : 2;

    if (w <= 0 || h <= 0 || w > COPLAY_FRAME_WIDTH || h > COPLAY_FRAME_HEIGHT ||
        (format & RG_PIXEL_FORMAT) == RG_PIXEL_888)
        return;

    int stride = surface->stride;
    if (stride < w * bpp)
        stride = w * bpp;
    uint32_t payload_size = (uint32_t)stride * h;
    if (payload_size > COPLAY_FRAME_SIZE) {
        stride = w * bpp;
        payload_size = (uint32_t)w * h * bpp;
    }
    if (payload_size > COPLAY_FRAME_SIZE)
        return;

    uint8_t hdr[COPLAY_FRAME_HDR_TOTAL] = {0};
    hdr[0] = COPLAY_MAGIC0;
    hdr[1] = COPLAY_MAGIC1;
    hdr[2] = (uint8_t)(w & 0xFF);
    hdr[3] = (uint8_t)((w >> 8) & 0xFF);
    hdr[4] = (uint8_t)(h & 0xFF);
    hdr[5] = (uint8_t)((h >> 8) & 0xFF);
    hdr[6] = (uint8_t)format;
    hdr[7] = frame_seq++;
    hdr[8] = (uint8_t)(stride & 0xFF);
    hdr[9] = (uint8_t)((stride >> 8) & 0xFF);

    if ((format & RG_PIXEL_PALETTE) && surface->palette)
        memcpy(hdr + COPLAY_FRAME_HDR_BYTES, surface->palette, COPLAY_PALETTE_BYTES);

    const uint8_t *src = (const uint8_t *)surface->data + surface->offset;

    if (host_tx_ready) {
        int idx;
        if (xQueueReceive(host_tx_free, &idx, 0) != pdTRUE)
            return; // client is behind; drop this frame instead of blocking

        memcpy(host_tx_hdr[idx], hdr, sizeof(hdr));
        uint8_t *dst = host_tx_buf[idx];
        if (stride != surface->stride || surface->offset != 0) {
            for (int y = 0; y < h; y++) {
                uint8_t *row = dst + (size_t)y * stride;
                memset(row, 0, stride);
                memcpy(row, src + (size_t)y * surface->stride, w * bpp);
            }
        } else {
            memcpy(dst, src, payload_size);
        }

        coplay_tx_req_t req = {.idx = idx, .payload_size = payload_size};
        if (xQueueSend(host_tx_queue, &req, 0) != pdTRUE)
            xQueueSend(host_tx_free, &idx, 0);
        return;
    }

    const uint8_t *payload = src;

    if (stride != surface->stride || surface->offset != 0) {
        if (!host_frame_buf)
            return;
        uint8_t *dst = host_frame_buf;
        for (int y = 0; y < h; y++) {
            uint8_t *row = dst + (size_t)y * stride;
            memset(row, 0, stride);
            memcpy(row, src + (size_t)y * surface->stride, w * bpp);
        }
        payload = host_frame_buf;
    }

    gpio_set_level(RG_NET_HS, HS_ACTIVE);

    uint8_t rx[COPLAY_FRAME_HDR_TOTAL] = {0};
    spi_transaction_t ht = {
        .length = COPLAY_FRAME_HDR_TOTAL * 8,
        .tx_buffer = hdr,
        .rx_buffer = rx,
    };

    if (spi_device_transmit(spi_host_handle, &ht) != ESP_OK) {
        RG_LOGE("coplay: frame header send failed");
        coplay_connected = false;
        gpio_set_level(RG_NET_HS, HS_IDLE);
        return;
    }

    if (client_input && rx[2] == COPLAY_INPUT_MAGIC)
        *client_input = (coplay_gamepad_t)(rx[0] | ((uint16_t)rx[1] << 8));

    // Let the client queue its first chunk transactions before we stream them.
    // The display task can preempt the client for a moment right after the
    // header, so leave a little more headroom than the bare minimum.
    rg_task_delay(10);

    send_frame_payload(payload, payload_size);

    gpio_set_level(RG_NET_HS, HS_IDLE);
}

void rg_coplay_send_frame(uint16_t *frame_buffer, int width, int height,
                          coplay_gamepad_t *client_input)
{
    rg_surface_t surface = {
        .width = width,
        .height = height,
        .stride = width * 2,
        .offset = 0,
        .format = RG_PIXEL_565_LE,
        .palette = NULL,
        .data = frame_buffer,
    };

    rg_coplay_send_surface(&surface, client_input);
}

bool rg_coplay_is_client_connected(void)
{
    return coplay_connected;
}

void rg_coplay_host_deinit(void)
{
    if (!coplay_initialized)
        return;

    coplay_connected = false;
    coplay_initialized = false;
    coplay_busy = false;
#ifdef DOCKER_MODE_PIN
    rg_docker_ignore_dock_until_low();
#endif

    if (host_tx_task) { vTaskDelete(host_tx_task); host_tx_task = NULL; }
    if (host_tx_queue) { vQueueDelete(host_tx_queue); host_tx_queue = NULL; }
    if (host_tx_free) { vQueueDelete(host_tx_free); host_tx_free = NULL; }
    for (int i = 0; i < COPLAY_TX_DEPTH; i++) {
        if (host_tx_buf[i]) { free(host_tx_buf[i]); host_tx_buf[i] = NULL; }
    }
    host_tx_ready = false;

    if (spi_host_handle) {
        spi_bus_remove_device(spi_host_handle);
        spi_host_handle = NULL;
    }
    spi_bus_free(spi_host);

    if (host_frame_buf) {
        free(host_frame_buf);
        host_frame_buf = NULL;
    }

    gpio_set_level(RG_NET_HS, HS_IDLE);
    usb_pins_restore();

    RG_LOGI("coplay: host stopped");
}

// ===========================================================================
// Client implementation
// ===========================================================================

static void client_buffers_free(void)
{
    if (client_tx_buf) {
        free(client_tx_buf);
        client_tx_buf = NULL;
    }
    if (client_raw_buf) {
        free(client_raw_buf);
        client_raw_buf = NULL;
    }
    for (int i = 0; i < COPLAY_QUEUE_DEPTH; i++) {
        if (client_rx_buf[i]) {
            free(client_rx_buf[i]);
            client_rx_buf[i] = NULL;
        }
    }
}

void rg_coplay_client_init(void)
{
    if (coplay_initialized)
        return;

    coplay_busy = true;
    usb_pins_release();

    client_tx_buf = heap_caps_calloc(1, COPLAY_CHUNK_SIZE,
                                     MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    client_raw_buf = heap_caps_malloc(COPLAY_FRAME_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    for (int i = 0; i < COPLAY_QUEUE_DEPTH; i++)
        client_rx_buf[i] = heap_caps_calloc(1, COPLAY_CHUNK_SIZE,
                                            MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);

    if (!client_tx_buf || !client_raw_buf || !client_rx_buf[0] || !client_rx_buf[1] || !client_rx_buf[2]) {
        RG_LOGE("coplay: out of DMA memory");
        client_buffers_free();
        coplay_busy = false;
        return;
    }

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = RG_NET_MOSI,
        .miso_io_num = RG_NET_MISO,
        .sclk_io_num = RG_NET_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = COPLAY_CHUNK_SIZE,
    };

    spi_slave_interface_config_t slave_cfg = {
        .spics_io_num = RG_NET_CS,
        .queue_size = COPLAY_QUEUE_DEPTH,
        .mode = 0,
        .flags = 0,
    };

    ESP_ERROR_CHECK(spi_slave_initialize(spi_host, &bus_cfg, &slave_cfg,
                                         SPI_DMA_CH_AUTO));

    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << RG_NET_HS),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&io_conf);

    client_pending_input = 0;
    coplay_initialized = true;
    coplay_connected = false;

    RG_LOGI("coplay: client ready (MOSI=%d MISO=%d SCK=%d CS=%d HS=%d)",
            RG_NET_MOSI, RG_NET_MISO, RG_NET_SCK, RG_NET_CS, RG_NET_HS);
}

bool rg_coplay_wait_for_host(int timeout_ms)
{
    if (!coplay_initialized)
        return false;

    int64_t deadline = (timeout_ms > 0)
        ? rg_system_timer() + (int64_t)timeout_ms * 1000
        : 0;

    while (timeout_ms < 0 || rg_system_timer() < deadline) {
        if (gpio_get_level(RG_NET_HS) == HS_ACTIVE) {
            uint8_t resp[COPLAY_HEADER_BYTES];
            if (client_handshake(resp) && resp[0] == COPLAY_PKT_HANDSHAKE) {
                coplay_connected = true;
                RG_LOGI("coplay: host connected");
                return true;
            }
            /* A failed handshake leaves a slave transaction queued; return so
             * client_run() deinitializes instead of retrying into an assert. */
            return false;
        }
        rg_task_delay(5);
    }

    return false;
}

bool rg_coplay_recv_frame(uint16_t *frame_buffer, int max_size,
                          int *width, int *height)
{
    if (!coplay_initialized || !coplay_connected || !frame_buffer ||
        !width || !height)
        return false;

    uint8_t hdr[COPLAY_FRAME_HDR_TOTAL] = {0};
    uint8_t tx[COPLAY_FRAME_HDR_TOTAL] = {0};
    tx[0] = (uint8_t)(client_pending_input & 0xFF);
    tx[1] = (uint8_t)((client_pending_input >> 8) & 0xFF);
    tx[2] = COPLAY_INPUT_MAGIC;

    // Wait for a valid frame header. If we were armed while the host was still
    // sending a chunk we may capture chunk bytes; try again until the next
    // header arrives.
    bool got_header = false;
    int64_t deadline = rg_system_timer() + (int64_t)5000 * 1000;

    while (rg_system_timer() < deadline) {
        spi_slave_transaction_t t = {
            .length = COPLAY_FRAME_HDR_TOTAL * 8,
            .tx_buffer = tx,
            .rx_buffer = hdr,
        };

        if (client_spi_xfer(&t) != ESP_OK) {
            RG_LOGE("coplay: header timeout");
            /* Keep the session alive: the host may simply not have produced a
             * frame yet. rg_coplay_client_run() will retry while HS is active. */
            return false;
        }

        if (hdr[0] == COPLAY_MAGIC0 && hdr[1] == COPLAY_MAGIC1) {
            got_header = true;
            break;
        }
    }

    if (!got_header) {
        RG_LOGE("coplay: no valid frame header");
        return false;
    }

    int w = hdr[2] | ((int)hdr[3] << 8);
    int h = hdr[4] | ((int)hdr[5] << 8);
    int format = hdr[6];

    if (w <= 0 || h <= 0 || w > 640 || h > 480) {
        RG_LOGE("coplay: bad frame size %dx%d", w, h);
        return false;
    }

    int bpp;
    if (format == RG_PIXEL_565_BE || format == RG_PIXEL_565_LE)
        bpp = 2;
    else if (format == RG_PIXEL_PAL565_BE || format == RG_PIXEL_PAL565_LE)
        bpp = 1;
    else {
        RG_LOGE("coplay: unsupported pixel format 0x%02x", format);
        return false;
    }

    uint32_t output_size = (uint32_t)w * h * 2;
    if ((int)output_size > max_size) {
        RG_LOGE("coplay: frame too big (%ld > %d)", (long)output_size, max_size);
        return false;
    }

    int stride = hdr[8] | ((int)hdr[9] << 8);
    if (stride < w * bpp)
        stride = w * bpp;
    uint32_t payload_size = (uint32_t)stride * h;
    if (payload_size > COPLAY_FRAME_SIZE) {
        RG_LOGE("coplay: payload too big (%ld)", (long)payload_size);
        return false;
    }

    if (bpp == 1) {
        uint16_t palette[256];
        memcpy(palette, hdr + COPLAY_FRAME_HDR_BYTES, sizeof(palette));
        for (int i = 0; i < 256; i++)
            client_palette[i] = (format == RG_PIXEL_PAL565_BE) ? swap16(palette[i]) : palette[i];
    }

    // The input sent in the header is one frame old; send the current one in
    // the chunk transactions (ignored by the host, but harmless).
    client_tx_buf[0] = tx[0];
    client_tx_buf[1] = tx[1];

    uint32_t nchunks = (payload_size + COPLAY_CHUNK_SIZE - 1) / COPLAY_CHUNK_SIZE;

    /* Keep transactions strictly one-at-a-time.  Queuing several chunks makes
     * spi_slave_transmit() assert when a queued transaction completes before
     * the header transaction it just queued. */
    for (uint32_t i = 0; i < nchunks; i++) {
        uint32_t off = i * COPLAY_CHUNK_SIZE;
        uint32_t len = payload_size - off;
        if (len > COPLAY_CHUNK_SIZE)
            len = COPLAY_CHUNK_SIZE;

        spi_slave_transaction_t t = {
            .length = len * 8,
            .tx_buffer = client_tx_buf,
            .rx_buffer = client_rx_buf[0],
        };

        if (client_spi_xfer(&t) != ESP_OK) {
            RG_LOGE("coplay: chunk timeout at %ld", (long)i);
            return false;
        }

        memcpy(client_raw_buf + off, client_rx_buf[0], len);
    }

    for (int y = 0; y < h; y++) {
        const uint8_t *src = client_raw_buf + (size_t)y * stride;
        uint16_t *dst = frame_buffer + (size_t)y * w;
        if (bpp == 1) {
            for (int x = 0; x < w; x++)
                dst[x] = client_palette[src[x]];
        } else if (format == RG_PIXEL_565_BE) {
            const uint16_t *s16 = (const uint16_t *)src;
            for (int x = 0; x < w; x++)
                dst[x] = swap16(s16[x]);
        } else {
            memcpy(dst, src, (size_t)w * 2);
        }
    }

    *width = w;
    *height = h;
    return true;
}

void rg_coplay_send_input(coplay_gamepad_t gamepad)
{
    client_pending_input = gamepad;
}

void rg_coplay_client_deinit(void)
{
    if (!coplay_initialized)
        return;

    coplay_connected = false;
    coplay_initialized = false;
    coplay_busy = false;
#ifdef DOCKER_MODE_PIN
    rg_docker_ignore_dock_until_low();
#endif

    spi_slave_free(spi_host);
    client_buffers_free();
    usb_pins_restore();

    RG_LOGI("coplay: client stopped");
}

// ===========================================================================
// Client main loop (called from the launcher)
// ===========================================================================
void rg_coplay_client_run(void)
{
    RG_LOGI("coplay: starting client");

    rg_display_clear(C_BLACK);
    rg_gui_draw_message("CoPlay Client\n\nInitializing...");

    rg_coplay_client_init();
    if (!coplay_initialized) {
        rg_gui_draw_message("CoPlay Client\n\nSPI init failed!");
        rg_task_delay(2000);
        return;
    }

    // Triple buffering: the display task can lag behind reception for a frame
    // or two. Two surfaces let it overwrite one still being scanned out, which
    // shows up as a few randomly shifted rows. Three gives enough slack.
    rg_surface_t *surfaces[3] = {
        rg_surface_create(COPLAY_FRAME_WIDTH, COPLAY_FRAME_HEIGHT, RG_PIXEL_565_LE, MEM_SLOW),
        rg_surface_create(COPLAY_FRAME_WIDTH, COPLAY_FRAME_HEIGHT, RG_PIXEL_565_LE, MEM_SLOW),
        rg_surface_create(COPLAY_FRAME_WIDTH, COPLAY_FRAME_HEIGHT, RG_PIXEL_565_LE, MEM_SLOW),
    };
    if (!surfaces[0] || !surfaces[1] || !surfaces[2]) {
        rg_gui_draw_message("CoPlay Client\n\nOut of memory!");
        if (surfaces[0]) rg_surface_free(surfaces[0]);
        if (surfaces[1]) rg_surface_free(surfaces[1]);
        if (surfaces[2]) rg_surface_free(surfaces[2]);
        rg_coplay_client_deinit();
        rg_task_delay(2000);
        return;
    }

    rg_display_set_geometry(COPLAY_FRAME_WIDTH, COPLAY_FRAME_HEIGHT,
                            &(rg_margins_t){0, 0, 0, 0});

    rg_gui_draw_message("CoPlay Client\n\nWaiting for host...\n(Press B to cancel)");

    int64_t deadline = rg_system_timer() + (int64_t)30000 * 1000;
    bool host_found = false;

    while (rg_system_timer() < deadline) {
        if (rg_coplay_wait_for_host(100)) {
            host_found = true;
            break;
        }
        if (rg_input_read_gamepad() & (RG_KEY_B | RG_KEY_MENU | RG_KEY_OPTION))
            break;
    }

    if (!host_found) {
        rg_gui_draw_message("CoPlay Client\n\nConnection cancelled!");
        rg_task_delay(1500);
        rg_surface_free(surfaces[0]);
        rg_surface_free(surfaces[1]);
        rg_surface_free(surfaces[2]);
        rg_coplay_client_deinit();
        return;
    }

    /* Do NOT clear/draw/delay here: the host may already be sending its first
     * frame header.  Missing that header makes every following 528-byte
     * transaction land inside a payload chunk, so the client would print
     * "no valid frame header" forever and stay on the Connected screen. */
    int rx_index = 0;
    while (coplay_connected) {
        int rx_w = 0, rx_h = 0;
        rg_surface_t *surface = surfaces[rx_index];

        /* Don't overwrite a surface while the display task is still consuming
         * a previous submit; otherwise a late row can appear shifted. */
        while (rg_display_is_busy())
            rg_task_delay(1);

        if (!rg_coplay_recv_frame((uint16_t *)surface->data, COPLAY_FRAME_SIZE,
                                  &rx_w, &rx_h)) {
            /* RG_NET_HS is a transaction strobe, not a "connected" level: the
             * host drops it between frames.  Do not treat that as a disconnect. */
            if (rg_input_read_gamepad() & (RG_KEY_B | RG_KEY_START | RG_KEY_MENU | RG_KEY_OPTION))
                break;
            rg_task_delay(10);
            continue;
        }

        if (rx_w != surface->width || rx_h != surface->height) {
            // Keep the display geometry at the native screen size. The display
            // task then centers/scales the received surface exactly like the
            // host does, instead of pinning a smaller screen to the top-left.
            surface->width = rx_w;
            surface->height = rx_h;
            surface->stride = rx_w * 2;
        }

        rg_display_submit(surface, 0);
        rx_index = (rx_index + 1) % 3;

        coplay_gamepad_t gamepad = (coplay_gamepad_t)rg_input_read_gamepad();
        rg_coplay_send_input(gamepad);

        if ((gamepad & (RG_KEY_MENU | RG_KEY_OPTION)) ||
            ((gamepad & RG_KEY_B) && (gamepad & RG_KEY_START))) {
            RG_LOGI("coplay: client exit requested");
            break;
        }
    }

    rg_gui_draw_message("CoPlay Client\n\nDisconnected.");
    rg_task_delay(1000);

    rg_surface_free(surfaces[0]);
    rg_surface_free(surfaces[1]);
    rg_surface_free(surfaces[2]);
    rg_coplay_client_deinit();
}

// ===========================================================================
// Host session wrapper (called from the emulator game menu)
// ===========================================================================
void rg_coplay_host_start(void)
{
    RG_LOGI("coplay: starting host");

    rg_display_clear(C_BLACK);
    rg_gui_draw_message("CoPlay Host\n\nInitializing...");

    rg_coplay_host_init();
    if (!coplay_initialized) {
        rg_gui_draw_message("CoPlay Host\n\nSPI init failed!");
        rg_task_delay(1500);
        return;
    }

    rg_gui_draw_message("CoPlay Host\n\nWaiting for client...\n(Press B to cancel)");

    int64_t deadline = rg_system_timer() + (int64_t)60000 * 1000;
    bool connected = false;

    while (rg_system_timer() < deadline) {
        if (rg_coplay_wait_for_client(200)) {
            connected = true;
            break;
        }
        if (rg_input_read_gamepad() & (RG_KEY_B | RG_KEY_MENU | RG_KEY_OPTION))
            break;
    }

    if (!connected) {
        rg_gui_draw_message("CoPlay Host\n\nCancelled.");
        rg_task_delay(1000);
        rg_coplay_host_deinit();
        return;
    }

    rg_display_clear(C_BLACK);
    rg_gui_draw_message("CoPlay Host\n\nClient connected!\n\nP2 Ready!");
    /* Keep the host quiet until the client has queued its first header
     * transaction; otherwise the header is lost and the client reads chunks
     * forever as "no valid frame header". */
    rg_task_delay(1000);
}

#else // !defined(RG_NET_SPI_HOST)

// Stub implementations when no SPI host configured
bool rg_coplay_busy(void) { return false; }
void rg_coplay_host_init(void) {}
bool rg_coplay_wait_for_client(int timeout_ms) { return false; }
void rg_coplay_send_frame(uint16_t *frame_buffer, int width, int height, coplay_gamepad_t *client_input) {}
void rg_coplay_send_surface(const rg_surface_t *surface, coplay_gamepad_t *client_input) {}
bool rg_coplay_is_client_connected(void) { return false; }
void rg_coplay_host_deinit(void) {}
void rg_coplay_host_start(void) {}
void rg_coplay_client_init(void) {}
bool rg_coplay_wait_for_host(int timeout_ms) { return false; }
bool rg_coplay_recv_frame(uint16_t *frame_buffer, int max_size, int *width, int *height) { return false; }
void rg_coplay_send_input(coplay_gamepad_t gamepad) {}
void rg_coplay_client_deinit(void) {}
void rg_coplay_client_run(void) {}

#endif // defined(RG_NET_SPI_HOST)
