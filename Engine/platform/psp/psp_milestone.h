//=============================================================================
//
// PSP_MILESTONE(name): one "milestone=<name> t=<s>" line in lastrun.log (own open/write/close, survives a
// hard power-off), so a hardware run shows how far engine startup got. No-op on other platforms.
//
//=============================================================================
#ifndef __AGS_EE_PLATFORM__PSP_MILESTONE_H
#define __AGS_EE_PLATFORM__PSP_MILESTONE_H
#include "platform/platform.h"
#if AGS_PLATFORM_OS_PSP
#include "platform/psp/psp_system.h"
#define PSP_MILESTONE(name) psp_milestone(name)
#else
#define PSP_MILESTONE(name) ((void)0)
#endif
#endif
