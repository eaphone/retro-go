#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Dock detection for retro-go.
 *
 * DOCKER_MODE_PIN high means the control board/dock is present: hand over to
 * the aiAgent factory image immediately. No UART and no boot_mode are used;
 * aiAgent receives the control-board type: CAR -> car mode, DOCK -> GPIO20
 * high ? USB Display : Agent.
 *
 * Returns false when DOCKER_MODE_PIN is low.
 * Never returns when it switches to aiAgent.
 */
bool rg_docker_check_and_switch(void);

/* Mark the next factory boot as a manual app launch from retro-go, so aiAgent
 * skips its own dock/undock monitor. */
void rg_docker_set_manual_aiagent(bool manual);

/* CoPlay owns GPIO3 (CS == DOCKER_MODE_PIN).  After a CoPlay session CS idles
 * high, which must not be mistaken for a dock.  Ignore dock detection until
 * the pin has been seen low again (real undock), then resume normally. */
void rg_docker_ignore_dock_until_low(void);

/* Live pin debug screen (debug menu). Exits on B. */
void rg_docker_debug_run(void);

#ifdef __cplusplus
}
#endif
