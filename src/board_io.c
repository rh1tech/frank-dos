/*
 * FRANK DOS — the board's keyboard, mouse and pads (frank-sdk's frank_input)
 * as the emulated PC takes them: keys as Linux input codes for the 8042's
 * ps2_put_keycode (HID usages through frank-dos's USB table: a PS/2
 * keyboard comes out of frank_input as HID usages too).
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#include "board_io.h"

#include "frank/input.h"

static int hid_to_linux_keycode(uint8_t hid_code) {
    switch (hid_code) {
        // Letters A-Z (HID 0x04-0x1D) -> Linux keycodes
        case 0x04: return 30;  // A
        case 0x05: return 48;  // B
        case 0x06: return 46;  // C
        case 0x07: return 32;  // D
        case 0x08: return 18;  // E
        case 0x09: return 33;  // F
        case 0x0A: return 34;  // G
        case 0x0B: return 35;  // H
        case 0x0C: return 23;  // I
        case 0x0D: return 36;  // J
        case 0x0E: return 37;  // K
        case 0x0F: return 38;  // L
        case 0x10: return 50;  // M
        case 0x11: return 49;  // N
        case 0x12: return 24;  // O
        case 0x13: return 25;  // P
        case 0x14: return 16;  // Q
        case 0x15: return 19;  // R
        case 0x16: return 31;  // S
        case 0x17: return 20;  // T
        case 0x18: return 22;  // U
        case 0x19: return 47;  // V
        case 0x1A: return 17;  // W
        case 0x1B: return 45;  // X
        case 0x1C: return 21;  // Y
        case 0x1D: return 44;  // Z

        // Numbers 1-9, 0 (HID 0x1E-0x27)
        case 0x1E: return 2;   // 1
        case 0x1F: return 3;   // 2
        case 0x20: return 4;   // 3
        case 0x21: return 5;   // 4
        case 0x22: return 6;   // 5
        case 0x23: return 7;   // 6
        case 0x24: return 8;   // 7
        case 0x25: return 9;   // 8
        case 0x26: return 10;  // 9
        case 0x27: return 11;  // 0

        // Special keys
        case 0x28: return 28;  // Enter
        case 0x29: return 1;   // Escape
        case 0x2A: return 14;  // Backspace
        case 0x2B: return 15;  // Tab
        case 0x2C: return 57;  // Space
        case 0x2D: return 12;  // Minus
        case 0x2E: return 13;  // Equal
        case 0x2F: return 26;  // Left Bracket
        case 0x30: return 27;  // Right Bracket
        case 0x31: return 43;  // Backslash
        case 0x32: return 43;  // the same key on ISO keyboards (some send this for \|)
        case 0x64: return 86;  // the ISO keyboards' key beside the left Shift
        case 0x33: return 39;  // Semicolon
        case 0x34: return 40;  // Apostrophe
        case 0x35: return 41;  // Grave (backtick)
        case 0x36: return 51;  // Comma
        case 0x37: return 52;  // Period
        case 0x38: return 53;  // Slash
        case 0x39: return 58;  // Caps Lock

        // Function keys F1-F12
        case 0x3A: return 59;  // F1
        case 0x3B: return 60;  // F2
        case 0x3C: return 61;  // F3
        case 0x3D: return 62;  // F4
        case 0x3E: return 63;  // F5
        case 0x3F: return 64;  // F6
        case 0x40: return 65;  // F7
        case 0x41: return 66;  // F8
        case 0x42: return 67;  // F9
        case 0x43: return 68;  // F10
        case 0x44: return 87;  // F11
        case 0x45: return 88;  // F12

        // Print Screen, Scroll Lock, Pause
        case 0x46: return 99;  // Print Screen
        case 0x47: return 70;  // Scroll Lock
        case 0x48: return 119; // Pause

        // Navigation cluster (extended keys)
        case 0x49: return 110; // Insert
        case 0x4A: return 102; // Home
        case 0x4B: return 104; // Page Up
        case 0x4C: return 111; // Delete
        case 0x4D: return 107; // End
        case 0x4E: return 109; // Page Down
        case 0x4F: return 106; // Right Arrow
        case 0x50: return 105; // Left Arrow
        case 0x51: return 108; // Down Arrow
        case 0x52: return 103; // Up Arrow

        // Numpad
        case 0x53: return 69;  // Num Lock
        case 0x54: return 98;  // Keypad /
        case 0x55: return 55;  // Keypad *
        case 0x56: return 74;  // Keypad -
        case 0x57: return 78;  // Keypad +
        case 0x58: return 96;  // Keypad Enter
        case 0x59: return 79;  // Keypad 1
        case 0x5A: return 80;  // Keypad 2
        case 0x5B: return 81;  // Keypad 3
        case 0x5C: return 75;  // Keypad 4
        case 0x5D: return 76;  // Keypad 5
        case 0x5E: return 77;  // Keypad 6
        case 0x5F: return 71;  // Keypad 7
        case 0x60: return 72;  // Keypad 8
        case 0x61: return 73;  // Keypad 9
        case 0x62: return 82;  // Keypad 0
        case 0x63: return 83;  // Keypad .

        // Modifiers (0xE0-0xE7)
        case 0xE0: return 29;  // Left Control
        case 0xE1: return 42;  // Left Shift
        case 0xE2: return 56;  // Left Alt
        case 0xE3: return 125; // Left GUI (Windows key)
        case 0xE4: return 97;  // Right Control
        case 0xE5: return 54;  // Right Shift
        case 0xE6: return 100; // Right Alt
        case 0xE7: return 126; // Right GUI

        default: return 0;     // Unknown key
    }
}

bool input_next_key(int *is_down, int *keycode) {
    frank_key_t k;
    while (frank_input_key(&k)) {
        const int code = hid_to_linux_keycode(k.key);
        if (!code) continue;            /* a key the PC has no code for */
        *is_down = k.down;
        *keycode = code;
        return true;
    }
    return false;
}

bool input_mouse(int16_t *dx, int16_t *dy, int8_t *dz, uint8_t *buttons) {
    int x, y, w;
    uint8_t b;
    if (!frank_input_mouse(&x, &y, &w, &b)) return false;
    *dx = (int16_t)x;
    *dy = (int16_t)y;
    *dz = (int8_t)w;
    *buttons = b;
    return true;
}

uint32_t input_pad(void) { return frank_input_pad(0); }
bool input_pad_connected(void) { return frank_input_pad_connected(); }
