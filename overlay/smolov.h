/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * smolov - a machine's picture framed for a person: padding round it, a
 * status bar under it, and a menu over it on a hotkey.
 *
 * An emulator or an FPGA card hands this its picture once a frame and gets
 * back a bigger one to show. Everything in the frame that is not the
 * machine's is drawn here with smol2d's helpers, the menu into an ARGB8888
 * layer that is composed over the picture (smol2d_px_over), so the machine
 * never knows it is there and never sees a key that was meant for it.
 *
 * Nothing in here knows which screen the result goes to: smolov_show() puts
 * the composed frame on a smol2d display and smolov_event() takes that
 * display's input, so the backend linked in decides - libsmol2dvnc for a VNC
 * viewer, libsmol2dsdl for a window, libsmol2ddrm for a monitor - and
 * nothing above it changes. Underneath those two is plain memory and plain
 * calls (smolov_compose(), smolov_key(), smolov_pointer()) for a front end
 * that is not smol2d at all.
 *
 * The machine describes itself: its drives (with the directories to pick
 * disks from), its status items (LEDs and short texts), its settings (each a
 * command and the values it takes, the same words its control file uses),
 * and the actions it can do (reset, pause). An action it cannot do is left
 * out of the menu rather than greyed.
 *
 * Single threaded: call everything from the loop that composes.
 */
#ifndef SMOLOV_H
#define SMOLOV_H

#ifndef NOLIBC
#include <stddef.h>
#include <stdint.h>
#endif

#include <smol2d.h>

struct smolov;

struct smolov_ops {
	void *user;
	/* The machine's own input. A key as an X keysym and a Linux key code
	   (either may be 0, smol2d_keys.h). A pointer in picture coordinates
	   (clamped to the picture), or with relative set the motion alone;
	   buttons as SMOL2D_BUTTON_*. client is which viewer, or 0. */
	void (*key)(void *user, uint32_t keysym, uint16_t code, int down);
	void (*pointer)(void *user, int client, int x, int y, unsigned int buttons,
			int relative);

	/* What the machine can be told; NULL leaves it out of the menu. A
	   reset is called reset_name in the menu if that is set ("Ctrl-Alt-Del"
	   for a guest that reboots itself) */
	void (*reset)(void *user);
	const char *reset_name;
	/* 0 if the machine is now paused (on) or running (off) */
	int (*pause)(void *user, int on);
	/* a disk into drive d, or out of it (path NULL); 0 if it worked */
	int (*insert)(void *user, int drive, const char *path);
	/* a setting's command, "scale 2x": 0 if the machine took it */
	int (*command)(void *user, const char *cmd);
	/* the menu opened (1) or closed (0): a host that grabbed the viewer's
	   pointer lets it go, so the menu can be clicked */
	void (*menu)(void *user, int open);
	/* the volume moved (0..100) or the sound was muted, for a machine
	   whose sound does not go through smolov_audio() */
	void (*volume)(void *user, int volume, int mute);
};

/* name: what the bar and the menu call the machine ("A3000") */
struct smolov *smolov_new(const char *name, const struct smolov_ops *ops);
void smolov_free(struct smolov *ov);

/* ---- the frame ---------------------------------------------------------- */

/* Pixels of border round the picture (default 8) and their colour */
void smolov_set_pad(struct smolov *ov, int pad, uint32_t rgb);
/* The status bar under the picture, on (default) or off */
void smolov_set_bar(struct smolov *ov, int on);
/* The key that opens the menu (default F12, 0xffc9). With Shift held it
   goes to the machine instead. */
void smolov_set_hotkey(struct smolov *ov, uint32_t keysym);
/* Where screenshots go (default "."): PNG, the picture without the frame */
void smolov_set_shots(struct smolov *ov, const char *dir);
/* The machine has sound (default) or not: without, no volume anywhere */
void smolov_set_sound(struct smolov *ov, int has);

/* ---- what the machine has ----------------------------------------------- */

/*
 * A drive: its label ("DF0"), the file name endings it takes (".adf,.adz",
 * case does not matter; NULL takes anything) and the directories to pick from
 * (colon separated, "disks:games"). Returns its number, from 0. The LED it
 * gets in the bar is its activity; smolov_drive_led() sets it.
 */
