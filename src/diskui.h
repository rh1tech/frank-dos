/**
 * frank-386 - i386 PC Emulator for RP2350
 *
 * Disk UI - on-screen disk manager for inserting/ejecting disk images
 * at runtime. Triggered by the Ctrl+Alt+F11 hotkey.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */

#ifndef DISKUI_H
#define DISKUI_H

#include <stdint.h>
#include <stdbool.h>

// Drive types
typedef enum {
    DRIVE_FDD0 = 0,    // Floppy A:
    DRIVE_FDD1 = 1,    // Floppy B:
    DRIVE_HDD0 = 2,    // Hard disk C: (INT 13h 80h)
    DRIVE_HDD1 = 3,    // Hard disk D: (INT 13h 81h)
    DRIVE_TOTAL = 4
} DiskUIDrive;

// Drive info for UI display
typedef struct {
    const char *label;       // "A:", "B:", etc.
    const char *type_name;   // "Floppy", "Hard disk"
} DriveInfo;

// Initialize disk UI system
void diskui_init(void);

// Open disk menu (shows OSD, returns immediately)
void diskui_open(void);

// Close disk menu (hides OSD)
void diskui_close(void);

// Check if disk menu is currently open
bool diskui_is_open(void);

// Handle keyboard input
// keycode: Linux keycode
// is_down: true for key press, false for release
// Returns: true if key was consumed by disk UI
bool diskui_handle_key(int keycode, bool is_down);

// Get info about a drive
const DriveInfo* diskui_get_drive_info(DiskUIDrive drive);

// Animate plasma background (call from main loop when menu is open)
void diskui_animate(void);

// Linux keycodes used by disk UI
#define KEY_UP      103
#define KEY_DOWN    108
#define KEY_LEFT    105
#define KEY_RIGHT   106
#define KEY_ENTER   28
#define KEY_ESC     1
#define KEY_F11     87
#define KEY_F12     88
#define KEY_LEFTCTRL  29
#define KEY_RIGHTCTRL 97
#define KEY_LEFTALT   56
#define KEY_RIGHTALT  100
#define KEY_A       30
#define KEY_B       48
#define KEY_C       46
#define KEY_D       32
#define KEY_E       18
#define KEY_F       33

#endif // DISKUI_H
