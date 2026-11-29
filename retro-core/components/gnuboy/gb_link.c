/*
 * Minimal GB/GBC link-cable transport over the rg_net SPI pins.
 *
 * Runtime role version: both master and slave code paths are compiled into
 * one firmware. The core's options menu selects Off / Host / Client and
 * stores GBLinkRole in NVS; gnuboy reads it at game start.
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
#define GB_LINK_HS    RG_NET_HS

#ifndef GB_LINK_TIMEOUT_US
#define GB_LINK_TIMEOUT_US 20000
#endif

static int s_role = GB_LINK_OFF;
static bool s_initialized = false;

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
    gpio_reset_pin(GB_LINK_HS);

    if (s_role == GB_LINK_MASTER)
    {
        gpio_config_t out = {
            .pin_bit_mask = (1ULL << GB_LINK_SCK) | (1ULL << GB_LINK_MOSI),
            .mode = GPIO_MODE_OUTPUT,
        };
        gpio_config_t in = {
            .pin_bit_mask = (1ULL << GB_LINK_MISO) | (1ULL << GB_LINK_HS),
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
            .pin_bit_mask = (1ULL << GB_LINK_MISO) | (1ULL << GB_LINK_HS),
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
        gpio_set_level(GB_LINK_HS, 0);
        gpio_set_level(GB_LINK_MISO, 0);
    }

    RG_LOGI("GB link: role=%s pins SCK=%d MOSI=%d MISO=%d HS=%d",
            s_role == GB_LINK_MASTER ? "host/master" : "client/slave",
            GB_LINK_SCK, GB_LINK_MOSI, GB_LINK_MISO, GB_LINK_HS);
}

uint8_t rg_gblink_exchange(uint8_t out)
{
    if (!s_initialized)
        rg_gblink_init();

    if (!rg_gblink_active())
        return 0xFF;

    if (s_role == GB_LINK_MASTER)
    {
        if (!wait_level(GB_LINK_HS, 1, GB_LINK_TIMEOUT_US))
            return 0xFF;

        uint8_t in = 0;
        for (int bit = 7; bit >= 0; --bit)
        {
            gpio_set_level(GB_LINK_MOSI, (out >> bit) & 1);
            esp_rom_delay_us(1);
            gpio_set_level(GB_LINK_SCK, 1);
            esp_rom_delay_us(1);
            if (gpio_get_level(GB_LINK_MISO))
                in |= 1u << bit;
            gpio_set_level(GB_LINK_SCK, 0);
            esp_rom_delay_us(1);
        }
        wait_level(GB_LINK_HS, 0, 2000);
        return in;
    }

    /* Slave: present bit 7 first, then shift on each clock low. */
    gpio_set_level(GB_LINK_MISO, (out >> 7) & 1);
    gpio_set_level(GB_LINK_HS, 1);

    uint8_t in = 0;
    for (int bit = 7; bit >= 0; --bit)
    {
        if (!wait_level(GB_LINK_SCK, 1, GB_LINK_TIMEOUT_US))
        {
            gpio_set_level(GB_LINK_HS, 0);
            return 0xFF;
        }
        if (gpio_get_level(GB_LINK_MOSI))
            in |= 1u << bit;

        if (!wait_level(GB_LINK_SCK, 0, GB_LINK_TIMEOUT_US))
        {
            gpio_set_level(GB_LINK_HS, 0);
            return 0xFF;
        }
        if (bit > 0)
            gpio_set_level(GB_LINK_MISO, (out >> (bit - 1)) & 1);
    }

    gpio_set_level(GB_LINK_HS, 0);
    return in;
}
