#include "player_gui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void player_fill_rect(rg_surface_t *surface, int x, int y, int width, int height,
                      rg_color_t color)
{
    if (!surface || !surface->data || width <= 0 || height <= 0) return;
    if (x < 0) {
        width += x;
        x = 0;
    }
    if (y < 0) {
        height += y;
        y = 0;
    }
    if (x + width > surface->width) width = surface->width - x;
    if (y + height > surface->height) height = surface->height - y;
    if (width <= 0 || height <= 0) return;

    uint16_t pixel = (uint16_t)color;
    if (surface->format == RG_PIXEL_565_BE) pixel = (pixel << 8) | (pixel >> 8);
    for (int row = 0; row < height; ++row) {
        uint16_t *dst = (uint16_t *)((uint8_t *)surface->data + surface->offset +
                                     (y + row) * surface->stride) + x;
        for (int column = 0; column < width; ++column) dst[column] = pixel;
    }
}

void player_fill_ellipse(rg_surface_t *surface, int center_x, int center_y, int radius_x,
                         int radius_y, rg_color_t color)
{
    if (!surface || !surface->data || radius_x <= 0 || radius_y <= 0) return;

    for (int dy = -radius_y; dy <= radius_y; ++dy) {
        float t = (float)dy / (float)radius_y;
        int half_width = (int)(radius_x * sqrtf(1.0f - t * t) + 0.5f);
        if (half_width > 0) {
            player_fill_rect(surface, center_x - half_width, center_y + dy,
                             half_width * 2, 1, color);
        }
    }
}

void player_draw_play_icon(rg_surface_t *surface, int center_x, int center_y, bool paused)
{
    const int box_size = 34;
    player_fill_rect(surface, center_x - box_size / 2, center_y - box_size / 2,
                     box_size, box_size, PLAYER_COLOR_ACCENT);

    if (paused) {
        for (int row = -9; row <= 9; ++row) {
            int icon_width = 10 - abs(row);
            player_fill_rect(surface, center_x - 5, center_y + row, icon_width, 1, C_WHITE);
        }
    } else {
        player_fill_rect(surface, center_x - 6, center_y - 9, 5, 19, C_WHITE);
        player_fill_rect(surface, center_x + 2, center_y - 9, 5, 19, C_WHITE);
    }
}

// Draws a beamed pair of eighth notes, used as the audio playback icon.
void player_draw_music_icon(rg_surface_t *surface, int center_x, int center_y, bool paused)
{
    const rg_color_t color = paused ? C_LIGHT_GRAY : C_WHITE;
    const int head_radius_x = 10;
    const int head_radius_y = 7;
    const int stem_width = 4;
    const int stem_height = 34;
    const int head1_x = center_x - 14;
    const int head2_x = center_x + 14;
    const int head1_y = center_y + 16;
    const int head2_y = center_y + 10;
    const int stem1_x = head1_x + head_radius_x - 1;
    const int stem2_x = head2_x + head_radius_x - 1;
    const int stem1_top = head1_y - stem_height;
    const int stem2_top = head2_y - stem_height;

    player_fill_ellipse(surface, head1_x, head1_y, head_radius_x, head_radius_y, color);
    player_fill_ellipse(surface, head2_x, head2_y, head_radius_x, head_radius_y, color);
    player_fill_rect(surface, stem1_x, stem1_top, stem_width, stem_height, color);
    player_fill_rect(surface, stem2_x, stem2_top, stem_width, stem_height, color);

    // Slanted beam connecting the two stem tops.
    const int beam_left = stem1_x;
    const int beam_width = stem2_x + stem_width - beam_left;
    for (int i = 0; i < beam_width; ++i) {
        int y = stem1_top - (stem1_top - stem2_top) * i / beam_width;
        player_fill_rect(surface, beam_left + i, y, 1, 8, color);
    }
}

void player_draw_toast(rg_surface_t *surface, int bottom_y, const char *text)
{
    if (!surface || !text || !text[0]) return;

    rg_gui_set_surface(surface);
    rg_rect_t text_rect = TEXT_RECT(text, surface->width - 24);
    int toast_width = text_rect.width + 12;
    int toast_x = (surface->width - toast_width) / 2;
    int toast_y = bottom_y - 27;
    player_fill_rect(surface, toast_x, toast_y, toast_width, 21, PLAYER_COLOR_PANEL);
    rg_gui_draw_text(toast_x + 6, toast_y + 3, text_rect.width, text, C_WHITE,
                     PLAYER_COLOR_PANEL, RG_TEXT_ALIGN_CENTER);
    rg_gui_set_surface(NULL);
}

void player_show_status(rg_surface_t *surface, const char *message)
{
    if (!surface) return;

    player_fill_rect(surface, 0, 0, surface->width, surface->height, C_BLACK);
    rg_gui_set_surface(surface);
    rg_gui_draw_text(0, surface->height / 2 - 6, surface->width, message, C_WHITE, C_BLACK,
                     RG_TEXT_ALIGN_CENTER);
    rg_gui_set_surface(NULL);
    rg_display_submit(surface, 0);
}

void player_format_time(char *buffer, size_t size, uint64_t seconds)
{
    uint64_t hours = seconds / 3600U;
    uint64_t minutes = (seconds / 60U) % 60U;
    uint64_t secs = seconds % 60U;
    if (hours) {
        snprintf(buffer, size, "%02llu:%02llu:%02llu",
                 (unsigned long long)hours, (unsigned long long)minutes,
                 (unsigned long long)secs);
    } else {
        snprintf(buffer, size, "%02llu:%02llu", (unsigned long long)minutes,
                 (unsigned long long)secs);
    }
}

const char *player_filename(const char *path)
{
    if (!path) return "";
    const char *slash = strrchr(path, '/');
    const char *backslash = strrchr(path, '\\');
    const char *name = slash;
    if (backslash && (!name || backslash > name)) name = backslash;
    return name ? name + 1 : path;
}
