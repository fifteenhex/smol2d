// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * smolov_test - the overlay over a made-up machine, driven the way a viewer
 * would drive it, with a PNG of the frame after each step and checks on
 * what the machine was and was not told.
 *
 *	smolov_test OUTDIR [PICTURE.ppm]
 *
 * The picture is a test card, or a PPM (an Amiga frame grab, say). The
 * machine has four floppy drives with disks/ and games/ under OUTDIR/media
 * to pick from, a power and a hard disk lamp, and the A4000 view's
 * settings. Exits non-zero if a check fails.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "smolov.h"

static int fails;
#define check(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static int keys_seen, last_key, last_down, ptr_seen, resets, inserts;
static char last_insert[1024], last_cmd[128];
static int last_x, last_y;
static unsigned last_b;

static void m_key(void *u, uint32_t ks, uint16_t code, int down)
{
	(void)code;
	(void)u;
	keys_seen++;
	last_key = (int)ks;
	last_down = down;
}

static void m_pointer(void *u, int client, int x, int y, unsigned b, int rel)
{
	(void)rel;
	(void)u;
	(void)client;
	ptr_seen++;
	last_x = x;
	last_y = y;
	last_b = b;
}

static void m_reset(void *u) { (void)u; resets++; }

static int m_insert(void *u, int d, const char *path)
{
	(void)u;
	inserts++;
	snprintf(last_insert, sizeof(last_insert), "%d %s", d, path ? path : "(eject)");
	return 0;
}

static int m_command(void *u, const char *cmd)
{
	(void)u;
	snprintf(last_cmd, sizeof(last_cmd), "%s", cmd);
	return 0;
}

static uint32_t *pic;
static int pw = 683, ph = 512;

static void load_picture(const char *path)
{
	FILE *f = fopen(path, "rb");
	int w, h, max;

	if (!f || fscanf(f, "P6 %d %d %d", &w, &h, &max) != 3) {
		perror(path);
		exit(2);
	}
	fgetc(f);
	pw = w;
	ph = h;
	pic = malloc((size_t)w * h * 4);
	for (int i = 0; i < w * h; i++) {
		int r = fgetc(f), g = fgetc(f), b = fgetc(f);

		pic[i] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
	}
	fclose(f);
}

static void test_card(void)
{
	pic = malloc((size_t)pw * ph * 4);
	for (int y = 0; y < ph; y++)
		for (int x = 0; x < pw; x++) {
			uint32_t r = (uint32_t)(x * 255 / pw), g = (uint32_t)(y * 255 / ph);
			uint32_t b = ((x / 32) ^ (y / 32)) & 1 ? 0xc0 : 0x40;

			pic[y * pw + x] = (r << 16) | (g << 8) | b;
		}
}

static void touch(const char *path)
{
	FILE *f = fopen(path, "w");

	if (f)
		fclose(f);
}

static struct smolov *ov;
static const char *out;
static int step;

static void frame(const char *name)
{
	char cmd[1200];

	smolov_compose(ov, pic, pw, ph, pw);
	snprintf(cmd, sizeof(cmd), "dump %s/%02d-%s.png", out, ++step, name);
	smolov_ctl(ov, cmd);
}

static void key(uint32_t ks)
{
	smolov_key(ov, ks, 0, 1);
	smolov_key(ov, ks, 0, 0);
	smolov_compose(ov, pic, pw, ph, pw);
}

#define K_F12	0xffc9
#define K_UP	0xff52
#define K_DOWN	0xff54
#define K_LEFT	0xff51
#define K_RIGHT	0xff53
#define K_ENTER	0xff0d
#define K_ESC	0xff1b