int smolov_drive(struct smolov *ov, const char *label, const char *exts,
		 const char *roots);
/* what is in it now (NULL: nothing), as the machine knows it */
void smolov_drive_media(struct smolov *ov, int drive, const char *path);
/* busy or not, and a short text beside it (the track, say), or NULL */
void smolov_drive_led(struct smolov *ov, int drive, int lit, const char *text);

/* A lamp in the bar: label and its colour lit. Returns its number. */
int smolov_led(struct smolov *ov, const char *label, uint32_t rgb);
void smolov_led_set(struct smolov *ov, int led, int lit);
/* A short text in the bar ("eth 3.1k/s"), set with smolov_text_set() */
int smolov_text(struct smolov *ov, const char *label);
void smolov_text_set(struct smolov *ov, int text, const char *value);

/*
 * A setting in the menu: label, the command it sends and the values it
 * takes, '|' separated ("Scale", "scale", "1x|2x|4:3"). Choosing a value
 * sends "<command> <value>" to ops->command. now is the current value.
 */
int smolov_setting(struct smolov *ov, const char *label, const char *command,
		   const char *values, const char *now);
/* the value changed some other way (the control file): show it */
void smolov_setting_now(struct smolov *ov, int setting, const char *value);
/* the same, by command word; 1 if there was such a setting */
int smolov_setting_cmd(struct smolov *ov, const char *command, const char *value);

/* A line in the bar for a few seconds: what just happened */
void smolov_toast(struct smolov *ov, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

/* ---- frames ------------------------------------------------------------- */

/* One machine frame went by: for the frame rate in the bar */
void smolov_tick(struct smolov *ov);

/*
 * The machine's picture, 0x00RRGGBB, w x h with stride pixels a row: framed,
 * drawn on, and the menu composed over it. 1 if the composed frame's size
 * changed since the last call (the viewer needs telling), else 0.
 */
int smolov_compose(struct smolov *ov, const uint32_t *pic, int w, int h, int stride);
/* the last picture composed again (the size held, say); as compose() */
int smolov_recompose(struct smolov *ov);
/* the composed frame: w x h, rows packed */
const uint32_t *smolov_output(const struct smolov *ov, int *w, int *h);
/* where the picture is in it, and how big */
void smolov_picture_rect(const struct smolov *ov, int *x, int *y, int *w, int *h);
/*
 * A viewer that cannot follow a size change: from now on the composed frame
 * is w x h whatever the picture, which is centred in it (and cut if it is
 * bigger). 0, 0 lets it follow the picture again.
 */
void smolov_fix_size(struct smolov *ov, int w, int h);

/*
 * The composed frame onto a smol2d display (an SMOL2D_CS_ARGB8888 session),
 * which is asked to follow the frame's size; one that cannot keeps its own
 * and the frame is held at it (smolov_fix_size()), and asked again now and
 * then. What smol2d_present() returned.
 */
int smolov_show(struct smolov *ov, void *s2d);

/* ---- input, from the viewer --------------------------------------------- */

/* A smol2d display's event: to the menu, the bar or the machine */
void smolov_event(struct smolov *ov, const struct smol2d_event *ev);
/* A key: goes to the menu if it is open (or opens it), else to the machine */
void smolov_key(struct smolov *ov, uint32_t keysym, uint16_t code, int down);
/* A pointer in the composed frame's coordinates, or motion (relative) */
void smolov_pointer(struct smolov *ov, int client, int x, int y,
		    unsigned int buttons, int relative);
int smolov_menu_is_open(const struct smolov *ov);
void smolov_menu_open(struct smolov *ov, int open);

/* ---- sound -------------------------------------------------------------- */

/* Interleaved stereo S16, in place: the volume and the mute, with a short
   ramp on every change so it never clicks */
void smolov_audio(struct smolov *ov, int16_t *lr, size_t frames);
int smolov_volume(const struct smolov *ov, int *mute);
void smolov_set_volume(struct smolov *ov, int volume, int mute);

/* ---- the control file --------------------------------------------------- */

/*
 * The overlay's own commands, for a host's control file: "volume N",
 * "mute on|off", "menu on|off", "bar on|off", "pad N", "shot [FILE]",
 * "toast TEXT". 1 if cmd was one of them.
 */
int smolov_ctl(struct smolov *ov, const char *cmd);

#endif
