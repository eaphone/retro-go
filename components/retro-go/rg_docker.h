#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Boot-time dock detection.
 *
 * When DOCKER_MODE_PIN is high, query the control board over
 * DOCKERUART_RX/DOCKERUART_TX (115200 8N1, controlboard-uart.md protocol).
 * If the reported hw_mode.kind (bits 1:0) is non-zero, request the dual-boot
 * bootloader to start the factory (aiAgent) image and restart.
 *
 * Returns false when not docked / no control board / hw_mode.kind == 0.
 * Never returns when it switches to aiAgent.
 */
bool rg_docker_check_and_switch(void);

/* Live UART/pin debug screen (debug menu). Exits on B. */
void rg_docker_debug_run(void);

#ifdef __cplusplus
}
#endif
