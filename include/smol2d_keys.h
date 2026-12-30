/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * smol2d_keys.h - X keysyms and Linux key codes, each from the other.
 *
 * A VNC viewer says what a key means (an X keysym: 'a', 'A', Return), evdev
 * says which key it is (KEY_A, with Shift a separate key). struct
 * smol2d_event carries both, so each backend fills in the one its input
 * lacks from here. A US layout: the keys a program is likely to care about
 * by position (letters, digits, the arrows, the modifiers, F1 to F12, the
 * keypad) are all here; anything else comes through with one side 0.
 */
#ifndef SMOL2D_KEYS_H
#define SMOL2D_KEYS_H

#ifndef NOLIBC
#include <stdint.h>
#endif

#include "smol2d.h"

struct smol2d_keymap {
	uint16_t code;		/* Linux KEY_* */
	uint32_t keysym;	/* unshifted */
	uint32_t shifted;	/* with Shift, 0 if the same */
};

static const struct smol2d_keymap smol2d_keymap[] = {
	{ 1, 0xff1b, 0 },	/* Escape */
	{ 2, '1', '!' }, { 3, '2', '@' }, { 4, '3', '#' }, { 5, '4', '$' },
	{ 6, '5', '%' }, { 7, '6', '^' }, { 8, '7', '&' }, { 9, '8', '*' },
	{ 10, '9', '(' }, { 11, '0', ')' }, { 12, '-', '_' }, { 13, '=', '+' },
	{ 14, 0xff08, 0 },	/* BackSpace */
	{ 15, 0xff09, 0 },	/* Tab */
	{ 16, 'q', 'Q' }, { 17, 'w', 'W' }, { 18, 'e', 'E' }, { 19, 'r', 'R' },
	{ 20, 't', 'T' }, { 21, 'y', 'Y' }, { 22, 'u', 'U' }, { 23, 'i', 'I' },
	{ 24, 'o', 'O' }, { 25, 'p', 'P' }, { 26, '[', '{' }, { 27, ']', '}' },
	{ 28, 0xff0d, 0 },	/* Return */
	{ 29, 0xffe3, 0 },	/* Control_L */
	{ 30, 'a', 'A' }, { 31, 's', 'S' }, { 32, 'd', 'D' }, { 33, 'f', 'F' },
	{ 34, 'g', 'G' }, { 35, 'h', 'H' }, { 36, 'j', 'J' }, { 37, 'k', 'K' },
	{ 38, 'l', 'L' }, { 39, ';', ':' }, { 40, '\'', '"' }, { 41, '`', '~' },
	{ 42, 0xffe1, 0 },	/* Shift_L */
	{ 43, '\\', '|' },
	{ 44, 'z', 'Z' }, { 45, 'x', 'X' }, { 46, 'c', 'C' }, { 47, 'v', 'V' },
	{ 48, 'b', 'B' }, { 49, 'n', 'N' }, { 50, 'm', 'M' }, { 51, ',', '<' },
	{ 52, '.', '>' }, { 53, '/', '?' },
	{ 54, 0xffe2, 0 },	/* Shift_R */
	{ 55, 0xffaa, 0 },	/* KP_Multiply */
	{ 56, 0xffe9, 0 },	/* Alt_L */
	{ 57, ' ', 0 },
	{ 58, 0xffe5, 0 },	/* Caps_Lock */
	{ 59, 0xffbe, 0 }, { 60, 0xffbf, 0 }, { 61, 0xffc0, 0 }, { 62, 0xffc1, 0 },
	{ 63, 0xffc2, 0 }, { 64, 0xffc3, 0 }, { 65, 0xffc4, 0 }, { 66, 0xffc5, 0 },
	{ 67, 0xffc6, 0 }, { 68, 0xffc7, 0 },	/* F1..F10 */
	{ 69, 0xff7f, 0 },	/* Num_Lock */
	{ 70, 0xff14, 0 },	/* Scroll_Lock */
	{ 71, 0xffb7, 0 }, { 72, 0xffb8, 0 }, { 73, 0xffb9, 0 },	/* KP 7 8 9 */
	{ 74, 0xffad, 0 },	/* KP_Subtract */
	{ 75, 0xffb4, 0 }, { 76, 0xffb5, 0 }, { 77, 0xffb6, 0 },	/* KP 4 5 6 */
	{ 78, 0xffab, 0 },	/* KP_Add */
	{ 79, 0xffb1, 0 }, { 80, 0xffb2, 0 }, { 81, 0xffb3, 0 },	/* KP 1 2 3 */
	{ 82, 0xffb0, 0 },	/* KP_0 */
	{ 83, 0xffae, 0 },	/* KP_Decimal */
	{ 87, 0xffc8, 0 }, { 88, 0xffc9, 0 },	/* F11 F12 */
	{ 96, 0xff8d, 0 },	/* KP_Enter */
	{ 97, 0xffe4, 0 },	/* Control_R */
	{ 98, 0xffaf, 0 },	/* KP_Divide */
	{ 99, 0xff61, 0 },	/* Print */
	{ 100, 0xffea, 0 },	/* Alt_R */
	{ 102, 0xff50, 0 },	/* Home */
	{ 103, 0xff52, 0 },	/* Up */
	{ 104, 0xff55, 0 },	/* Prior */
	{ 105, 0xff51, 0 },	/* Left */
	{ 106, 0xff53, 0 },	/* Right */
	{ 107, 0xff57, 0 },	/* End */
	{ 108, 0xff54, 0 },	/* Down */
	{ 109, 0xff56, 0 },	/* Next */
	{ 110, 0xff63, 0 },	/* Insert */
	{ 111, 0xffff, 0 },	/* Delete */
	{ 119, 0xff13, 0 },	/* Pause */
	{ 125, 0xffeb, 0 },	/* Super_L */
	{ 126, 0xffec, 0 },	/* Super_R */
	{ 127, 0xff67, 0 },	/* Menu */
	{ 138, 0xff6a, 0 },	/* Help */
};

