#include <rg_system.h>
#include <rg_utils.h>
#include <rg_coplay.h>
#include <stdio.h>
#include <stdlib.h>

#include "../components/gbsp-libretro/common.h"
#include "../components/gbsp-libretro/memmap.h"
#include "../components/gbsp-libretro/sound.h"
#include "../components/gbsp-libretro/gba_memory.h"
#include "../components/gbsp-libretro/gba_cc_lut.h"
#include "../components/gbsp-libretro/input.h"

#define AUDIO_SAMPLE_RATE (GBA_SOUND_FREQUENCY)
#define AUDIO_BUFFER_LENGTH (AUDIO_SAMPLE_RATE / 60 + 1)

u32 idle_loop_target_pc = 0xFFFFFFFF;
u32 translation_gate_target_pc[MAX_TRANSLATION_GATES];
u32 translation_gate_targets = 0;
boot_mode selected_boot_mode = boot_game;

u32 skip_next_frame = 0;
int sprite_limit = 1;

// CoPlay multiplayer state
#ifdef COPLAY_ENABLED
static bool coplay_active = false;
static uint16_t coplay_p2_input = 0;
#endif

gbsp_memory_t *gbsp_memory;

static rg_surface_t *updates[2];
static rg_surface_t *currentUpdate;
static rg_app_t *app;

static const char *SETTING_SOUND_EMULATION = "sound";
static void *gba_save_buffer = NULL;

void netpacket_poll_receive()
{
}

void netpacket_send(uint16_t client_id, const void *buf, size_t len)
{
}

static bool screenshot_handler(const char *filename, int width, int height)
{
    return rg_surface_save_image_file(currentUpdate, filename, width, height);
}

