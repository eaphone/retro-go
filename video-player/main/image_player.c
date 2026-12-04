#include <rg_system.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "jpeg_decoder.h"
#include "media_player.h"
#include "player_gui.h"

#define IMAGE_CONTROLS_TIMEOUT_US 3000000LL
#define IMAGE_DECODE_BUDGET       (4U * 1024U * 1024U)

typedef struct {
    const uint16_t *pixels;
    int width;
    int height;
    int stride_px;
    uint16_t *owned;      // JPEG/BMP buffers released with free()
    rg_surface_t *surface; // PNG surfaces released with rg_surface_free()
} image_frame_t;

typedef struct {
    bool controls_visible;
    bool exit_requested;
    int64_t controls_hide_at;
    uint32_t last_buttons;
} image_ui_t;

static uint32_t read_le16(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8);
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static uint16_t rgb888_to_565(uint8_t red, uint8_t green, uint8_t blue)
{
    return (uint16_t)(((uint16_t)(red >> 3) << 11) |
                      ((uint16_t)(green >> 2) << 5) |
                      ((uint16_t)(blue >> 3)));
}

static void image_frame_release(image_frame_t *image)
{
    free(image->owned);
    image->owned = NULL;
    rg_surface_free(image->surface);
    image->surface = NULL;
    image->pixels = NULL;
}

static bool image_load_jpeg(const char *path, image_frame_t *image)
{
    void *file_data = NULL;
    size_t file_size = 0;

    if (!rg_storage_read_file(path, &file_data, &file_size, 0))
        return false;

    esp_jpeg_image_cfg_t config = {
        .indata = file_data,
        .indata_size = file_size,
        .out_format = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale = JPEG_IMAGE_SCALE_0,
    };
    esp_jpeg_image_output_t info;

    // Keep as much resolution as the PSRAM budget allows. Images that are
    // still larger than the screen are downscaled when they are blitted.
    bool fits_budget = false;
    for (int scale = JPEG_IMAGE_SCALE_0; scale <= JPEG_IMAGE_SCALE_1_8; ++scale) {
        config.out_scale = (esp_jpeg_image_scale_t)scale;
        memset(&info, 0, sizeof(info));
        if (esp_jpeg_get_image_info(&config, &info) != ESP_OK) {
            RG_LOGE("JPEG header parse failed: %s", path);
            free(file_data);
            return false;
        }
        if (info.output_len && info.output_len <= IMAGE_DECODE_BUDGET) {
            fits_budget = true;
            break;
        }
    }

    if (!fits_budget) {
        RG_LOGE("JPEG too large to decode (%lu bytes)", (unsigned long)info.output_len);
        free(file_data);
        return false;
    }

    uint8_t *out_buffer = rg_alloc(info.output_len, MEM_SLOW | MEM_32BIT | MEM_NOPANIC);
    if (!out_buffer)
        out_buffer = malloc(info.output_len);
    if (!out_buffer) {
        free(file_data);
        return false;
    }

    size_t work_size = 8192;
    uint8_t *work_buffer = rg_alloc(work_size, MEM_FAST | MEM_8BIT | MEM_NOPANIC);

    config.outbuf = out_buffer;
    config.outbuf_size = info.output_len;
    if (work_buffer) {
        config.advanced.working_buffer = work_buffer;
        config.advanced.working_buffer_size = work_size;
    }

    esp_jpeg_image_output_t decoded;
    esp_err_t error = esp_jpeg_decode(&config, &decoded);
    free(work_buffer);
    free(file_data);

    if (error != ESP_OK) {
        RG_LOGE("JPEG decode failed: %d", error);
        free(out_buffer);
        return false;
    }

    image->pixels = (const uint16_t *)out_buffer;
    image->width = decoded.width;
    image->height = decoded.height;
    image->stride_px = decoded.width;
    image->owned = (uint16_t *)out_buffer;
    return true;
}

static bool image_load_png(const char *path, image_frame_t *image)
{
    rg_surface_t *surface = rg_surface_load_image_file(path, 0);
    if (!surface)
        return false;

    if (surface->format != RG_PIXEL_565_LE ||
        surface->stride < surface->width * (int)sizeof(uint16_t)) {
        RG_LOGE("Unsupported PNG pixel format");
        rg_surface_free(surface);
        return false;
    }

    image->pixels = (const uint16_t *)((const uint8_t *)surface->data + surface->offset);
    image->width = surface->width;
    image->height = surface->height;
    image->stride_px = surface->stride / (int)sizeof(uint16_t);
    image->surface = surface;
    return true;
}

