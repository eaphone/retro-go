/*
 * Minimal GB/GBC link-cable transport over the rg_net SPI pins.
 *
 * Roles are negotiated automatically. At game start both machines try to be
 * host or client with a random choice once per second. If one is host and the
 * other is client, a one-frame handshake succeeds and both keep that role.
 * No option needs to be selected beforehand.
 *
 * Data frame (one per GB serial byte):
 *   bit 0: 1 from the client (ready), ignored by the host
 *   bits 1..8: the 8 data bits, LSB first
 *
 * CoPlay's HS line is host -> client only on the control-board cable, so it
 * is not used; the client uses MISO as the ready level.
 */

#include "gba_link.h"

#include <rg_system.h>
#include <driver/gpio.h>
#include <esp_timer.h>
#include <esp_rom_sys.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <soc/soc_caps.h>

#if SOC_USB_SERIAL_JTAG_SUPPORTED
#include <hal/usb_serial_jtag_ll.h>
#endif

#define GB_LINK_SCK   RG_NET_SCK
#define GB_LINK_MOSI  RG_NET_MOSI
#define GB_LINK_MISO  RG_NET_MISO

#ifndef GB_LINK_TIMEOUT_US
#define GB_LINK_TIMEOUT_US 900000
#endif

#define GB_LINK_NEGOTIATE_HOST  0x5A
#define GB_LINK_NEGOTIATE_CLIENT 0xA5

static volatile int s_role = GB_LINK_OFF;
static bool s_initialized = false;
static bool s_last_miso_high = false;

void rg_gblink_set_role(int role)
{
    if (role < GB_LINK_OFF || role > GB_LINK_SLAVE)
        role = GB_LINK_OFF;
    s_role = role;
}

int rg_gblink_get_role(void)
{
    return s_role;
}

bool rg_gblink_active(void)
{
    return s_initialized && s_role != GB_LINK_OFF;
}

static bool wait_level(int pin, int level, int timeout_us)
{
    int64_t deadline = esp_timer_get_time() + timeout_us;
    while (gpio_get_level(pin) != level)
    {
        if (esp_timer_get_time() >= deadline)
            return false;
        esp_rom_delay_us(1);
    }
    return true;
}

static void pins_release(void)
{
    gpio_set_direction(GB_LINK_SCK, GPIO_MODE_INPUT);
    gpio_set_direction(GB_LINK_MOSI, GPIO_MODE_INPUT);
    gpio_set_direction(GB_LINK_MISO, GPIO_MODE_INPUT);
}