#define SMOL2D_NKEYMAP (sizeof(smol2d_keymap) / sizeof(smol2d_keymap[0]))

/* The key a keysym is on, 0 if none here */
static inline uint16_t smol2d_keysym_code(uint32_t keysym)
{
	unsigned int i;

	/* the keypad's other names, with Num Lock off */
	switch (keysym) {
	case 0xff95: return 71;	/* KP_Home */
	case 0xff97: return 72;	/* KP_Up */
	case 0xff9a: return 73;	/* KP_Prior */
	case 0xff96: return 75;	/* KP_Left */
	case 0xff9d: return 76;	/* KP_Begin */
	case 0xff98: return 77;	/* KP_Right */
	case 0xff9c: return 79;	/* KP_End */
	case 0xff99: return 80;	/* KP_Down */
	case 0xff9b: return 81;	/* KP_Next */
	case 0xff9e: return 82;	/* KP_Insert */
	case 0xff9f: return 83;	/* KP_Delete */
	case 0xffe7: return 125;	/* Meta_L */
	case 0xffe8: return 126;	/* Meta_R */
	case 0xfe03: return 100;	/* ISO_Level3_Shift (AltGr) */
	}

	for (i = 0; i < SMOL2D_NKEYMAP; i++)
		if (smol2d_keymap[i].keysym == keysym ||
		    (smol2d_keymap[i].shifted && smol2d_keymap[i].shifted == keysym))
			return smol2d_keymap[i].code;

	return 0;
}

/* What a key says, with Shift held or not, 0 if none here */
static inline uint32_t smol2d_code_keysym(uint16_t code, int shift)
{
	unsigned int i;

	for (i = 0; i < SMOL2D_NKEYMAP; i++)
		if (smol2d_keymap[i].code == code)
			return shift && smol2d_keymap[i].shifted ? smol2d_keymap[i].shifted :
								  smol2d_keymap[i].keysym;

	return 0;
}

/* The smol2d_getkey() name for a key, SMOL2D_KEY_OTHER if it has none */
static inline enum smol2d_key smol2d_code_key(uint16_t code)
{
	switch (code) {
	case 57: return SMOL2D_KEY_SPACE;
	case 103: return SMOL2D_KEY_UP;
	case 108: return SMOL2D_KEY_DOWN;
	case 105: return SMOL2D_KEY_LEFT;
	case 106: return SMOL2D_KEY_RIGHT;
	case 28: case 96: return SMOL2D_KEY_ENTER;	/* and KP_Enter */
	case 1: return SMOL2D_KEY_ESC;
	case 29: case 97: return SMOL2D_KEY_CTRL;
	case 42: case 54: return SMOL2D_KEY_SHIFT;
	case 56: case 100: return SMOL2D_KEY_ALT;
	case 15: return SMOL2D_KEY_TAB;
	case 21: return SMOL2D_KEY_Y;
	case 49: return SMOL2D_KEY_N;
	case 11: return SMOL2D_KEY_0;
	case 2 ... 10: return (enum smol2d_key)(SMOL2D_KEY_1 + (code - 2));
	case 51: return SMOL2D_KEY_COMMA;
	case 52: return SMOL2D_KEY_PERIOD;
	case 12: case 74: return SMOL2D_KEY_MINUS;	/* and KP_Subtract */
	case 13: case 78: return SMOL2D_KEY_EQUALS;	/* and KP_Add */
	default: return SMOL2D_KEY_OTHER;
	}
}

#endif