static bool image_load_bmp(const char *path, image_frame_t *image)
{
    void *file_data = NULL;
    size_t file_size = 0;

    if (!rg_storage_read_file(path, &file_data, &file_size, 0))
        return false;

    const uint8_t *data = (const uint8_t *)file_data;
    if (file_size < 54 || memcmp(data, "BM", 2) != 0) {
        free(file_data);
        return false;
    }

    const uint32_t data_offset = read_le32(data + 10);
    const uint32_t header_size = read_le32(data + 14);
    const int32_t width = (int32_t)read_le32(data + 18);
    const int32_t raw_height = (int32_t)read_le32(data + 22);
    const uint16_t bits_per_pixel = (uint16_t)read_le16(data + 28);
    const uint32_t compression = read_le32(data + 30);
    const bool top_down = raw_height < 0;
    const int height = top_down ? -raw_height : raw_height;

    if (width <= 0 || height <= 0 || data_offset >= file_size ||
        (compression != 0 && compression != 3)) {
        RG_LOGE("Unsupported BMP header");
        free(file_data);
        return false;
    }
    if (bits_per_pixel != 8 && bits_per_pixel != 24 && bits_per_pixel != 32) {
        RG_LOGE("Unsupported BMP depth: %u", bits_per_pixel);
        free(file_data);
        return false;
    }

    const size_t row_size = ((size_t)width * bits_per_pixel + 31) / 32 * 4;
    if (data_offset + row_size * (size_t)height > file_size) {
        RG_LOGE("Truncated BMP file");
        free(file_data);
        return false;
    }

    uint16_t palette[256];
    if (bits_per_pixel == 8) {
        uint32_t colors = read_le32(data + 46);
        if (!colors)
            colors = 256;
        if (colors > 256)
            colors = 256;
        const size_t palette_offset = 14 + header_size;
        memset(palette, 0, sizeof(palette));
        for (uint32_t i = 0; i < colors; ++i) {
            size_t entry = palette_offset + i * 4;
            if (entry + 4 > file_size)
                break;
            palette[i] = rgb888_to_565(data[entry + 2], data[entry + 1], data[entry]);
        }
    }

    size_t pixel_count = (size_t)width * (size_t)height;
    uint16_t *pixels = rg_alloc(pixel_count * sizeof(uint16_t),
                                MEM_SLOW | MEM_32BIT | MEM_NOPANIC);
    if (!pixels)
        pixels = malloc(pixel_count * sizeof(uint16_t));
    if (!pixels) {
        free(file_data);
        return false;
    }

    for (int row = 0; row < height; ++row) {
        const uint8_t *source = data + data_offset + row_size * (size_t)row;
        uint16_t *dest = pixels + (size_t)(top_down ? row : height - 1 - row) * width;
        if (bits_per_pixel == 24) {
            for (int column = 0; column < width; ++column) {
                const uint8_t *pixel = source + column * 3;
                dest[column] = rgb888_to_565(pixel[2], pixel[1], pixel[0]);
            }
        } else if (bits_per_pixel == 32) {
            for (int column = 0; column < width; ++column) {
                const uint8_t *pixel = source + column * 4;
                dest[column] = rgb888_to_565(pixel[2], pixel[1], pixel[0]);
            }
        } else {
            for (int column = 0; column < width; ++column)
                dest[column] = palette[source[column]];
        }
    }

    free(file_data);

    image->pixels = pixels;
    image->width = width;
    image->height = height;
    image->stride_px = width;
    image->owned = pixels;
    return true;
}

static void image_blit(rg_surface_t *surface, const image_frame_t *image,
                       int dest_x, int dest_y, int dest_width, int dest_height)
{
    if (!surface || !surface->data || dest_width <= 0 || dest_height <= 0)
        return;

    for (int row = 0; row < dest_height; ++row) {
        int source_row = (int)((int64_t)row * image->height / dest_height);
        const uint16_t *source = image->pixels + (size_t)source_row * image->stride_px;
        uint16_t *dest = (uint16_t *)((uint8_t *)surface->data + surface->offset +
                                      (dest_y + row) * surface->stride) + dest_x;
        for (int column = 0; column < dest_width; ++column) {
            int source_column = (int)((int64_t)column * image->width / dest_width);
            dest[column] = source[source_column];
        }
    }
}