static void pins_host(void)
{
    gpio_reset_pin(GB_LINK_SCK);
    gpio_reset_pin(GB_LINK_MOSI);
    gpio_reset_pin(GB_LINK_MISO);

    gpio_config_t out = {
        .pin_bit_mask = (1ULL << GB_LINK_SCK) | (1ULL << GB_LINK_MOSI),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config_t in = {
        .pin_bit_mask = (1ULL << GB_LINK_MISO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    gpio_config(&out);
    gpio_config(&in);
    gpio_set_level(GB_LINK_SCK, 0);
    gpio_set_level(GB_LINK_MOSI, 0);
}

static void pins_client(void)
{
    gpio_reset_pin(GB_LINK_SCK);
    gpio_reset_pin(GB_LINK_MOSI);
    gpio_reset_pin(GB_LINK_MISO);

    gpio_config_t out = {
        .pin_bit_mask = (1ULL << GB_LINK_MISO),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config_t in = {
        .pin_bit_mask = (1ULL << GB_LINK_SCK) | (1ULL << GB_LINK_MOSI),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    gpio_config(&out);
    gpio_config(&in);
    gpio_set_level(GB_LINK_MISO, 0);
}

static bool master_frame(uint8_t out, uint8_t *in)
{
    // If the previous frame ended with a 1, MISO is still high until the
    // client releases it. Wait briefly so that last data bit is not mistaken
    // for the next frame's ready marker.
    if (s_last_miso_high)
        wait_level(GB_LINK_MISO, 0, 200);

    if (!wait_level(GB_LINK_MISO, 1, GB_LINK_TIMEOUT_US))
        return false;

    uint16_t bits = 0;
    for (int i = 0; i < 9; ++i)
    {
        gpio_set_level(GB_LINK_MOSI, i == 0 ? 0 : (out >> (i - 1)) & 1);
        esp_rom_delay_us(5);
        gpio_set_level(GB_LINK_SCK, 1);
        esp_rom_delay_us(5);
        if (gpio_get_level(GB_LINK_MISO))
            bits |= 1u << i;
        gpio_set_level(GB_LINK_SCK, 0);
        esp_rom_delay_us(5);
    }

    s_last_miso_high = (bits & (1u << 8)) != 0;
    *in = (uint8_t)(bits >> 1);
    return (bits & 1) != 0;
}

static bool slave_frame(uint8_t out, uint8_t *in)
{
    gpio_set_level(GB_LINK_MISO, 1);

    uint16_t bits = 0;
    for (int i = 0; i < 9; ++i)
    {
        if (!wait_level(GB_LINK_SCK, 1, GB_LINK_TIMEOUT_US))
        {
            gpio_set_level(GB_LINK_MISO, 0);
            return false;
        }
        if (i > 0 && gpio_get_level(GB_LINK_MOSI))
            bits |= 1u << (i - 1);
        if (!wait_level(GB_LINK_SCK, 0, GB_LINK_TIMEOUT_US))
        {
            gpio_set_level(GB_LINK_MISO, 0);
            return false;
        }

        if (i == 0)
            gpio_set_level(GB_LINK_MISO, out & 1);
        else if (i < 8)
            gpio_set_level(GB_LINK_MISO, (out >> i) & 1);
    }

    gpio_set_level(GB_LINK_MISO, 0);
    *in = (uint8_t)bits;
    return true;
}

static void auto_task(void *arg)
{
    (void)arg;

    for (;;)
    {
        if (s_role != GB_LINK_OFF)
            break;

        uint8_t reply = 0;
        bool ok = false;

        if (esp_random() & 1)
        {
            pins_host();
            ok = master_frame(GB_LINK_NEGOTIATE_HOST, &reply) &&
                 reply == GB_LINK_NEGOTIATE_CLIENT;
            if (ok)
            {
                s_role = GB_LINK_MASTER;
                rg_gblink_init();
                break;
            }
        }
        else
        {
            pins_client();
            ok = slave_frame(GB_LINK_NEGOTIATE_CLIENT, &reply) &&
                 reply == GB_LINK_NEGOTIATE_HOST;
            if (ok)
            {
                s_role = GB_LINK_SLAVE;
                rg_gblink_init();
                break;
            }
        }

        pins_release();
        vTaskDelay(pdMS_TO_TICKS(100)); // one attempt per second (900ms + 100ms)
    }

    vTaskDelete(NULL);
}

void rg_gblink_start_auto(void)
{
    if (s_role != GB_LINK_OFF || s_initialized)
        return;
    xTaskCreatePinnedToCore(auto_task, "gb_link_auto", 4096, NULL, 1, NULL, 0);
}

void rg_gblink_init(void)
{
    if (s_initialized)
        return;

    if (s_role == GB_LINK_OFF)
        return;

    s_initialized = true;

#if SOC_USB_SERIAL_JTAG_SUPPORTED
    /* GPIO19/20 are the USB D-/D+ pads; release them for the link. */
    usb_serial_jtag_ll_phy_enable_pad(false);
    usb_serial_jtag_pull_override_vals_t no_pulls = {0};
    usb_serial_jtag_ll_phy_enable_pull_override(&no_pulls);
#endif

    if (s_role == GB_LINK_MASTER)
        pins_host();
    else
        pins_client();

    RG_LOGI("GB link: role=%s pins SCK=%d MOSI=%d MISO=%d",
            s_role == GB_LINK_MASTER ? "host/master" : "client/slave",
            GB_LINK_SCK, GB_LINK_MOSI, GB_LINK_MISO);
}

uint8_t rg_gblink_exchange(uint8_t out)
{
    if (!rg_gblink_active())
        return 0xFF;

    uint8_t in = 0;

    if (s_role == GB_LINK_MASTER)
    {
        if (!master_frame(out, &in))
            return 0xFF;
    }
    else
    {
        if (!slave_frame(out, &in))
            return 0xFF;
    }

    return in;
}

bool gba_link_is_master(void)
{
    return rg_gblink_get_role() == GB_LINK_MASTER;
}

uint16_t gba_link_exchange16(uint16_t out)
{
    uint8_t lo = rg_gblink_exchange((uint8_t)(out & 0xFF));
    uint8_t hi = rg_gblink_exchange((uint8_t)(out >> 8));
    return (uint16_t)lo | ((uint16_t)hi << 8);
}