static bool save_state_handler(const char *filename)
{
    RG_LOGW("Free internal heap: %d\n", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    RG_LOGW("Free SPIRAM: %d\n", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    size_t buffer_len = GBA_STATE_MEM_SIZE;
    //void *buffer = rg_alloc(buffer_len, MEM_ANY);
    //if (!buffer)
    //    return false;
    gba_save_state(gba_save_buffer);
    bool success = rg_storage_write_file(filename, gba_save_buffer, buffer_len, 0);
    //free(buffer);
    return success;
}

static bool load_state_handler(const char *filename)
{
    size_t buffer_len = GBA_STATE_MEM_SIZE;
    //void *buffer = malloc(buffer_len);
    //if (!buffer)
    //    return false;
    bool success = rg_storage_read_file(filename, &gba_save_buffer, &buffer_len, RG_FILE_USER_BUFFER)
                    && gba_load_state(gba_save_buffer);
    //free(buffer);
    return success;
}

static bool reset_handler(bool hard)
{
    reset_gba();
    return true;
}

static void event_handler(int event, void *arg)
{
    if (event == RG_EVENT_REDRAW)
    {
        rg_display_submit(currentUpdate, 0);
    }
}

int16_t input_cb(unsigned port, unsigned device, unsigned index, unsigned id)
{
    // RG_LOGI("%u, %u, %u, %u", port, device, index, id);
    uint32_t joystick = rg_input_read_gamepad();
    int16_t val = 0;
    if (joystick & RG_KEY_DOWN) val |= (1 << RETRO_DEVICE_ID_JOYPAD_DOWN);
    if (joystick & RG_KEY_UP) val |= (1 << RETRO_DEVICE_ID_JOYPAD_UP);
    if (joystick & RG_KEY_LEFT) val |= (1 << RETRO_DEVICE_ID_JOYPAD_LEFT);
    if (joystick & RG_KEY_RIGHT) val |= (1 << RETRO_DEVICE_ID_JOYPAD_RIGHT);
    if (joystick & RG_KEY_START) val |= (1 << RETRO_DEVICE_ID_JOYPAD_START);
    if (joystick & RG_KEY_SELECT && joystick & RG_KEY_START) val |= (1 << RETRO_DEVICE_ID_JOYPAD_SELECT);
    if (joystick & RG_KEY_B) val |= (1 << RETRO_DEVICE_ID_JOYPAD_B);
    if (joystick & RG_KEY_A) val |= (1 << RETRO_DEVICE_ID_JOYPAD_A);
    if (joystick & RG_KEY_MENU) val |= (1 << RETRO_DEVICE_ID_JOYPAD_L);
    if (joystick & RG_KEY_OPTION) val |= (1 << RETRO_DEVICE_ID_JOYPAD_R);
    return val;
}

void set_fastforward_override(bool fastforward)
{
}

static rg_gui_event_t sound_toggle_cb(rg_gui_option_t *option, rg_gui_event_t event)
{
    if (event == RG_DIALOG_PREV || event == RG_DIALOG_NEXT)
    {
        sound_master_enable = !sound_master_enable;
        rg_settings_set_number(NS_APP, SETTING_SOUND_EMULATION, sound_master_enable);
    }

    strcpy(option->value, sound_master_enable ? _("On") : _("Off"));

    return RG_DIALOG_VOID;
}

static rg_gui_event_t coplay_link_cb(rg_gui_option_t *option, rg_gui_event_t event)
{
    static const char *names[] = {"Off", "Host", "Client"};
    int role = rg_settings_get_number(NS_APP, "GBLinkRole", 0);
    if (role < 0 || role > 2)
        role = 0;

    if (event == RG_DIALOG_PREV)
        role = (role + 2) % 3;
    else if (event == RG_DIALOG_NEXT || event == RG_DIALOG_ENTER)
        role = (role + 1) % 3;

    if (event == RG_DIALOG_PREV || event == RG_DIALOG_NEXT || event == RG_DIALOG_ENTER)
    {
        rg_settings_set_number(NS_APP, "GBLinkRole", role);
        rg_settings_commit();
    }

    strcpy(option->value, names[role]);
    return RG_DIALOG_VOID;
}

static void options_handler(rg_gui_option_t *dest)
{
    *dest++ = (rg_gui_option_t){0, _("Audio enable"), "-", RG_DIALOG_FLAG_NORMAL, &sound_toggle_cb};
    *dest++ = (rg_gui_option_t){0, _("CoPlay Link"), "-", RG_DIALOG_FLAG_NORMAL, &coplay_link_cb};
    *dest++ = (rg_gui_option_t)RG_DIALOG_END;
}

void app_main(void)
{
    app = rg_system_init(&(const rg_config_t){
        .sampleRate = AUDIO_SAMPLE_RATE,
        .frameRate = 60,
        .storageRequired = true,
        .romRequired = true,
        .handlers = {
            .loadState = &load_state_handler,
            .saveState = &save_state_handler,
            .reset = &reset_handler,
            .screenshot = &screenshot_handler,
            .event = &event_handler,
            .options = &options_handler,
        },
    });
    printf("gbsp: app_main START, romPath=%s\n", app->romPath ? app->romPath : "(null)");
    gba_save_buffer = rg_alloc(GBA_STATE_MEM_SIZE, MEM_ANY);
    printf("gbsp: gba_save_buffer=%p\n", gba_save_buffer);
    printf("gbsp: rg_system_init returned, app=%p configNs=%s\n", app, app ? app->configNs : "?");
    // rg_system_set_overclock(2);

    sound_master_enable = rg_settings_get_number(NS_APP, SETTING_SOUND_EMULATION, true);
    printf("gbsp: sound_master_enable=%d\n", sound_master_enable);

    printf("gbsp: creating surface\n");
    updates[0] = rg_surface_create(GBA_SCREEN_WIDTH, GBA_SCREEN_HEIGHT + 1, RG_PIXEL_565_LE, MEM_FAST);
    printf("gbsp: surface=%p\n", updates[0]);
    updates[0]->height = GBA_SCREEN_HEIGHT;
    // updates[1] = rg_surface_create(GBA_SCREEN_WIDTH, GBA_SCREEN_HEIGHT + 1, RG_PIXEL_565_LE, MEM_FAST);
    // updates[1]->height = GBA_SCREEN_HEIGHT;
    currentUpdate = updates[0];

    gba_screen_pixels = currentUpdate->data;

    gbsp_memory = rg_alloc(sizeof(*gbsp_memory), MEM_ANY);
    printf("gbsp: gbsp_memory=%p\n", gbsp_memory);
    RG_LOGI("gbsp_memory=%p", gbsp_memory);

    libretro_supports_bitmasks = true;
    retro_set_input_state(input_cb);
    init_gamepak_buffer();
    init_sound();
    // load_bios(RG_BASE_PATH_BIOS "/gba_bios.bin");

    printf("gbsp: calling load_gamepak romPath=%s\n", app->romPath ?: "(null)");
    memset(gamepak_backup, 0xff, sizeof(gamepak_backup));
    if (load_gamepak(NULL, app->romPath, FEAT_DISABLE, FEAT_DISABLE, SERIAL_MODE_DISABLED) != 0)
    {
        RG_PANIC("Could not load the game file.");
    }

    RG_LOGI("reset_gba");
    reset_gba();

    if (app->bootFlags & RG_BOOT_RESUME)
    {
        RG_LOGI("load_state");
        rg_emu_load_state(app->saveSlot);
    }

    RG_LOGI("emulation loop");

    rg_audio_sample_t mixbuffer[AUDIO_BUFFER_LENGTH] = {0};

    while (true)
    {
        // RG_TIMER_INIT();
        const int64_t startTime = rg_system_timer();
        uint32_t joystick = rg_input_read_gamepad();

    #ifdef COPLAY_ENABLED
        // If coplay is active, send frame to client and get P2 input
        if (coplay_active) {
            rg_coplay_send_surface(currentUpdate, &coplay_p2_input);
        }
    #endif

        if (joystick & RG_KEY_SELECT){
            if (joystick & (RG_KEY_MENU | RG_KEY_OPTION))
            {
                if (joystick & RG_KEY_MENU)
                    rg_gui_game_menu();
                else
                    rg_gui_options_menu();
                memset(&mixbuffer, 0, sizeof(mixbuffer));
            #ifdef COPLAY_ENABLED
                // Check if coplay was activated from the menu
                if (rg_coplay_is_client_connected()) {
                    coplay_active = true;
                    RG_LOGI("gbsp: CoPlay host mode activated");
                }
            #endif
                continue;
            }
        }

        update_input();

    #ifdef COPLAY_ENABLED
        // Map coplay P2 input to GBA button bitmask
        if (coplay_active && coplay_p2_input) {
            u32 gba_p2 = 0;
            if (coplay_p2_input & RG_KEY_A)      gba_p2 |= BUTTON_A;
            if (coplay_p2_input & RG_KEY_B)      gba_p2 |= BUTTON_B;
            if (coplay_p2_input & RG_KEY_SELECT) gba_p2 |= BUTTON_SELECT;
            if (coplay_p2_input & RG_KEY_START)  gba_p2 |= BUTTON_START;
            if (coplay_p2_input & RG_KEY_RIGHT)  gba_p2 |= BUTTON_RIGHT;
            if (coplay_p2_input & RG_KEY_LEFT)   gba_p2 |= BUTTON_LEFT;
            if (coplay_p2_input & RG_KEY_UP)     gba_p2 |= BUTTON_UP;
            if (coplay_p2_input & RG_KEY_DOWN)   gba_p2 |= BUTTON_DOWN;
            if (coplay_p2_input & RG_KEY_R)      gba_p2 |= BUTTON_R;
            if (coplay_p2_input & RG_KEY_L)      gba_p2 |= BUTTON_L;
            p2_gba_input = gba_p2;
        }
    #endif

        rumble_frame_reset();
        clear_gamepak_stickybits();
        execute_arm(execute_cycles);
        // RG_TIMER_LAP("execute_arm");

        if (!skip_next_frame)
            rg_display_submit(currentUpdate, 0);

        size_t frames_count = sound_read_samples((s16 *)mixbuffer, AUDIO_BUFFER_LENGTH);
        // RG_TIMER_LAP("sound_read_samples");

        rg_system_tick(rg_system_timer() - startTime);

        rg_audio_submit(mixbuffer, frames_count);
        // RG_TIMER_LAP("rg_audio_submit");

        if (skip_next_frame == 0)
            skip_next_frame = app->frameskip;
        else if (skip_next_frame > 0)
            skip_next_frame--;
    }

    RG_PANIC("GBsP Ended");
}
