/*
 * rg_docker.c - boot-time dock detection (mode pin only)
 *
 * DOCKER_MODE_PIN high means a control board / dock is attached. retro-go
 * hands over to the factory (aiAgent) image; it no longer talks to the
 * control board over UART. aiAgent decides car/dock behavior itself.
 *
 * GPIO19/20 are the native USB D-/D+ pins. If either is high when the mode
 * pin is high, aiAgent is asked to start in USB Display mode, otherwise it
 * starts in its normal Agent mode.
 */

#include "rg_docker.h"
#include "rg_system.h"
#include "libs/netplay/rg_coplay.h"

#if defined(DOCKER_MODE_PIN)

#include <stdio.h>
#include <driver/gpio.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <nvs.h>
#include <nvs_flash.h>

/* The dual-boot bootloader (aiAgent) looks for "AIA1" in otadata. */
#define AIAGENT_OTA_MAGIC        0x41494131u

/* ESP32-S3 native USB D-/D+. */
#define DOCKER_USB_PIN_DM        GPIO_NUM_19
#define DOCKER_USB_PIN_DP        GPIO_NUM_20

/*
 * A manual "launch aiAgent" from the launcher/apps must not be mistaken for a
 * dock event by aiAgent, otherwise it would immediately bounce back.
 */
void rg_docker_set_manual_aiagent(bool manual)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("docker", NVS_READWRITE, &h);

    if (err == ESP_ERR_NVS_NOT_INITIALIZED) {
        nvs_flash_init();
        err = nvs_open("docker", NVS_READWRITE, &h);
    }
    if (err == ESP_OK) {
        nvs_set_i32(h, "manual", manual ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    } else {
        RG_LOGW("docker: cannot store manual flag: %s", esp_err_to_name(err));
    }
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

/*
 * Remember which retro-go app was running so aiAgent can return to it instead
 * of always restarting the launcher. The app's ROM/args stay in NS_BOOT.
 */
static void save_resume_app(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const char *label = (running && running->label[0]) ? running->label : "launcher";
    nvs_handle_t h;
    esp_err_t err = nvs_open("docker", NVS_READWRITE, &h);

    if (err == ESP_ERR_NVS_NOT_INITIALIZED) {
        nvs_flash_init();
        err = nvs_open("docker", NVS_READWRITE, &h);
    }
    if (err == ESP_OK) {
        nvs_set_str(h, "resume_part", label);
        nvs_commit(h);
        nvs_close(h);
        RG_LOGI("docker: resume app saved: %s", label);
    } else {
        RG_LOGW("docker: cannot save resume app: %s", esp_err_to_name(err));
    }
}

static volatile bool s_ignore_dock_until_low;

void rg_docker_ignore_dock_until_low(void)
{
    s_ignore_dock_until_low = true;
}

bool rg_docker_check_and_switch(void)
{
    /* CoPlay uses GPIO3 as SPI CS; it is not a dock request while a session
     * is running. */
    if (rg_coplay_busy())
        return false;

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << DOCKER_MODE_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    gpio_config(&io);
    rg_task_delay(5);

    /* GPIO3 idles high after CoPlay (CS). Keep ignoring it until a real
     * undock is seen (low), then resume normal dock detection. */
    if (s_ignore_dock_until_low) {
        if (gpio_get_level(DOCKER_MODE_PIN) == 0)
            s_ignore_dock_until_low = false;
        return false;
    }

    if (gpio_get_level(DOCKER_MODE_PIN) == 0)
        return false;

    /* aiAgent owns the dock mode decision (type -> car/dock, GPIO20). */
    save_resume_app();
    RG_LOGI("docker: DOCKER_MODE_PIN high -> booting aiAgent");
    if (request_aiagent_boot()) {
        RG_LOGI("docker: booting aiAgent");
        esp_restart();
    }
    return false;
}

void rg_docker_debug_run(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << DOCKER_MODE_PIN) |
                        (1ULL << DOCKER_USB_PIN_DM) |
                        (1ULL << DOCKER_USB_PIN_DP),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&io);

    for (;;) {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "DOCKER (mode pin only)\n"
                 "GPIO%d MODE = %d\n"
                 "GPIO%d D-   = %d\n"
                 "GPIO%d D+   = %d\n"
                 "B=exit",
                 DOCKER_MODE_PIN, gpio_get_level(DOCKER_MODE_PIN),
                 DOCKER_USB_PIN_DM, gpio_get_level(DOCKER_USB_PIN_DM),
                 DOCKER_USB_PIN_DP, gpio_get_level(DOCKER_USB_PIN_DP));
        rg_gui_draw_message("%s", buf);

        if (rg_input_read_gamepad() & RG_KEY_B)
            break;
        rg_task_delay(100);
    }

    gpio_reset_pin(DOCKER_MODE_PIN);
    gpio_reset_pin(DOCKER_USB_PIN_DM);
    gpio_reset_pin(DOCKER_USB_PIN_DP);
}

#else

void rg_docker_set_manual_aiagent(bool manual)
{
    (void)manual;
}

bool rg_docker_check_and_switch(void)
{
    return false;
}

void rg_docker_debug_run(void)
{
    rg_gui_draw_message("DOCKER_MODE_PIN not defined");
    rg_task_delay(1500);
}

#endif
