/*
 * Minimal GB/GBC link-cable transport over the rg_net SPI pins.
 *
 * Runtime role version: one firmware contains both host and client paths.
 * The role is selected in the core options (CoPlay Link = Off/Host/Client)
 * and stored in NVS as GBLinkRole.
 *
 * CoPlay's HS line is host -> client only on the control-board cable, so it
 * is not used. Instead the client uses MISO as a ready level and both sides
 * exchange one 9-bit frame per GB serial byte:
 *
 *   bit 0: always 1 from the client (ready), ignored by the host
 *   bits 1..8: the 8 data bits, LSB first (Game Boy link order)
 *
 * The host waits for MISO to go high before clocking, so there is exactly one
 * frame per GB transfer and no extra poll byte to get out of alignment.
 */

#include "gb_link.h"

#include <rg_system.h>
#include <driver/gpio.h>
#include <esp_timer.h>
#include <esp_rom_sys.h>
#include <soc/soc_caps.h>

#if SOC_USB_SERIAL_JTAG_SUPPORTED
#include <hal/usb_serial_jtag_ll.h>
#endif

#define GB_LINK_SCK   RG_NET_SCK
#define GB_LINK_MOSI  RG_NET_MOSI
#define GB_LINK_MISO  RG_NET_MISO

#ifndef GB_LINK_TIMEOUT_US
#define GB_LINK_TIMEOUT_US 500000
#endif

static int s_role = GB_LINK_OFF;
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
    return s_role != GB_LINK_OFF;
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

static bool master_frame(uint8_t out, uint8_t *in)
{
    // If the previous frame ended with a 1, MISO is still high until the
    // client releases it. Wait briefly so that last data bit is not mistaken
    // for the next frame's ready marker. If it is already high because the
    // client is already waiting for the next byte, the timeout is harmless.
    if (s_last_miso_high)
        wait_level(GB_LINK_MISO, 0, 200);

    // Wait for the client to raise MISO (ready for the next transfer).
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

    // bit 0 is the ready marker, bits 1..8 are the data byte.
    *in = (uint8_t)(bits >> 1);
    return (bits & 1) != 0;
}

static bool slave_frame(uint8_t out, uint8_t *in)
{
    // MISO high means ready. The host waits for this before its first clock.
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

void rg_gblink_init(void)
{
    if (s_initialized)
        return;
    s_initialized = true;

    if (s_role == GB_LINK_OFF)
        return;

#if SOC_USB_SERIAL_JTAG_SUPPORTED
    /* GPIO19/20 are the USB D-/D+ pads; release them for the link. */
    usb_serial_jtag_ll_phy_enable_pad(false);
    usb_serial_jtag_pull_override_vals_t no_pulls = {0};
    usb_serial_jtag_ll_phy_enable_pull_override(&no_pulls);
#endif

    gpio_reset_pin(GB_LINK_SCK);
    gpio_reset_pin(GB_LINK_MOSI);
    gpio_reset_pin(GB_LINK_MISO);

    if (s_role == GB_LINK_MASTER)
    {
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
    else
    {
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

    RG_LOGI("GB link: role=%s pins SCK=%d MOSI=%d MISO=%d",
            s_role == GB_LINK_MASTER ? "host/master" : "client/slave",
            GB_LINK_SCK, GB_LINK_MOSI, GB_LINK_MISO);
}

uint8_t rg_gblink_exchange(uint8_t out)
{
    if (!s_initialized)
        rg_gblink_init();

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