static void image_render(rg_surface_t *surface, const image_frame_t *image,
                         const char *path, const image_ui_t *ui)
{
    const int screen_width = surface->width;
    const int screen_height = surface->height;
    int dest_width = image->width;
    int dest_height = image->height;

    if (dest_width > screen_width || dest_height > screen_height) {
        float scale_x = (float)screen_width / (float)dest_width;
        float scale_y = (float)screen_height / (float)dest_height;
        float scale = scale_x < scale_y ? scale_x : scale_y;
        dest_width = (int)(dest_width * scale);
        dest_height = (int)(dest_height * scale);
    }
    if (dest_width < 1) dest_width = 1;
    if (dest_height < 1) dest_height = 1;

    const int dest_x = (screen_width - dest_width) / 2;
    const int dest_y = (screen_height - dest_height) / 2;

    player_fill_rect(surface, 0, 0, screen_width, screen_height, C_BLACK);
    image_blit(surface, image, dest_x, dest_y, dest_width, dest_height);

    if (ui->controls_visible) {
        char info_text[64];
        char extension[8] = "IMG";
        const char *ext = rg_extension(path);
        if (ext) {
            size_t i = 0;
            for (; ext[i] && i < sizeof(extension) - 1; ++i)
                extension[i] = (char)toupper((unsigned char)ext[i]);
            extension[i] = 0;
        }
        snprintf(info_text, sizeof(info_text), "%dx%d  %s", image->width, image->height,
                 extension);

        player_fill_rect(surface, 0, 0, screen_width, 28, PLAYER_COLOR_PANEL);
        player_fill_rect(surface, 0, screen_height - 30, screen_width, 30, PLAYER_COLOR_PANEL);

        rg_gui_set_surface(surface);
        rg_gui_draw_text(10, 6, screen_width - 20, player_filename(path), C_WHITE,
                         PLAYER_COLOR_PANEL, RG_TEXT_ALIGN_LEFT);
        rg_gui_draw_text(10, screen_height - 23, screen_width - 20, info_text, C_LIGHT_GRAY,
                         PLAYER_COLOR_PANEL, RG_TEXT_ALIGN_LEFT);
        rg_gui_draw_text(10, screen_height - 23, screen_width - 20, "B Back", C_WHITE,
                         PLAYER_COLOR_PANEL, RG_TEXT_ALIGN_RIGHT);
        rg_gui_set_surface(NULL);
    }

    rg_display_submit(surface, 0);
}

int media_play_image(rg_surface_t *surface, const char *path)
{
    if (!surface || !path)
        return -1;

    player_show_status(surface, "Loading image...");

    image_frame_t image;
    memset(&image, 0, sizeof(image));

    bool loaded = false;
    if (rg_extension_match(path, "jpg jpeg"))
        loaded = image_load_jpeg(path, &image);
    else if (rg_extension_match(path, "png"))
        loaded = image_load_png(path, &image);
    else if (rg_extension_match(path, "bmp"))
        loaded = image_load_bmp(path, &image);

    if (!loaded) {
        rg_gui_alert("Images", "Unable to decode this image.");
        return -1;
    }

    RG_LOGI("Image: %dx%d (%s)", image.width, image.height, path);

    image_ui_t ui = {
        .controls_visible = true,
        .controls_hide_at = rg_system_timer() + IMAGE_CONTROLS_TIMEOUT_US,
        .last_buttons = rg_input_read_gamepad(),
    };

    image_render(surface, &image, path, &ui);

    while (!ui.exit_requested) {
        const int64_t now = rg_system_timer();
        const uint32_t joystick = rg_input_read_gamepad();
        const uint32_t pressed = joystick & ~ui.last_buttons;
        bool redraw = false;

        ui.last_buttons = joystick;

        if (pressed) {
            ui.controls_visible = true;
            ui.controls_hide_at = now + IMAGE_CONTROLS_TIMEOUT_US;
            redraw = true;
        }

        if (pressed & RG_KEY_B) {
            ui.exit_requested = true;
            break;
        }

        if (pressed & (RG_KEY_MENU | RG_KEY_OPTION)) {
            if (pressed & RG_KEY_MENU)
                rg_gui_game_menu();
            else
                rg_gui_options_menu();
            ui.controls_visible = true;
            ui.controls_hide_at = rg_system_timer() + IMAGE_CONTROLS_TIMEOUT_US;
            ui.last_buttons = rg_input_read_gamepad();
            redraw = true;
        }

        if (ui.controls_visible && now >= ui.controls_hide_at) {
            ui.controls_visible = false;
            redraw = true;
        }

        if (redraw)
            image_render(surface, &image, path, &ui);

        rg_system_tick(0);
        rg_task_delay(20);
    }

    image_frame_release(&image);
    return 0;
}
