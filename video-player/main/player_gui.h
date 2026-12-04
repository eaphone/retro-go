#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <rg_system.h>

#define PLAYER_COLOR_PANEL  0x0862
#define PLAYER_COLOR_TRACK  0x52AB
#define PLAYER_COLOR_ACCENT 0xFB20

// Minimal drawing helpers shared by the video, image and audio player screens.
void player_fill_rect(rg_surface_t *surface, int x, int y, int width, int height,
                      rg_color_t color);
void player_fill_ellipse(rg_surface_t *surface, int center_x, int center_y, int radius_x,
                         int radius_y, rg_color_t color);
void player_draw_play_icon(rg_surface_t *surface, int center_x, int center_y, bool paused);
void player_draw_music_icon(rg_surface_t *surface, int center_x, int center_y, bool paused);
void player_draw_toast(rg_surface_t *surface, int bottom_y, const char *text);
void player_show_status(rg_surface_t *surface, const char *message);

void player_format_time(char *buffer, size_t size, uint64_t seconds);
const char *player_filename(const char *path);
