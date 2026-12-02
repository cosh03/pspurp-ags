/* PSPURP remote input for the developer "PC control" mode. MIT.
 * Canonical copy: pspurp-launcher/src/pspurp_remote.{c,h}. Copies: pspurp-menu/src, ags-psp
 * Engine/platform/psp, lovewrap-psp native/src. Keep them identical. */
#ifndef PSPURP_REMOTE_H
#define PSPURP_REMOTE_H
#include <pspctrl.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PSPURP_REMOTE_HOME 0x00010000   /* PSP_CTRL_HOME: only the menu plugin acts on it */

/* Starts the poller (apply() calls it on first use; call it again after dev.txt appears). Does nothing (no thread, no further I/O)
 * unless <dev>:/PSP/GAME/PSPURP/dev.txt exists. kernel = 1 in a kernel module (the menu plugin). */
int pspurp_remote_start(int kernel);
/* ORs the remote buttons into pad->Buttons and replaces the stick while a remote press lasts. */
void pspurp_remote_apply(SceCtrlData *pad);
/* the buttons held remotely right now (0 when none) */
unsigned pspurp_remote_buttons(void);
/* a pending "launch <id>" command (once), else 0 */
int pspurp_remote_launch(char *id, int len);
/* 1 while the poller runs (developer mode with dev.txt) */
int pspurp_remote_active(void);
/* the menu plugin: no I/O around sleep */
void pspurp_remote_pause(int paused);

#ifdef __cplusplus
}
#endif
#endif
