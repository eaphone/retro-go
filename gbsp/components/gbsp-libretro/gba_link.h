#pragma once

#include <stdbool.h>
#include <stdint.h>

#define GB_LINK_OFF     0
#define GB_LINK_MASTER  1
#define GB_LINK_SLAVE   2

/*
 * Minimal GB/GBC link-cable transport over the rg_net SPI pins.
 *
 * The role is selected at runtime from the core's options menu
 * ("CoPlay Link" = Off / Host / Client) and stored in NVS as GBLinkRole.
 * One firmware image contains both master and slave code paths.
 *
 * This is a lockstep proof-of-concept: both sides call
 * rg_gblink_exchange() when their serial transfer completes; the host clocks
 * 8 bits and the client shifts in/out simultaneously.
 */
void rg_gblink_set_role(int role);
int rg_gblink_get_role(void);
bool rg_gblink_active(void);
void rg_gblink_start_auto(void);
void rg_gblink_init(void);
uint8_t rg_gblink_exchange(uint8_t out);

/* GBA multiplayer helpers: a 16-bit value is sent as two LSB-first bytes. */
uint16_t gba_link_exchange16(uint16_t out);
bool gba_link_is_master(void);
