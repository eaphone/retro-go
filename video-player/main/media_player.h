#pragma once

#include <rg_system.h>

// Entry points used by the media player app. Each function takes over the
// display surface until the user exits the player.
int media_play_image(rg_surface_t *surface, const char *path);
int media_play_audio(rg_surface_t *surface, const char *path);