int main(int argc, char **argv)
{
	char p[1200], media[512];
	struct smolov_ops ops = {
		.key = m_key, .pointer = m_pointer, .reset = m_reset,
		.insert = m_insert, .command = m_command,
	};
	int k0, w, h, x, y, cw, ch;

	if (argc < 2) {
		fprintf(stderr, "usage: smolov_test OUTDIR [PICTURE.ppm]\n");
		return 2;
	}
	out = argv[1];
	mkdir(out, 0755);
	if (argc > 2)
		load_picture(argv[2]);
	else
		test_card();

	/* the disks to pick from */
	snprintf(media, sizeof(media), "%s/media", out);
	mkdir(media, 0755);
	snprintf(p, sizeof(p), "%s/disks", media); mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/disks/wb31_workbench.adf", media); touch(p);
	snprintf(p, sizeof(p), "%s/disks/wb31_extras.adf", media); touch(p);
	snprintf(p, sizeof(p), "%s/disks/notes.txt", media); touch(p);
	snprintf(p, sizeof(p), "%s/games", media); mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/games/another-world", media); mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/games/another-world/disk1.adf", media); touch(p);
	snprintf(p, sizeof(p), "%s/games/alien-breed", media); mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/games/alien-breed/AlienBreed-1.adf", media); touch(p);
	snprintf(p, sizeof(p), "%s/games/alien-breed/AlienBreed-2.adf", media); touch(p);
	snprintf(p, sizeof(p), "%s/games/beast-busters", media); mkdir(p, 0755);

	ov = smolov_new("A3000", &ops);
	check(ov);
	smolov_set_shots(ov, out);
	snprintf(p, sizeof(p), "%s/disks:%s/games", media, media);
	for (int d = 0; d < 4; d++) {
		char l[8];

		snprintf(l, sizeof(l), "DF%d", d);
		check(smolov_drive(ov, l, ".adf,.adz", p) == d);
	}
	snprintf(p, sizeof(p), "%s/disks/wb31_workbench.adf", media);
	smolov_drive_media(ov, 0, p);
	smolov_drive_led(ov, 0, 1, "40");
	int pwr = smolov_led(ov, "PWR", 0x30e040);
	int hd = smolov_led(ov, "HD", 0xe08020);
	smolov_led_set(ov, pwr, 1);
	smolov_led_set(ov, hd, 0);
	smolov_setting(ov, "Scale", "scale", "1x|2x|4:3", "4:3");
	smolov_setting(ov, "Scanlines", "scanlines", "off|on", "off");
	smolov_setting(ov, "Joystick", "joystick", "off|on", "off");
	smolov_setting(ov, "Mouse", "pointer", "abs|rel", "rel");
	for (int i = 0; i < 60; i++)
		smolov_tick(ov);

	/* 1: the frame, and the picture in it */
	frame("frame");
	smolov_output(ov, &w, &h);
	smolov_picture_rect(ov, &x, &y, &cw, &ch);
	check(w == pw + 16 && h == ph + 16 + 20);
	check(x == 8 && y == 8 && cw == pw && ch == ph);

	/* keys reach the machine; the hotkey does not */
	k0 = keys_seen;
	smolov_key(ov, 'a', 0, 1);
	check(keys_seen == k0 + 1 && last_key == 'a' && last_down == 1);
	smolov_key(ov, K_F12, 0, 1);		/* opens the menu, with 'a' still down */
	check(smolov_menu_is_open(ov));
	check(keys_seen == k0 + 2 && last_key == 'a' && last_down == 0);
	smolov_key(ov, K_F12, 0, 0);
	smolov_key(ov, 'a', 0, 0);			/* already let go of */
	check(keys_seen == k0 + 2);
	frame("menu");

	/* the pointer into the picture, minus the border */
	smolov_key(ov, K_ESC, 0, 1);
	smolov_key(ov, K_ESC, 0, 0);
	check(!smolov_menu_is_open(ov));
	smolov_pointer(ov, 0, 100, 50, 0, 0);
	check(last_x == 92 && last_y == 42 && last_b == 0);
	smolov_pointer(ov, 0, -5, 9999, 1, 0);	/* inside? no: a press on the frame */
	smolov_pointer(ov, 0, -5, 9999, 0, 0);
	check(last_b == 0);

	/* the menu: down to DF0, Enter: the picker, in disks/, on the disk */
	key(K_F12);
	key(K_DOWN);
	key(K_DOWN);
	frame("menu-df0");
	key(K_ENTER);
	frame("picker-disks");
	/* up to the roots, into games/, into alien-breed/ */
	key(K_LEFT);
	frame("picker-roots");
	key(K_DOWN);				/* disks/ to games/ */
	key(K_ENTER);
	frame("picker-games");
	key('b');				/* a letter: beast-busters */
	key('a');				/* and round to alien-breed */
	key(K_ENTER);
	frame("picker-alien-breed");
	/* "All 2 disks", above the first disk */
	key(K_UP);
	check(inserts == 0);
	key(K_ENTER);
	check(inserts == 2);
	check(strstr(last_insert, "1 ") == last_insert && strstr(last_insert, "/games/alien-breed/AlienBreed-2.adf"));
	check(!smolov_menu_is_open(ov));
	frame("inserted");

	/* a setting with Right: the machine's command */
	key(K_F12);
	for (int i = 0; i < 8; i++)
		key(K_DOWN);			/* Back Reset DF0-3 Volume Sound Scale */
	key(K_RIGHT);
	check(!strcmp(last_cmd, "scale 1x"));
	/* volume down twice, from the row above */
	key(K_UP);
	key(K_UP);
	key(K_LEFT);
	key(K_LEFT);
	int mute;
	check(smolov_volume(ov, &mute) == 80 && !mute);
	frame("menu-volume");

	/* reset asks first */
	key(K_UP); key(K_UP); key(K_UP); key(K_UP); key(K_UP);
	key(K_ENTER);
	frame("reset-confirm");
	check(resets == 0);
	key(K_UP);
	key(K_ENTER);
	check(resets == 1);
	check(!smolov_menu_is_open(ov));

	/* a click on DF1 in the bar opens its picker */
	smolov_compose(ov, pic, pw, ph, pw);
	smolov_ctl(ov, "click 150 538");
	check(smolov_menu_is_open(ov));
	frame("bar-click");

	/* sound: a ramp to the new volume, not a step */
	{
		int16_t s[2 * 2000];

		smolov_key(ov, K_ESC, 0, 1);	/* Esc: out of the picker */
		smolov_key(ov, K_ESC, 0, 0);
		check(smolov_menu_is_open(ov));
		smolov_key(ov, K_ESC, 0, 1);	/* and out of the menu */
		smolov_key(ov, K_ESC, 0, 0);
		check(!smolov_menu_is_open(ov));
		smolov_set_volume(ov, 50, 0);
		for (int i = 0; i < 2000; i++)
			s[2 * i] = s[2 * i + 1] = 10000;
		smolov_audio(ov, s, 2000);
		check(s[0] > 9000 && s[2 * 1999] == 2500);
		smolov_set_volume(ov, 50, 1);
		for (int i = 0; i < 2000; i++)
			s[2 * i] = s[2 * i + 1] = 10000;
		smolov_audio(ov, s, 2000);
		check(s[0] > 2000 && s[2 * 1999] == 0);
	}

	/* a viewer that cannot follow a resize: the size holds */
	smolov_fix_size(ov, 500, 300);
	smolov_compose(ov, pic, pw, ph, pw);
	smolov_output(ov, &w, &h);
	check(w == 500 && h == 300);
	frame("fixed");

	smolov_free(ov);
	printf("%s: %d failure(s), %d frames in %s\n", fails ? "FAIL" : "ok", fails, step, out);
	return fails != 0;
}
