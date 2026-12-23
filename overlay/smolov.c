// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * smolov.c - see smolov.h.
 *
 * THREE LAYERS. The composed frame is, from the bottom: the border colour;
 * the machine's picture, copied in; and an ARGB8888 layer drawn by LVGL -
 * the status bar under the picture, a PAUSED badge, and the menu, which is
 * a panel over a dimmed picture. LVGL draws that layer as a display of its
 * own whose screen is transparent (as lvshell's overlay.c does for the
 * Miyoo's overlay plane), and smol2d_px_over() composes it, which is what a
 * display plane would have done. Only what LVGL invalidated is redrawn; the
 * frame is put together whole every time, because it is a copy and a fill
 * of well under a megabyte, and the viewer side (smolov_rfb.h) sends only
 * the rows that differ.
 *
 * THE MENU is rebuilt from what the machine registered each time a page is
 * shown, so there is no state in it to keep in step with the machine's.
 * Rows are in an LVGL group driven by a keypad input device: the viewer's
 * Up and Down are the group's PREV and NEXT, Enter clicks, and Left, Right,
 * Escape and the rest arrive at the focused row as LV_EVENT_KEY. A pointer
 * input device gives LVGL the viewer's mouse while it is over the frame or
 * the menu. What a row does is not done inside LVGL's event: it is noted
 * and done once the input device has finished, because doing it can delete
 * the row the event is being delivered to.
 *
 * WHAT THE MACHINE NEVER SEES: the hotkey, every key and click while the
 * menu is open, and a click on the bar. Opening the menu lets go of every
 * key and button the machine was told is down, so nothing sticks; a key let
 * go of after the menu closes is passed on only if the machine saw it go
 * down.
 *
 * LVGL is a single global thing, so there is one overlay a process.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#include <smol2d.h>
#include <smol2d_keys.h>

#include "lvgl.h"

#include "smolov.h"

#define OV_DRIVES	8
#define OV_LEDS		16
#define OV_TEXTS	8
#define OV_SETTINGS	16
#define OV_VALUES	12
#define OV_HELD		32
#define OV_KEYQ		64

#define BAR_H		20
#define PANEL_W		500
#define ROW_H		26

/* 0x00RRGGBB */
#define C_PANEL		0x1c2026
#define C_EDGE		0x4c5864
#define C_TITLE		0x28507c
#define C_SEL		0x3a74b8
#define C_TEXT		0xe8eaec
#define C_DIM		0x98a2ac
#define C_VALUE		0xf2bc52
#define C_DIR		0x8cc8ff
#define C_BAR		0x181a1e
#define C_BAR_EDGE	0x34383e
#define C_BAR_TEXT	0xc4c8cc

struct ov_drive {
	char label[16], exts[96], roots[512], media[1024], text[16];
	int lit;
	lv_obj_t *item, *led, *txt;
};

struct ov_led {
	char label[16];
	uint32_t rgb;
	int lit;
	lv_obj_t *led;
};

struct ov_text {
	char label[16], value[48];
	lv_obj_t *lbl;
};

struct ov_setting {
	char label[40], cmd[32];
	char val[OV_VALUES][24];
	int nvals, now;
};

enum ov_kind {
	R_NONE, R_BACK, R_PAUSE, R_RESET, R_DRIVE, R_VOLUME, R_MUTE, R_SETTING,
	R_BAR, R_SHOT, R_YES, R_NO, R_FILE, R_DIR, R_UP, R_ROOT, R_EJECT, R_ALL,
};

/* what an LVGL event asked for, done after the input device returns */
enum ov_act { A_NONE, A_ACTIVATE, A_BACK, A_ESC, A_JUMP };

struct ov_entry {
	char name[256];
	int dir;
};

enum ov_page { P_MAIN, P_CONFIRM, P_PICK };

struct ov_key {
	uint32_t key;
	int down;
};

struct smolov {
	char name[40];
	struct smolov_ops ops;
	int pad;
	uint32_t pad_rgb;
	int bar;
	uint32_t hotkey;
	char shots[512];

	struct ov_drive drv[OV_DRIVES];
	int ndrv;
	struct ov_led led[OV_LEDS];
	int nled;
	struct ov_text txt[OV_TEXTS];
	int ntxt;
	struct ov_setting set[OV_SETTINGS];
	int nset;

	char toast[160];
	uint64_t toast_until;

	unsigned int frames;
	uint64_t fps_t0;
	int fps;

	/* the composed frame and the picture in it */
	uint32_t *out;
	size_t cap;
	int ow, oh, fixw, fixh;
	int pic_x, pic_y, pic_w, pic_h;
	const uint32_t *pic;
	int pic_stride;

	/* LVGL */
	lv_display_t *disp;
	uint32_t *layer;
	size_t lcap;
	int lw, lh;
	lv_indev_t *kp, *ptr;
	lv_group_t *grp;
	struct ov_key keyq[OV_KEYQ];
	int kq_r, kq_w;
	uint32_t kp_last;
	int lp_x, lp_y, lp_down;
	lv_obj_t *barobj, *b_name, *b_toast, *b_vol, *b_fps, *b_menu, *b_paused;
	int bar_built;			/* what was registered when it was built */
	lv_obj_t *badge, *dim, *panel, *title, *list, *hint;

	/* the menu */
	int open;
	enum ov_page page;
	enum ov_act act;
	int act_row, act_dir;
	uint32_t act_key;
	int nrows;

	/* the picker */
	int pdrive, proot;
	char psub[1024];
	struct ov_entry *ents;
	int nents, capents;
	char pwant[256];		/* focus this name once listed */
	int nfiles;

	/* what the machine was told */
	uint32_t held[OV_HELD];
	uint16_t heldcode[OV_HELD];
	int nheld;
	int shift;
	unsigned int pbuttons, mbuttons;
	int mx, my, mclient, mrel;
	int lvgl_press;			/* a press that went to the frame, not the machine */

	int vol, mute;
	float gain;
	int paused;
	int nosound;
};

/* the rows of the page on screen: what each is */
struct ov_rowinfo {
	enum ov_kind kind;
	int arg;
	lv_obj_t *obj, *right, *bar;
};
static struct ov_rowinfo *ov_ri;
static int ov_ri_cap;

static struct smolov *ov_one;	/* LVGL is global, and so is this */

/* ---- small things ------------------------------------------------------- */

static uint64_t ov_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint32_t ov_tick(void)
{
	return (uint32_t)ov_ms();
}

static void ov_copy(char *to, size_t n, const char *from)
{
	snprintf(to, n, "%s", from ? from : "");
}

static const char *ov_base(const char *path)
{
	const char *b = strrchr(path, '/');

	return b ? b + 1 : path;
}

static lv_color_t ov_col(uint32_t rgb)
{
	return lv_color_hex(rgb);
}

/* set a label's text only when it changes, so LVGL redraws nothing else */
static void ov_set_text(lv_obj_t *l, const char *t)
{
	if (strcmp(lv_label_get_text(l), t))
		lv_label_set_text(l, t);
}

static void ov_hidden(lv_obj_t *o, int hide)
{
	if (!!lv_obj_is_hidden(o) != !!hide)
		lv_obj_set_hidden(o, hide);
}

static lv_obj_t *ov_label(lv_obj_t *parent, const lv_font_t *f, uint32_t rgb, const char *t)
{
	lv_obj_t *l = lv_label_create(parent);

	lv_obj_set_style_text_font(l, f, 0);
	lv_obj_set_style_text_color(l, ov_col(rgb), 0);
	lv_label_set_text(l, t);
	return l;
}

/* ---- LVGL's display and input devices --------------------------------- */

static void ov_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
	(void)area;
	(void)px;		/* DIRECT: it is ov->layer, composed later */
	lv_display_flush_ready(disp);
}

static void ov_kp_read(lv_indev_t *indev, lv_indev_data_t *data)
{
	struct smolov *ov = lv_indev_get_user_data(indev);

	if (ov->kq_r == ov->kq_w) {
		data->key = ov->kp_last;
		data->state = LV_INDEV_STATE_RELEASED;
		return;
	}
	data->key = ov->kp_last = ov->keyq[ov->kq_r].key;
	data->state = ov->keyq[ov->kq_r].down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
	ov->kq_r = (ov->kq_r + 1) % OV_KEYQ;
	data->continue_reading = ov->kq_r != ov->kq_w;
}

static void ov_ptr_read(lv_indev_t *indev, lv_indev_data_t *data)
{
	struct smolov *ov = lv_indev_get_user_data(indev);

	data->point.x = ov->lp_x;
	data->point.y = ov->lp_y;
	data->state = ov->lp_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void ov_layer_size(struct smolov *ov, int w, int h)
{
	size_t n = (size_t)w * (size_t)h;

	if (n > ov->lcap) {
		free(ov->layer);
		ov->layer = malloc(n * 4);
		ov->lcap = ov->layer ? n : 0;
	}
	if (!ov->layer)
		return;
	memset(ov->layer, 0, n * 4);
	ov->lw = w;
	ov->lh = h;
	/* the size first: the buffers are checked against it */
	lv_display_set_resolution(ov->disp, w, h);
	lv_display_set_buffers(ov->disp, ov->layer, NULL, (uint32_t)(n * 4),
			       LV_DISPLAY_RENDER_MODE_DIRECT);
	lv_obj_invalidate(lv_display_get_screen_active(ov->disp));
}

static void ov_build_frame(struct smolov *ov);

static void ov_lvgl_init(struct smolov *ov, int w, int h)
{
	static int done;
	lv_obj_t *scr;

	if (!done) {
		lv_init();
		lv_tick_set_cb(ov_tick);
		done = 1;
	}
	ov->disp = lv_display_create(w, h);
	lv_display_set_color_format(ov->disp, LV_COLOR_FORMAT_ARGB8888);
	lv_display_set_flush_cb(ov->disp, ov_flush);
	ov_layer_size(ov, w, h);

	/* transparent, as LVGL's docs have it for an OSD: nothing drawn is
	   nothing at all, and the picture shows through */
	scr = lv_display_get_screen_active(ov->disp);
	lv_obj_set_style_bg_opa(scr, LV_OPA_TRANSP, 0);
	lv_obj_set_style_bg_opa(lv_display_get_layer_bottom(ov->disp), LV_OPA_TRANSP, 0);
	lv_obj_set_scrollable(scr, false);

	ov->grp = lv_group_create();
	lv_group_set_wrap(ov->grp, true);
	ov->kp = lv_indev_create();
	lv_indev_set_type(ov->kp, LV_INDEV_TYPE_KEYPAD);
	lv_indev_set_read_cb(ov->kp, ov_kp_read);
	lv_indev_set_user_data(ov->kp, ov);
	lv_indev_set_group(ov->kp, ov->grp);
	lv_indev_set_display(ov->kp, ov->disp);
	ov->ptr = lv_indev_create();
	lv_indev_set_type(ov->ptr, LV_INDEV_TYPE_POINTER);
	lv_indev_set_read_cb(ov->ptr, ov_ptr_read);
	lv_indev_set_user_data(ov->ptr, ov);
	lv_indev_set_display(ov->ptr, ov->disp);
	ov->lp_x = ov->lp_y = -1;

	ov_build_frame(ov);
}

/* ---- set up --------------------------------------------------------------- */

struct smolov *smolov_new(const char *name, const struct smolov_ops *ops)
{
	struct smolov *ov;

	if (ov_one)
		return NULL;
	ov = calloc(1, sizeof(*ov));
	if (!ov)
		return NULL;
	ov_copy(ov->name, sizeof(ov->name), name);
	if (ops)
		ov->ops = *ops;
	ov->pad = 8;
	ov->pad_rgb = 0x0c0d0f;
	ov->bar = 1;
	ov->hotkey = 0xffc9;		/* F12 */
	ov_copy(ov->shots, sizeof(ov->shots), ".");
	ov->vol = 100;
	ov->gain = 1.0f;
	ov_one = ov;
	ov_lvgl_init(ov, 320, 240);
	return ov;
}

void smolov_free(struct smolov *ov)
{
	if (!ov)
		return;
	lv_indev_delete(ov->kp);
	lv_indev_delete(ov->ptr);
	lv_group_delete(ov->grp);
	lv_display_delete(ov->disp);
	free(ov->out);
	free(ov->layer);
	free(ov->ents);
	free(ov);
	ov_one = NULL;
}

void smolov_set_pad(struct smolov *ov, int pad, uint32_t rgb)
{
	ov->pad = pad < 0 ? 0 : pad > 64 ? 64 : pad;
	ov->pad_rgb = rgb & 0xffffff;
}

void smolov_set_bar(struct smolov *ov, int on) { ov->bar = !!on; }
void smolov_set_hotkey(struct smolov *ov, uint32_t keysym) { ov->hotkey = keysym; ov->bar_built = -1; }
void smolov_set_shots(struct smolov *ov, const char *dir) { ov_copy(ov->shots, sizeof(ov->shots), dir); }
void smolov_set_sound(struct smolov *ov, int has) { ov->nosound = !has; }

int smolov_drive(struct smolov *ov, const char *label, const char *exts, const char *roots)
{
	struct ov_drive *d;

	if (ov->ndrv >= OV_DRIVES)
		return -1;
	d = &ov->drv[ov->ndrv];
	ov_copy(d->label, sizeof(d->label), label);
	ov_copy(d->exts, sizeof(d->exts), exts);
	ov_copy(d->roots, sizeof(d->roots), roots ? roots : ".");
	return ov->ndrv++;
}

void smolov_drive_media(struct smolov *ov, int drive, const char *path)
{
	if (drive >= 0 && drive < ov->ndrv)
		ov_copy(ov->drv[drive].media, sizeof(ov->drv[drive].media), path);
}

void smolov_drive_led(struct smolov *ov, int drive, int lit, const char *text)
{
	if (drive < 0 || drive >= ov->ndrv)
		return;
	ov->drv[drive].lit = lit;
	ov_copy(ov->drv[drive].text, sizeof(ov->drv[drive].text), text);
}

int smolov_led(struct smolov *ov, const char *label, uint32_t rgb)
{
	if (ov->nled >= OV_LEDS)
		return -1;
	ov_copy(ov->led[ov->nled].label, sizeof(ov->led[0].label), label);
	ov->led[ov->nled].rgb = rgb & 0xffffff;
	return ov->nled++;
}

void smolov_led_set(struct smolov *ov, int led, int lit)
{
	if (led >= 0 && led < ov->nled)
		ov->led[led].lit = lit;
}

int smolov_text(struct smolov *ov, const char *label)
{
	if (ov->ntxt >= OV_TEXTS)
		return -1;
	ov_copy(ov->txt[ov->ntxt].label, sizeof(ov->txt[0].label), label);
	return ov->ntxt++;
}

void smolov_text_set(struct smolov *ov, int text, const char *value)
{
	if (text >= 0 && text < ov->ntxt)
		ov_copy(ov->txt[text].value, sizeof(ov->txt[0].value), value);
}

int smolov_setting(struct smolov *ov, const char *label, const char *command,
		   const char *values, const char *now)
{
	struct ov_setting *s;
	const char *p = values;

	if (ov->nset >= OV_SETTINGS)
		return -1;
	s = &ov->set[ov->nset];
	memset(s, 0, sizeof(*s));
	ov_copy(s->label, sizeof(s->label), label);
	ov_copy(s->cmd, sizeof(s->cmd), command);
	while (p && *p && s->nvals < OV_VALUES) {
		const char *e = strchr(p, '|');
		size_t n = e ? (size_t)(e - p) : strlen(p);

		snprintf(s->val[s->nvals++], sizeof(s->val[0]), "%.*s", (int)n, p);
		p = e ? e + 1 : NULL;
	}
	ov->nset++;
	smolov_setting_now(ov, ov->nset - 1, now);
	return ov->nset - 1;
}

static void ov_page(struct smolov *ov, enum ov_page page, int focus);

void smolov_setting_now(struct smolov *ov, int setting, const char *value)
{
	struct ov_setting *s;

	if (setting < 0 || setting >= ov->nset || !value)
		return;
	s = &ov->set[setting];
	for (int i = 0; i < s->nvals; i++)
		if (!strcmp(s->val[i], value))
			s->now = i;
}

int smolov_setting_cmd(struct smolov *ov, const char *command, const char *value)
{
	for (int i = 0; i < ov->nset; i++)
		if (!strcmp(ov->set[i].cmd, command)) {
			smolov_setting_now(ov, i, value);
			return 1;
		}
	return 0;
}

void smolov_toast(struct smolov *ov, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(ov->toast, sizeof(ov->toast), fmt, ap);
	va_end(ap);
	ov->toast_until = ov_ms() + 3000;
}

void smolov_tick(struct smolov *ov)
{
	uint64_t now = ov_ms();

	if (!ov->fps_t0)
		ov->fps_t0 = now;
	ov->frames++;
	if (now - ov->fps_t0 >= 1000) {
		ov->fps = (int)((ov->frames * 1000ull + (now - ov->fps_t0) / 2) / (now - ov->fps_t0));
		ov->frames = 0;
		ov->fps_t0 = now;
	}
}

/* ---- the machine's input -------------------------------------------------- */

static void ov_release_all(struct smolov *ov)
{
	for (int i = 0; i < ov->nheld; i++)
		if (ov->ops.key)
			ov->ops.key(ov->ops.user, ov->held[i], ov->heldcode[i], 0);
	ov->nheld = 0;
	if (ov->mbuttons && ov->ops.pointer) {
		if (ov->mrel)
			ov->ops.pointer(ov->ops.user, ov->mclient, 0, 0, 0, 1);
		else
			ov->ops.pointer(ov->ops.user, ov->mclient, ov->mx, ov->my, 0, 0);
	}
	ov->mbuttons = 0;
}

static void ov_held(struct smolov *ov, uint32_t ks, uint16_t code, int down)
{
	int i;

	for (i = 0; i < ov->nheld; i++)
		if (ov->held[i] == ks)
			break;
	if (down && i == ov->nheld && ov->nheld < OV_HELD) {
		ov->heldcode[ov->nheld] = code;
		ov->held[ov->nheld++] = ks;
	}
	if (!down && i < ov->nheld) {
		ov->nheld--;
		ov->held[i] = ov->held[ov->nheld];
		ov->heldcode[i] = ov->heldcode[ov->nheld];
	}
}

static int ov_is_held(const struct smolov *ov, uint32_t ks)
{
	for (int i = 0; i < ov->nheld; i++)
		if (ov->held[i] == ks)
			return 1;
	return 0;
}

/* ---- the picker ------------------------------------------------------------ */

static int ov_nroots(const struct ov_drive *d)
{
	int n = 1;

	for (const char *p = d->roots; *p; p++)
		n += *p == ':';
	return n;
}

static void ov_root(const struct ov_drive *d, int i, char *buf, size_t n)
{
	const char *p = d->roots, *e;
	size_t l;

	while (i-- > 0 && p) {
		p = strchr(p, ':');
		if (p)
			p++;
	}
	if (!p) {
		ov_copy(buf, n, ".");
		return;
	}
	e = strchr(p, ':');
	snprintf(buf, n, "%.*s", (int)(e ? (size_t)(e - p) : strlen(p)), p);
	/* no trailing slash, so joining is always root/sub */
	l = strlen(buf);
	while (l > 1 && buf[l - 1] == '/')
		buf[--l] = 0;
}

static int ov_ext_ok(const struct ov_drive *d, const char *name)
{
	const char *p = d->exts;
	size_t nl = strlen(name);

	if (!*p)
		return 1;
	while (*p) {
		const char *e = strchr(p, ',');
		size_t n = e ? (size_t)(e - p) : strlen(p);

		if (n && nl >= n && !strncasecmp(name + nl - n, p, n))
			return 1;
		if (!e)
			break;
		p = e + 1;
	}
	return 0;
}

static int ov_ent_cmp(const void *a, const void *b)
{
	const struct ov_entry *x = a, *y = b;

	if (x->dir != y->dir)
		return y->dir - x->dir;
	return strcasecmp(x->name, y->name);
}

static void ov_pick_dir(struct smolov *ov, char *buf, size_t n)
{
	char root[512];

	ov_root(&ov->drv[ov->pdrive], ov->proot, root, sizeof(root));
	if (ov->psub[0])
		snprintf(buf, n, "%s/%s", root, ov->psub);
	else
		ov_copy(buf, n, root);
}

static void ov_pick_list(struct smolov *ov)
{
	const struct ov_drive *d = &ov->drv[ov->pdrive];
	char dir[1600];
	DIR *dh;
	struct dirent *de;

	ov->nents = 0;
	ov->nfiles = 0;
	if (ov->proot < 0)
		return;
	ov_pick_dir(ov, dir, sizeof(dir));
	dh = opendir(dir);
	if (!dh)
		return;
	while ((de = readdir(dh))) {
		char full[2048];
		struct stat st;
		int isdir;

		if (de->d_name[0] == '.')
			continue;
		snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
		if (stat(full, &st))
			continue;
		isdir = S_ISDIR(st.st_mode);
		if (!isdir && (!S_ISREG(st.st_mode) || !ov_ext_ok(d, de->d_name)))
			continue;
		if (ov->nents == ov->capents) {
			int cap = ov->capents ? ov->capents * 2 : 64;
			struct ov_entry *e = realloc(ov->ents, (size_t)cap * sizeof(*e));

			if (!e)
				break;
			ov->ents = e;
			ov->capents = cap;
		}
		ov_copy(ov->ents[ov->nents].name, sizeof(ov->ents[0].name), de->d_name);
		ov->ents[ov->nents].dir = isdir;
		ov->nfiles += !isdir;
		ov->nents++;
	}
	closedir(dh);
	qsort(ov->ents, (size_t)ov->nents, sizeof(*ov->ents), ov_ent_cmp);
}

/* The picker on drive d, in the directory of what is in it if that is
   under one of its roots, with that disk focused */
static void ov_pick_open(struct smolov *ov, int d)
{
	const struct ov_drive *dr = &ov->drv[d];
	int nr = ov_nroots(dr);

	ov->pdrive = d;
	ov->proot = nr == 1 ? 0 : -1;
	ov->psub[0] = 0;
	ov->pwant[0] = 0;
	if (dr->media[0]) {
		for (int r = 0; r < nr; r++) {
			char root[512];
			size_t rl;

			ov_root(dr, r, root, sizeof(root));
			rl = strlen(root);
			if (!strncmp(dr->media, root, rl) && dr->media[rl] == '/') {
				const char *rest = dr->media + rl + 1;
				const char *slash = strrchr(rest, '/');

				ov->proot = r;
				if (slash)
					snprintf(ov->psub, sizeof(ov->psub), "%.*s",
						 (int)(slash - rest), rest);
				ov_copy(ov->pwant, sizeof(ov->pwant), ov_base(rest));
				break;
			}
		}
	}
	ov_pick_list(ov);
	ov_page(ov, P_PICK, 0);
}

/* ---- the frame: the bar, the badge, the menu panel ------------------------ */

static const char *ov_keyname(uint32_t ks, char *buf, size_t n)
{
	if (ks >= 0xffbe && ks <= 0xffc9)
		snprintf(buf, n, "F%u", ks - 0xffbe + 1);
	else if (ks == 0xff13)
		snprintf(buf, n, "Pause");
	else if (ks == 0xff61)
		snprintf(buf, n, "Print");
	else if (ks == 0xff14)
		snprintf(buf, n, "Scroll Lock");
	else if (ks > 0x20 && ks < 0x7f)
		snprintf(buf, n, "%c", (char)ks);
	else
		snprintf(buf, n, "Hotkey");
	return buf;
}

static void ov_menu(struct smolov *ov, int open);
static void ov_volume(struct smolov *ov, int vol, int mute);

/* A click on the bar: noted, and done once LVGL is out of the way */
static int ov_bar_what = -100;

static void ov_bar_click(lv_event_t *e)
{
	ov_bar_what = (int)(intptr_t)lv_event_get_user_data(e);
}

static void ov_bar_do(struct smolov *ov)
{
	int what = ov_bar_what;

	ov_bar_what = -100;
	if (what == -100)
		return;
	if (what == -1) {
		ov_menu(ov, 1);
	} else if (what == -2) {
		ov_volume(ov, ov->vol, !ov->mute);
		smolov_toast(ov, ov->mute ? "Sound muted" : "Sound on");
	} else if (what >= 0 && ov->ops.insert) {
		ov_menu(ov, 1);
		ov_pick_open(ov, what);
	}
}

static lv_obj_t *ov_box(lv_obj_t *parent)
{
	lv_obj_t *o = lv_obj_create(parent);

	lv_obj_remove_style_all(o);
	lv_obj_set_scrollable(o, false);
	return o;
}

static lv_obj_t *ov_lamp(lv_obj_t *parent, uint32_t rgb)
{
	lv_obj_t *l = lv_led_create(parent);

	lv_obj_set_size(l, 8, 8);
	lv_led_set_color(l, ov_col(rgb));
	lv_obj_set_style_radius(l, 2, 0);
	lv_obj_set_style_shadow_width(l, 0, 0);
	lv_led_off(l);
	return l;
}

/* An item of the bar: a row of its own, clickable unless what is -99 */
static lv_obj_t *ov_bar_item(lv_obj_t *parent, intptr_t what)
{
	lv_obj_t *o = ov_box(parent);

	lv_obj_set_size(o, LV_SIZE_CONTENT, LV_PCT(100));
	lv_obj_set_flex_flow(o, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(o, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(o, 4, 0);
	lv_obj_set_style_pad_hor(o, 3, 0);
	if (what != -99) {
		lv_obj_set_clickable(o, true);
		lv_obj_add_event_cb(o, ov_bar_click, LV_EVENT_CLICKED, (void *)what);
		lv_obj_set_style_bg_color(o, ov_col(0x30343a), LV_STATE_PRESSED);
		lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_STATE_PRESSED);
	}
	return o;
}

static int ov_bar_key(const struct smolov *ov)
{
	return ov->ndrv * 10000 + ov->nled * 100 + ov->ntxt + (int)(ov->hotkey & 0xff) * 1000000;
}

/* The bar: built again when the machine has registered more since */
static void ov_build_bar(struct smolov *ov)
{
	const lv_font_t *f = &lv_font_montserrat_12;
	char kn[24], buf[64];
	lv_obj_t *o;

	if (ov->barobj)
		lv_obj_delete(ov->barobj);
	ov->barobj = ov_box(lv_display_get_screen_active(ov->disp));
	lv_obj_set_size(ov->barobj, LV_PCT(100), BAR_H);
	lv_obj_align(ov->barobj, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_set_style_bg_color(ov->barobj, ov_col(C_BAR), 0);
	lv_obj_set_style_bg_opa(ov->barobj, LV_OPA_COVER, 0);
	lv_obj_set_style_border_side(ov->barobj, LV_BORDER_SIDE_TOP, 0);
	lv_obj_set_style_border_color(ov->barobj, ov_col(C_BAR_EDGE), 0);
	lv_obj_set_style_border_width(ov->barobj, 1, 0);
	lv_obj_set_style_pad_hor(ov->barobj, 6, 0);
	lv_obj_set_flex_flow(ov->barobj, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(ov->barobj, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
			      LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(ov->barobj, 8, 0);

	ov->b_name = ov_label(ov->barobj, f, 0xffffff, ov->name);
	for (int d = 0; d < ov->ndrv; d++) {
		struct ov_drive *dr = &ov->drv[d];

		dr->item = ov_bar_item(ov->barobj, d);
		ov_label(dr->item, f, C_BAR_TEXT, dr->label);
		dr->led = ov_lamp(dr->item, 0x30e040);
		dr->txt = ov_label(dr->item, f, 0x707880, "");
	}
	for (int i = 0; i < ov->nled; i++) {
		o = ov_bar_item(ov->barobj, -99);
		ov_label(o, f, C_BAR_TEXT, ov->led[i].label);
		ov->led[i].led = ov_lamp(o, ov->led[i].rgb);
	}
	for (int i = 0; i < ov->ntxt; i++)
		ov->txt[i].lbl = ov_label(ov->barobj, f, C_BAR_TEXT, "");

	/* what just happened, in the room left */
	ov->b_toast = ov_label(ov->barobj, f, C_VALUE, "");
	lv_obj_set_flex_grow(ov->b_toast, 1);
	lv_label_set_long_mode(ov->b_toast, LV_LABEL_LONG_MODE_DOTS);

	ov->b_paused = ov_label(ov->barobj, f, C_VALUE, LV_SYMBOL_PAUSE " paused");
	o = ov_bar_item(ov->barobj, -2);
	ov->b_vol = ov_label(o, f, C_BAR_TEXT, "");
	ov->b_fps = ov_label(ov->barobj, f, C_BAR_TEXT, "");
	o = ov_bar_item(ov->barobj, -1);
	snprintf(buf, sizeof(buf), LV_SYMBOL_LIST " %s", ov_keyname(ov->hotkey, kn, sizeof(kn)));
	ov->b_menu = ov_label(o, f, 0x8a949e, buf);

	ov->bar_built = ov_bar_key(ov);
}

static void ov_update_bar(struct smolov *ov)
{
	char buf[128];

	if (ov->bar_built != ov_bar_key(ov))
		ov_build_bar(ov);
	ov_hidden(ov->barobj, !ov->bar);
	for (int d = 0; d < ov->ndrv; d++) {
		struct ov_drive *dr = &ov->drv[d];

		if (!!dr->lit != (lv_led_get_brightness(dr->led) > LV_LED_BRIGHT_MIN))
			dr->lit ? lv_led_on(dr->led) : lv_led_off(dr->led);
		snprintf(buf, sizeof(buf), "%s", dr->media[0] ? dr->text : "-");
		ov_set_text(dr->txt, buf);
		lv_obj_set_style_text_color(dr->txt, ov_col(dr->lit ? 0xe8e8e8 : 0x707880), 0);
	}
	for (int i = 0; i < ov->nled; i++)
		if (!!ov->led[i].lit != (lv_led_get_brightness(ov->led[i].led) > LV_LED_BRIGHT_MIN))
			ov->led[i].lit ? lv_led_on(ov->led[i].led) : lv_led_off(ov->led[i].led);
	for (int i = 0; i < ov->ntxt; i++) {
		if (ov->txt[i].value[0])
			snprintf(buf, sizeof(buf), "%s %s", ov->txt[i].label, ov->txt[i].value);
		else
			buf[0] = 0;
		ov_set_text(ov->txt[i].lbl, buf);
	}
	ov_set_text(ov->b_toast, ov->toast[0] && ov_ms() < ov->toast_until ? ov->toast : "");
	ov_hidden(ov->b_paused, !ov->paused);
	ov_hidden(ov->b_vol, ov->nosound);
	if (ov->mute)
		snprintf(buf, sizeof(buf), LV_SYMBOL_MUTE " muted");
	else
		snprintf(buf, sizeof(buf), "%s %d%%",
			 ov->vol >= 50 ? LV_SYMBOL_VOLUME_MAX : LV_SYMBOL_VOLUME_MID, ov->vol);
	ov_set_text(ov->b_vol, buf);
	lv_obj_set_style_text_color(ov->b_vol, ov_col(ov->mute ? 0xe07050 : C_BAR_TEXT), 0);
	if (ov->fps > 0)
		snprintf(buf, sizeof(buf), "%d fps", ov->fps);
	else
		buf[0] = 0;
	ov_set_text(ov->b_fps, buf);
}

static void ov_build_frame(struct smolov *ov)
{
	lv_obj_t *scr = lv_display_get_screen_active(ov->disp), *t;

	/* PAUSED over the top of the picture */
	ov->badge = ov_box(scr);
	lv_obj_set_size(ov->badge, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_color(ov->badge, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(ov->badge, LV_OPA_70, 0);
	lv_obj_set_style_radius(ov->badge, 6, 0);
	lv_obj_set_style_pad_hor(ov->badge, 14, 0);
	lv_obj_set_style_pad_ver(ov->badge, 5, 0);
	ov_label(ov->badge, &lv_font_montserrat_18, C_VALUE, LV_SYMBOL_PAUSE "  PAUSED");
	lv_obj_set_hidden(ov->badge, true);

	/* the menu: the picture dimmed, a panel over it */
	ov->dim = ov_box(scr);
	lv_obj_set_style_bg_color(ov->dim, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(ov->dim, LV_OPA_50, 0);
	lv_obj_set_hidden(ov->dim, true);

	ov->panel = ov_box(scr);
	lv_obj_set_style_bg_color(ov->panel, ov_col(C_PANEL), 0);
	lv_obj_set_style_bg_opa(ov->panel, 236, 0);
	lv_obj_set_style_border_color(ov->panel, ov_col(C_EDGE), 0);
	lv_obj_set_style_border_width(ov->panel, 1, 0);
	lv_obj_set_style_radius(ov->panel, 6, 0);
	lv_obj_set_style_clip_corner(ov->panel, true, 0);
	lv_obj_set_flex_flow(ov->panel, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_hidden(ov->panel, true);

	t = ov_box(ov->panel);
	lv_obj_set_size(t, LV_PCT(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_color(t, ov_col(C_TITLE), 0);
	lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
	lv_obj_set_style_pad_hor(t, 12, 0);
	lv_obj_set_style_pad_ver(t, 6, 0);
	ov->title = ov_label(t, &lv_font_montserrat_16, 0xffffff, "");
	lv_obj_set_width(ov->title, LV_PCT(100));
	lv_label_set_long_mode(ov->title, LV_LABEL_LONG_MODE_DOTS);

	ov->list = ov_box(ov->panel);
	lv_obj_set_width(ov->list, LV_PCT(100));
	lv_obj_set_flex_grow(ov->list, 1);
	lv_obj_set_flex_flow(ov->list, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_scrollable(ov->list, true);
	lv_obj_set_scroll_dir(ov->list, LV_DIR_VER);
	lv_obj_set_style_pad_all(ov->list, 4, 0);
	lv_obj_set_style_pad_row(ov->list, 0, 0);

	t = ov_box(ov->panel);
	lv_obj_set_size(t, LV_PCT(100), LV_SIZE_CONTENT);
	lv_obj_set_style_pad_hor(t, 12, 0);
	lv_obj_set_style_pad_ver(t, 5, 0);
	lv_obj_set_style_border_side(t, LV_BORDER_SIDE_TOP, 0);
	lv_obj_set_style_border_color(t, ov_col(0x30363e), 0);
	lv_obj_set_style_border_width(t, 1, 0);
	ov->hint = ov_label(t, &lv_font_montserrat_12, C_DIM, "");
	lv_obj_set_width(ov->hint, LV_PCT(100));
	lv_label_set_long_mode(ov->hint, LV_LABEL_LONG_MODE_DOTS);

	ov_build_bar(ov);
}

/* Where the panel, the dimming and the badge go, for this frame's geometry */
static void ov_place(struct smolov *ov)
{
	int barh = ov->bar ? BAR_H : 0;
	int w = ov->ow - 16 < PANEL_W ? ov->ow - 16 : PANEL_W;
	int h = ov->oh - barh - 16;

	if (h > ov->nrows * ROW_H + 72)
		h = ov->nrows * ROW_H + 72;
	if (h < 100)
		h = 100;
	lv_obj_set_pos(ov->dim, ov->pic_x, ov->pic_y);
	lv_obj_set_size(ov->dim, ov->pic_w, ov->pic_h);
	lv_obj_set_pos(ov->panel, (ov->ow - w) / 2, (ov->oh - barh - h) / 2);
	if (w != lv_obj_get_width(ov->panel) || h != lv_obj_get_height(ov->panel)) {
		/* a new size (the picture's changed): keep the focus in view */
		lv_obj_t *f = lv_group_get_focused(ov->grp);

		lv_obj_set_size(ov->panel, w, h);
		lv_obj_update_layout(ov->panel);
		if (f && ov->open)
			lv_obj_scroll_to_view(f, LV_ANIM_OFF);
	}
	lv_obj_align(ov->badge, LV_ALIGN_TOP_MID, 0, ov->pic_y + 12);
}

/* ---- the menu's rows ------------------------------------------------------- */

static void ov_row_event(lv_event_t *e)
{
	struct smolov *ov = ov_one;
	lv_event_code_t code = lv_event_get_code(e);
	int row = (int)(intptr_t)lv_event_get_user_data(e);

	if (code == LV_EVENT_CLICKED) {
		ov->act = A_ACTIVATE;
		ov->act_row = row;
		ov->act_dir = 0;
	} else if (code == LV_EVENT_KEY) {
		uint32_t k = lv_event_get_key(e);

		ov->act_row = row;
		if (k == LV_KEY_RIGHT || k == LV_KEY_LEFT) {
			ov->act = A_ACTIVATE;
			ov->act_dir = k == LV_KEY_RIGHT ? 1 : -1;
		} else if (k == LV_KEY_ESC) {
			ov->act = A_ESC;
		} else if (k == LV_KEY_BACKSPACE) {
			ov->act = A_BACK;
		} else if (k == LV_KEY_HOME || k == LV_KEY_END || (k > ' ' && k < 0x7f) ||
			   k == 0xff55 || k == 0xff56) {
			ov->act = A_JUMP;
			ov->act_key = k;
		}
	} else if (code == LV_EVENT_FOCUSED) {
		lv_obj_scroll_to_view(lv_event_get_target(e), LV_ANIM_OFF);
	}
}

static struct ov_rowinfo *ov_row(struct smolov *ov, enum ov_kind kind, int arg,
				 const char *icon, const char *left, const char *right,
				 uint32_t lcol)
{
	const lv_font_t *f = &lv_font_montserrat_14;
	struct ov_rowinfo *ri;
	lv_obj_t *o, *l;
	char buf[320];

	if (ov->nrows == ov_ri_cap) {
		int cap = ov_ri_cap ? ov_ri_cap * 2 : 64;
		struct ov_rowinfo *n = realloc(ov_ri, (size_t)cap * sizeof(*n));

		if (!n)
			return NULL;
		ov_ri = n;
		ov_ri_cap = cap;
	}
	ri = &ov_ri[ov->nrows];
	memset(ri, 0, sizeof(*ri));
	ri->kind = kind;
	ri->arg = arg;

	o = ov_box(ov->list);
	ri->obj = o;
	lv_obj_set_size(o, LV_PCT(100), ROW_H);
	lv_obj_set_style_radius(o, 3, 0);
	lv_obj_set_style_pad_hor(o, 8, 0);
	lv_obj_set_style_bg_color(o, ov_col(C_SEL), LV_STATE_FOCUSED);
	lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_STATE_FOCUSED);
	lv_obj_set_style_bg_color(o, ov_col(0x2a3a4c), LV_STATE_PRESSED);
	lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_STATE_PRESSED);
	lv_obj_set_flex_flow(o, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(o, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(o, 8, 0);
	lv_obj_set_clickable(o, true);
	lv_obj_add_event_cb(o, ov_row_event, LV_EVENT_ALL, (void *)(intptr_t)ov->nrows);
	lv_group_add_obj(ov->grp, o);

	snprintf(buf, sizeof(buf), "%s%s%s", icon ? icon : "", icon ? "  " : "", left);
	l = ov_label(o, f, lcol, buf);
	lv_obj_set_flex_grow(l, 1);
	lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
	if (kind == R_VOLUME) {
		ri->bar = lv_bar_create(o);
		lv_obj_set_size(ri->bar, 130, 8);
		lv_bar_set_range(ri->bar, 0, 100);
		lv_obj_set_style_bg_color(ri->bar, ov_col(0x3a4048), LV_PART_MAIN);
		lv_obj_set_style_bg_opa(ri->bar, LV_OPA_COVER, LV_PART_MAIN);
		lv_obj_set_style_bg_color(ri->bar, ov_col(0x60b0f0), LV_PART_INDICATOR);
	}
	if (right) {
		ri->right = ov_label(o, f, kind == R_FILE || kind == R_EJECT ? C_DIM : C_VALUE, right);
		lv_obj_set_style_max_width(ri->right, PANEL_W / 2, 0);
		lv_label_set_long_mode(ri->right, LV_LABEL_LONG_MODE_DOTS);
	}
	ov->nrows++;
	return ri;
}

/* The values rows show, which change without the page being built again */
static void ov_row_values(struct smolov *ov)
{
	char buf[96];

	for (int i = 0; i < ov->nrows; i++) {
		struct ov_rowinfo *ri = &ov_ri[i];

		switch (ri->kind) {
		case R_VOLUME:
			lv_bar_set_value(ri->bar, ov->vol, LV_ANIM_OFF);
			lv_obj_set_style_bg_color(ri->bar, ov_col(ov->mute ? 0x806050 : 0x60b0f0),
						  LV_PART_INDICATOR);
			snprintf(buf, sizeof(buf), "%d%%", ov->vol);
			ov_set_text(ri->right, buf);
			break;
		case R_MUTE:
			ov_set_text(ri->right, ov->mute ? "muted" : "on");
			break;
		case R_SETTING:
			snprintf(buf, sizeof(buf), LV_SYMBOL_LEFT " %s " LV_SYMBOL_RIGHT,
				 ov->set[ri->arg].nvals ? ov->set[ri->arg].val[ov->set[ri->arg].now] : "");
			ov_set_text(ri->right, buf);
			break;
		case R_BAR:
			ov_set_text(ri->right, ov->bar ? "on" : "off");
			break;
		case R_PAUSE:
			ov_set_text(ri->right, ov->paused ? "paused" : "running");
			break;
		default:
			break;
		}
	}
}

/* Build page `page` and focus row `focus` (or the picker's wanted entry) */
static void ov_page(struct smolov *ov, enum ov_page page, int focus)
{
	const struct ov_drive *pd = &ov->drv[ov->pdrive];
	char buf[1700];
	int want = -1;

	ov->page = page;
	lv_group_remove_all_objs(ov->grp);
	lv_obj_clean(ov->list);
	ov->nrows = 0;

	switch (page) {
	case P_MAIN:
		ov_set_text(ov->title, ov->name);
		snprintf(buf, sizeof(buf), "Back to the %s", ov->name);
		ov_row(ov, R_BACK, 0, LV_SYMBOL_PLAY, buf, NULL, C_VALUE);
		if (ov->ops.pause)
			ov_row(ov, R_PAUSE, 0, LV_SYMBOL_PAUSE, "Pause", "", C_TEXT);
		if (ov->ops.reset) {
			snprintf(buf, sizeof(buf), "%s...",
				 ov->ops.reset_name ? ov->ops.reset_name : "Reset");
			ov_row(ov, R_RESET, 0, LV_SYMBOL_REFRESH, buf, NULL, C_TEXT);
		}
		for (int d = 0; d < ov->ndrv; d++)
			ov_row(ov, R_DRIVE, d, LV_SYMBOL_DRIVE, ov->drv[d].label,
			       ov->drv[d].media[0] ? ov_base(ov->drv[d].media) : "empty", C_TEXT);
		if (!ov->nosound) {
			ov_row(ov, R_VOLUME, 0, LV_SYMBOL_VOLUME_MAX, "Volume", "", C_TEXT);
			ov_row(ov, R_MUTE, 0, LV_SYMBOL_MUTE, "Sound", "", C_TEXT);
		}
		for (int s = 0; s < ov->nset; s++)
			ov_row(ov, R_SETTING, s, LV_SYMBOL_SETTINGS, ov->set[s].label, "", C_TEXT);
		ov_row(ov, R_BAR, 0, LV_SYMBOL_BARS, "Status bar", "", C_TEXT);
		ov_row(ov, R_SHOT, 0, LV_SYMBOL_IMAGE, "Screenshot", NULL, C_TEXT);
		ov_set_text(ov->hint, LV_SYMBOL_UP LV_SYMBOL_DOWN " choose    Enter / "
			    LV_SYMBOL_LEFT LV_SYMBOL_RIGHT " change    Esc close");
		break;
	case P_CONFIRM:
		if (ov->ops.reset_name)
			snprintf(buf, sizeof(buf), "%s to the %s?", ov->ops.reset_name, ov->name);
		else
			snprintf(buf, sizeof(buf), "Reset the %s?", ov->name);
		ov_set_text(ov->title, buf);
		if (ov->ops.reset_name)
			snprintf(buf, sizeof(buf), "%s", ov->ops.reset_name);
		else
			snprintf(buf, sizeof(buf), "Reset the %s", ov->name);
		ov_row(ov, R_YES, 0, LV_SYMBOL_REFRESH, buf, NULL, C_TEXT);
		ov_row(ov, R_NO, 0, LV_SYMBOL_CLOSE, "Cancel", NULL, C_TEXT);
		ov_set_text(ov->hint, "Enter choose    Esc back");
		break;
	case P_PICK: {
		char dirp[1600];

		if (ov->proot < 0) {
			snprintf(buf, sizeof(buf), "%s: a disk from", pd->label);
		} else {
			ov_pick_dir(ov, dirp, sizeof(dirp));
			snprintf(buf, sizeof(buf), "%s: %s/", pd->label, dirp);
		}
		ov_set_text(ov->title, buf);
		if (pd->media[0])
			ov_row(ov, R_EJECT, 0, LV_SYMBOL_EJECT, "Eject", ov_base(pd->media), C_VALUE);
		if (ov->proot < 0) {
			for (int r = 0; r < ov_nroots(pd); r++) {
				char root[512];

				ov_root(pd, r, root, sizeof(root));
				if (ov->pwant[0] && !strcmp(root, ov->pwant))
					want = ov->nrows;
				snprintf(buf, sizeof(buf), "%s/", root);
				ov_row(ov, R_ROOT, r, LV_SYMBOL_DIRECTORY, buf, NULL, C_DIR);
			}
		} else {
			size_t dl;

			if (ov->psub[0] || ov_nroots(pd) > 1)
				ov_row(ov, R_UP, 0, LV_SYMBOL_UP, "..", NULL, C_DIR);
			if (ov->nfiles > 1 && ov->pdrive + 1 < ov->ndrv) {
				int last = ov->pdrive + ov->nfiles - 1;
				char r[64];

				if (last >= ov->ndrv)
					last = ov->ndrv - 1;
				snprintf(buf, sizeof(buf), "All %d disks", ov->nfiles);
				snprintf(r, sizeof(r), "%s - %s", pd->label, ov->drv[last].label);
				ov_row(ov, R_ALL, 0, LV_SYMBOL_COPY, buf, r, C_VALUE);
			}
			ov_pick_dir(ov, dirp, sizeof(dirp));
			dl = strlen(dirp);
			for (int i = 0; i < ov->nents; i++) {
				const struct ov_entry *e = &ov->ents[i];
				int in = !e->dir && !strncmp(pd->media, dirp, dl) &&
					 pd->media[dl] == '/' && !strcmp(pd->media + dl + 1, e->name);

				if (ov->pwant[0] && !strcmp(e->name, ov->pwant))
					want = ov->nrows;
				if (e->dir) {
					snprintf(buf, sizeof(buf), "%s/", e->name);
					ov_row(ov, R_DIR, i, LV_SYMBOL_DIRECTORY, buf, NULL, C_DIR);
				} else {
					ov_row(ov, R_FILE, i, LV_SYMBOL_FILE, e->name,
					       in ? "in the drive" : NULL, C_TEXT);
				}
			}
		}
		if (!ov->nrows)
			ov_row(ov, R_NONE, 0, LV_SYMBOL_WARNING, "Nothing here", NULL, C_DIM);
		ov_set_text(ov->hint, LV_SYMBOL_UP LV_SYMBOL_DOWN " choose    Enter insert    "
			    LV_SYMBOL_LEFT " up    Esc menu");
		break;
	}
	}
	ov->pwant[0] = 0;
	if (want >= 0)
		focus = want;
	else if (page == P_PICK)
		/* the first thing listed, past Eject and the way up */
		for (int i = ov->nrows - 1; i >= 0; i--)
			if (ov_ri[i].kind == R_DIR || ov_ri[i].kind == R_FILE ||
			    ov_ri[i].kind == R_ROOT)
				focus = i;
	if (focus >= ov->nrows)
		focus = ov->nrows - 1;
	if (focus < 0)
		focus = 0;
	ov_row_values(ov);
	ov_place(ov);
	lv_obj_update_layout(ov->panel);
	if (ov->nrows) {
		lv_group_focus_obj(ov_ri[focus].obj);
		lv_obj_scroll_to_view(ov_ri[focus].obj, LV_ANIM_OFF);
	}
}

static int ov_focused(struct smolov *ov)
{
	lv_obj_t *f = lv_group_get_focused(ov->grp);

	for (int i = 0; i < ov->nrows; i++)
		if (ov_ri[i].obj == f)
			return i;
	return 0;
}

/* ---- doing things -------------------------------------------------------------- */

/*
 * LVGL's keypad goes by changes of state, so a key it saw go down and never
 * saw come up - the Escape that closed the menu, whose release went to the
 * machine's side - would swallow the next key pressed. Every key the keypad
 * has is let go of whenever the menu opens or closes.
 */
static void ov_kp_flush(struct smolov *ov)
{
	ov->kq_r = ov->kq_w = 0;
	ov->keyq[0].key = ov->kp_last;
	ov->keyq[0].down = 0;
	ov->kq_w = 1;
	lv_indev_read(ov->kp);
	ov->kq_r = ov->kq_w = 0;
}

static void ov_menu(struct smolov *ov, int open)
{
	if (open == ov->open)
		return;
	ov_kp_flush(ov);
	if (open) {
		ov_release_all(ov);
		ov->open = 1;
		ov_page(ov, P_MAIN, 0);
	} else {
		ov->open = 0;
		lv_group_remove_all_objs(ov->grp);
		lv_obj_clean(ov->list);
		ov->nrows = 0;
		ov->lp_down = 0;
		lv_indev_reset(ov->ptr, NULL);
	}
	ov_hidden(ov->panel, !open);
	ov_hidden(ov->dim, !open);
	if (ov->ops.menu)
		ov->ops.menu(ov->ops.user, open);
}

void smolov_menu_open(struct smolov *ov, int open) { ov_menu(ov, !!open); }
int smolov_menu_is_open(const struct smolov *ov) { return ov->open; }

static int ov_insert(struct smolov *ov, int d, const char *path)
{
	if (!ov->ops.insert)
		return -1;
	if (ov->ops.insert(ov->ops.user, d, path)) {
		smolov_toast(ov, "%s: %s did not go in", ov->drv[d].label,
			     path ? ov_base(path) : "eject");
		return -1;
	}
	smolov_drive_media(ov, d, path);
	if (path)
		smolov_toast(ov, "%s: %s", ov->drv[d].label, ov_base(path));
	else
		smolov_toast(ov, "%s: ejected", ov->drv[d].label);
	return 0;
}

static void ov_volume(struct smolov *ov, int vol, int mute)
{
	ov->vol = vol < 0 ? 0 : vol > 100 ? 100 : vol;
	ov->mute = !!mute;
	if (ov->ops.volume)
		ov->ops.volume(ov->ops.user, ov->vol, ov->mute);
	if (ov->open)
		ov_row_values(ov);
}

int smolov_volume(const struct smolov *ov, int *mute)
{
	if (mute)
		*mute = ov->mute;
	return ov->vol;
}

void smolov_set_volume(struct smolov *ov, int volume, int mute)
{
	ov_volume(ov, volume, mute);
}

static void ov_setting_step(struct smolov *ov, int s, int dir)
{
	struct ov_setting *st = &ov->set[s];
	char cmd[96];
	int v;

	if (!st->nvals)
		return;
	v = (st->now + dir + st->nvals) % st->nvals;
	snprintf(cmd, sizeof(cmd), "%s %s", st->cmd, st->val[v]);
	if (ov->ops.command && ov->ops.command(ov->ops.user, cmd) == 0) {
		st->now = v;
		smolov_toast(ov, "%s: %s", st->label, st->val[v]);
	}
	ov_row_values(ov);
}

/* PNG, stored rather than deflated: no zlib, and a screenshot is not kept
   for its size */
static uint32_t ov_crc_tab[256];

static uint32_t ov_crc(uint32_t c, const uint8_t *p, size_t n)
{
	if (!ov_crc_tab[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t k = i;

			for (int j = 0; j < 8; j++)
				k = k & 1 ? 0xedb88320u ^ (k >> 1) : k >> 1;
			ov_crc_tab[i] = k;
		}
	c = ~c;
	while (n--)
		c = ov_crc_tab[(c ^ *p++) & 255] ^ (c >> 8);
	return ~c;
}

static void ov_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void ov_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n)
{
	uint8_t hdr[8];
	uint32_t c;

	ov_be32(hdr, n);
	memcpy(hdr + 4, type, 4);
	fwrite(hdr, 1, 8, f);
	if (n)
		fwrite(data, 1, n, f);
	c = ov_crc(0, hdr + 4, 4);
	c = ov_crc(c, data, n);
	ov_be32(hdr, c);
	fwrite(hdr, 1, 4, f);
}

static int ov_png(const char *path, const uint32_t *px, int w, int h, int stride)
{
	size_t row = (size_t)w * 3 + 1, raw = row * (size_t)h;
	size_t blocks = (raw + 65534) / 65535, zn = 2 + raw + blocks * 5 + 4;
	uint8_t *z = malloc(zn), *r = malloc(row), ihdr[13];
	uint32_t a = 1, b = 0;
	size_t o = 0, left = raw, in_block = 0;
	FILE *f;

	if (!z || !r) {
		free(z);
		free(r);
		return -1;
	}
	z[o++] = 0x78;
	z[o++] = 0x01;
	for (int y = 0; y < h; y++) {
		r[0] = 0;
		for (int x = 0; x < w; x++) {
			uint32_t p = px[(size_t)y * (size_t)stride + (size_t)x];

			r[1 + 3 * x] = (uint8_t)(p >> 16);
			r[2 + 3 * x] = (uint8_t)(p >> 8);
			r[3 + 3 * x] = (uint8_t)p;
		}
		for (size_t i = 0; i < row; i++) {
			if (!in_block) {
				size_t n = left < 65535 ? left : 65535;

				z[o++] = left == n;
				z[o++] = (uint8_t)n;
				z[o++] = (uint8_t)(n >> 8);
				z[o++] = (uint8_t)~n;
				z[o++] = (uint8_t)(~n >> 8);
				in_block = n;
			}
			z[o++] = r[i];
			a = (a + r[i]) % 65521;
			b = (b + a) % 65521;
			in_block--;
			left--;
		}
	}
	ov_be32(z + o, (b << 16) | a);
	o += 4;
	f = fopen(path, "wb");
	if (f) {
		fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
		ov_be32(ihdr, (uint32_t)w);
		ov_be32(ihdr + 4, (uint32_t)h);
		ihdr[8] = 8;
		ihdr[9] = 2;
		ihdr[10] = ihdr[11] = ihdr[12] = 0;
		ov_chunk(f, "IHDR", ihdr, 13);
		ov_chunk(f, "IDAT", z, (uint32_t)o);
		ov_chunk(f, "IEND", NULL, 0);
		fclose(f);
	}
	free(z);
	free(r);
	return f ? 0 : -1;
}

/* The machine's picture (whole = 0) or the whole composed frame (1) */
static void ov_shot(struct smolov *ov, const char *path, int whole)
{
	char name[1024], *p;
	time_t t = time(NULL);
	struct tm tm;
	int rc;

	if (!ov->pic) {
		smolov_toast(ov, "No picture yet");
		return;
	}
	if (!path || !*path) {
		localtime_r(&t, &tm);
		mkdir(ov->shots, 0755);
		snprintf(name, sizeof(name), "%s/%s-%04d%02d%02d-%02d%02d%02d.png", ov->shots,
			 ov->name, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
			 tm.tm_min, tm.tm_sec);
		for (p = name + strlen(ov->shots) + 1; *p; p++)
			if (*p == ' ' || *p == '/')
				*p = '_';
		path = name;
	}
	if (whole)
		rc = ov_png(path, ov->out, ov->ow, ov->oh, ov->ow);
	else
		rc = ov_png(path, ov->pic, ov->pic_w, ov->pic_h, ov->pic_stride);
	if (rc)
		smolov_toast(ov, "Screenshot: %s", strerror(errno));
	else if (!whole)
		smolov_toast(ov, "Saved %s", path);
}

/* The main page, on the row that led to the page being left */
static void ov_to_main(struct smolov *ov)
{
	int focus = 0, d = ov->pdrive;
	enum ov_page was = ov->page;

	ov_page(ov, P_MAIN, 0);
	for (int i = 0; i < ov->nrows; i++)
		if ((was == P_PICK && ov_ri[i].kind == R_DRIVE && ov_ri[i].arg == d) ||
		    (was == P_CONFIRM && ov_ri[i].kind == R_RESET))
			focus = i;
	lv_group_focus_obj(ov_ri[focus].obj);
}

static void ov_back(struct smolov *ov)
{
	if (ov->page == P_MAIN) {
		ov_menu(ov, 0);
		return;
	}
	if (ov->page == P_PICK && (ov->psub[0] || (ov->proot >= 0 &&
						   ov_nroots(&ov->drv[ov->pdrive]) > 1))) {
		/* up a directory, onto the one that was left */
		char *s = strrchr(ov->psub, '/');

		if (ov->psub[0]) {
			ov_copy(ov->pwant, sizeof(ov->pwant), s ? s + 1 : ov->psub);
			if (s)
				*s = 0;
			else
				ov->psub[0] = 0;
		} else {
			ov_root(&ov->drv[ov->pdrive], ov->proot, ov->pwant, sizeof(ov->pwant));
			ov->proot = -1;
		}
		ov_pick_list(ov);
		ov_page(ov, P_PICK, 0);
		return;
	}
	ov_to_main(ov);
}

static void ov_activate(struct smolov *ov, int row, int dir)
{
	struct ov_rowinfo r;

	if (row < 0 || row >= ov->nrows)
		return;
	r = ov_ri[row];
	switch (r.kind) {
	case R_NONE:
		if (dir < 0)
			ov_back(ov);
		break;
	case R_BACK:
		if (dir >= 0)
			ov_menu(ov, 0);
		break;
	case R_PAUSE:
		if (ov->ops.pause(ov->ops.user, !ov->paused) == 0) {
			ov->paused = !ov->paused;
			ov_row_values(ov);
			if (!ov->paused)
				ov_menu(ov, 0);
		}
		break;
	case R_RESET:
		if (dir >= 0)
			ov_page(ov, P_CONFIRM, 1);
		break;
	case R_YES:
		if (dir)
			break;
		ov->ops.reset(ov->ops.user);
		smolov_toast(ov, "%s", ov->ops.reset_name ? ov->ops.reset_name : "Reset");
		ov->paused = 0;
		ov_menu(ov, 0);
		break;
	case R_NO:
		if (!dir || dir < 0)
			ov_back(ov);
		break;
	case R_DRIVE:
		if (ov->ops.insert && dir >= 0)
			ov_pick_open(ov, r.arg);
		break;
	case R_VOLUME:
		if (dir)
			ov_volume(ov, ov->vol + 10 * dir, 0);
		else
			ov_volume(ov, ov->vol, !ov->mute);
		break;
	case R_MUTE:
		ov_volume(ov, ov->vol, !ov->mute);
		break;
	case R_SETTING:
		ov_setting_step(ov, r.arg, dir < 0 ? -1 : 1);
		break;
	case R_BAR:
		ov->bar = !ov->bar;
		ov_row_values(ov);
		break;
	case R_SHOT:
		if (!dir)
			ov_shot(ov, NULL, 0);
		break;
	case R_EJECT:
		if (dir < 0)
			ov_back(ov);
		else if (!dir && ov_insert(ov, ov->pdrive, NULL) == 0)
			ov_menu(ov, 0);
		break;
	case R_UP:
		ov_back(ov);
		break;
	case R_ROOT:
		if (dir < 0) {
			ov_back(ov);
			break;
		}
		ov->proot = r.arg;
		ov->psub[0] = 0;
		ov_pick_list(ov);
		ov_page(ov, P_PICK, 0);
		break;
	case R_DIR: {
		size_t l = strlen(ov->psub);

		if (dir < 0) {
			ov_back(ov);
			break;
		}
		snprintf(ov->psub + l, sizeof(ov->psub) - l, "%s%s", l ? "/" : "",
			 ov->ents[r.arg].name);
		ov_pick_list(ov);
		ov_page(ov, P_PICK, 0);
		break;
	}
	case R_FILE: {
		char dirp[1600], path[2048];

		if (dir < 0) {
			ov_back(ov);
			break;
		}
		if (dir > 0)
			break;
		ov_pick_dir(ov, dirp, sizeof(dirp));
		snprintf(path, sizeof(path), "%s/%s", dirp, ov->ents[r.arg].name);
		if (ov_insert(ov, ov->pdrive, path) == 0)
			ov_menu(ov, 0);
		break;
	}
	case R_ALL: {
		char dirp[1600], path[2048];
		int d = ov->pdrive, ok = 0;

		if (dir < 0) {
			ov_back(ov);
			break;
		}
		if (dir > 0)
			break;
		ov_pick_dir(ov, dirp, sizeof(dirp));
		for (int i = 0; i < ov->nents && d < ov->ndrv; i++) {
			if (ov->ents[i].dir)
				continue;
			snprintf(path, sizeof(path), "%s/%s", dirp, ov->ents[i].name);
			ok += ov_insert(ov, d++, path) == 0;
		}
		smolov_toast(ov, "%d disks in %s - %s", ok, ov->drv[ov->pdrive].label,
			     ov->drv[d - 1].label);
		ov_menu(ov, 0);
		break;
	}
	}
}

/* A row's key that LVGL has no meaning for: Home, End, Page Up and Down,
   and a letter, which goes to the next row starting with it */
static void ov_jump(struct smolov *ov, uint32_t k)
{
	int n = ov->nrows, at = ov_focused(ov), to = at;
	int page = (lv_obj_get_height(ov->list) - 8) / ROW_H;

	if (!n)
		return;
	if (page < 1)
		page = 1;
	if (k == LV_KEY_HOME)
		to = 0;
	else if (k == LV_KEY_END)
		to = n - 1;
	else if (k == 0xff55)
		to = at > page ? at - page : 0;
	else if (k == 0xff56)
		to = at + page < n ? at + page : n - 1;
	else
		for (int s = 1; s <= n; s++) {
			int i = (at + s) % n;
			const char *t = lv_label_get_text(lv_obj_get_child(ov_ri[i].obj, 0));
			const char *sp = strstr(t, "  ");

			/* past the icon and its two spaces */
			if (sp)
				t = sp + 2;
			if (((uint32_t)(unsigned char)t[0] | 0x20) == (k | 0x20)) {
				to = i;
				break;
			}
		}
	lv_group_focus_obj(ov_ri[to].obj);
}

static void ov_do(struct smolov *ov)
{
	enum ov_act a = ov->act;

	ov->act = A_NONE;
	switch (a) {
	case A_NONE:
		break;
	case A_ACTIVATE:
		ov_activate(ov, ov->act_row, ov->act_dir);
		break;
	case A_BACK:
		ov_back(ov);
		break;
	case A_ESC:
		/* out of a page altogether: the picker's directories are Left's */
		if (ov->page == P_PICK)
			ov_to_main(ov);
		else
			ov_back(ov);
		break;
	case A_JUMP:
		ov_jump(ov, ov->act_key);
		break;
	}
	ov_bar_do(ov);
}

/* X keysym to an LVGL key: what the group and the rows understand */
static uint32_t ov_lvkey(uint32_t ks)
{
	switch (ks) {
	case 0xff52: case 0xff97: return LV_KEY_PREV;	/* Up */
	case 0xff54: case 0xff99: return LV_KEY_NEXT;	/* Down */
	case 0xff09: return LV_KEY_NEXT;		/* Tab */
	case 0xff51: case 0xff96: return LV_KEY_LEFT;
	case 0xff53: case 0xff98: return LV_KEY_RIGHT;
	case 0xff0d: case 0xff8d: case ' ': return LV_KEY_ENTER;
	case 0xff1b: return LV_KEY_ESC;
	case 0xff08: return LV_KEY_BACKSPACE;
	case 0xff50: case 0xff95: return LV_KEY_HOME;
	case 0xff57: case 0xff9c: return LV_KEY_END;
	case 0xff55: case 0xff9a: return 0xff55;	/* Page Up */
	case 0xff56: case 0xff9b: return 0xff56;	/* Page Down */
	}
	if (ks > 0x20 && ks < 0x7f)
		return ks;
	return 0;
}

void smolov_key(struct smolov *ov, uint32_t ks, uint16_t code, int down)
{
	if (ks == 0xffe1 || ks == 0xffe2) {
		int bit = ks == 0xffe1 ? 1 : 2;

		ov->shift = down ? ov->shift | bit : ov->shift & ~bit;
	}
	if (ks == ov->hotkey && !(ov->shift && !ov->open)) {
		if (down)
			ov_menu(ov, !ov->open);
		return;
	}
	if (ov->open) {
		uint32_t k = ov_lvkey(ks);

		if (!k)
			return;
		ov->keyq[ov->kq_w].key = k;
		ov->keyq[ov->kq_w].down = down;
		ov->kq_w = (ov->kq_w + 1) % OV_KEYQ;
		if (ov->kq_w == ov->kq_r)
			ov->kq_r = (ov->kq_r + 1) % OV_KEYQ;
		lv_indev_read(ov->kp);
		ov_do(ov);
		return;
	}
	/* a key let go of that the machine never saw go down stays here */
	if (!down && !ov_is_held(ov, ks))
		return;
	ov_held(ov, ks, code, down);
	if (ov->ops.key)
		ov->ops.key(ov->ops.user, ks, code, down);
}

/* ---- the pointer ---------------------------------------------------------------- */

static int ov_in(int x, int y, int rx, int ry, int rw, int rh)
{
	return x >= rx && y >= ry && x < rx + rw && y < ry + rh;
}

/* The pointer to LVGL: over the menu, or a press on the frame outside
   the picture */
static void ov_lv_pointer(struct smolov *ov, int x, int y, unsigned int buttons)
{
	unsigned int pressed = buttons & ~ov->pbuttons;

	if (ov->open && (pressed & 24)) {
		lv_obj_scroll_by_bounded(ov->list, 0, pressed & 8 ? 3 * ROW_H : -3 * ROW_H,
					 LV_ANIM_OFF);
		return;
	}
	if (ov->open && (pressed & 4)) {
		ov_back(ov);
		return;
	}
	if (ov->open && (pressed & 1) && !ov_in(x, y, lv_obj_get_x(ov->panel),
						 lv_obj_get_y(ov->panel),
						 lv_obj_get_width(ov->panel),
						 lv_obj_get_height(ov->panel))) {
		ov_menu(ov, 0);
		return;
	}
	ov->lp_x = x;
	ov->lp_y = y;
	ov->lp_down = buttons & 1;
	lv_indev_read(ov->ptr);
	ov_do(ov);
}

void smolov_pointer(struct smolov *ov, int client, int x, int y, unsigned int buttons,
		    int relative)
{
	unsigned int pressed = buttons & ~ov->pbuttons;

	if (ov->open) {
		if (!relative)
			ov_lv_pointer(ov, x, y, buttons);
		ov->pbuttons = buttons;
		return;
	}
	/* A press on the frame is the frame's (the bar's items), and so is
	   everything until the button comes up */
	if (!relative && (ov->lvgl_press ||
			  ((pressed & 1) && !ov_in(x, y, ov->pic_x, ov->pic_y, ov->pic_w, ov->pic_h)))) {
		ov->lvgl_press = buttons & 1;
		ov_lv_pointer(ov, x, y, buttons);
		ov->pbuttons = buttons;
		return;
	}
	ov->pbuttons = buttons;
	if (!relative) {
		x -= ov->pic_x;
		y -= ov->pic_y;
		x = x < 0 ? 0 : x >= ov->pic_w ? ov->pic_w - 1 : x;
		y = y < 0 ? 0 : y >= ov->pic_h ? ov->pic_h - 1 : y;
	}
	ov->mx = x;
	ov->my = y;
	ov->mrel = relative;
	ov->mclient = client;
	ov->mbuttons = buttons;
	if (ov->ops.pointer)
		ov->ops.pointer(ov->ops.user, client, x, y, buttons, relative);
}

void smolov_event(struct smolov *ov, const struct smol2d_event *ev)
{
	switch (ev->type) {
	case SMOL2D_EV_KEY:
		smolov_key(ov, ev->keysym, ev->code, ev->down);
		break;
	case SMOL2D_EV_POINTER:
		smolov_pointer(ov, ev->seat, ev->x, ev->y, ev->buttons, ev->relative);
		break;
	default:
		break;
	}
}

/* ---- composing ------------------------------------------------------------------- */

int smolov_compose(struct smolov *ov, const uint32_t *pic, int w, int h, int stride)
{
	int barh = ov->bar ? BAR_H : 0, ow, oh, changed = 0;

	if (ov->fixw > 0) {
		ow = ov->fixw;
		oh = ov->fixh;
	} else {
		ow = w + 2 * ov->pad;
		oh = h + 2 * ov->pad + barh;
		/* room for the bar under a small picture */
		if (barh && ow < 400)
			ow = 400;
	}
	if ((size_t)ow * (size_t)oh > ov->cap) {
		uint32_t *n = realloc(ov->out, (size_t)ow * (size_t)oh * 4);

		if (!n)
			return 0;
		ov->out = n;
		ov->cap = (size_t)ow * (size_t)oh;
	}
	if (ow != ov->ow || oh != ov->oh)
		changed = 1;
	ov->ow = ow;
	ov->oh = oh;

	/* the picture, centred in what is not bar */
	ov->pic_w = w;
	ov->pic_h = h;
	ov->pic_x = (ow - w) / 2;
	ov->pic_y = (oh - barh - h) / 2;
	ov->pic = pic;
	ov->pic_stride = stride;

	/* LVGL's layer, at the frame's size, brought up to date */
	if (ow != ov->lw || oh != ov->lh)
		ov_layer_size(ov, ow, oh);
	if (!ov->layer)
		return changed;
	ov_update_bar(ov);
	ov_hidden(ov->badge, !ov->paused);
	ov_place(ov);
	if (ov->open)
		ov_row_values(ov);
	lv_timer_handler();
	ov_do(ov);
	lv_refr_now(ov->disp);

	/* the border, the picture, LVGL's layer over both */
	smol2d_px_fill((uint8_t *)ov->out, (unsigned int)ow, (unsigned int)oh,
		       (unsigned int)ow * 4, 4, 0, 0, (unsigned int)ow, (unsigned int)oh,
		       ov->pad_rgb);
	{
		/* cut to the frame when the frame is fixed and smaller */
		int sx = ov->pic_x < 0 ? -ov->pic_x : 0, sy = ov->pic_y < 0 ? -ov->pic_y : 0;
		int dx = ov->pic_x + sx, dy = ov->pic_y + sy;
		int cw = w - sx, ch = h - sy;

		if (cw > ow - dx)
			cw = ow - dx;
		if (ch > oh - barh - dy)
			ch = oh - barh - dy;
		if (cw > 0 && ch > 0)
			smol2d_px_copy(ov->out + (size_t)dy * (size_t)ow + dx, (unsigned int)ow * 4,
				       (const uint8_t *)(pic + (size_t)sy * (size_t)stride + sx),
				       (unsigned int)stride * 4, (unsigned int)cw, (unsigned int)ch, 4);
	}
	smol2d_px_over((uint8_t *)ov->out, (unsigned int)ow, (unsigned int)oh,
		       (unsigned int)ow * 4, (const uint8_t *)ov->layer, (unsigned int)ow,
		       (unsigned int)oh, (unsigned int)ow * 4, 0, 0, 1);
	return changed;
}

int smolov_recompose(struct smolov *ov)
{
	if (!ov->pic)
		return 0;
	return smolov_compose(ov, ov->pic, ov->pic_w, ov->pic_h, ov->pic_stride);
}

const uint32_t *smolov_output(const struct smolov *ov, int *w, int *h)
{
	*w = ov->ow;
	*h = ov->oh;
	return ov->out;
}

void smolov_picture_rect(const struct smolov *ov, int *x, int *y, int *w, int *h)
{
	*x = ov->pic_x;
	*y = ov->pic_y;
	*w = ov->pic_w;
	*h = ov->pic_h;
}

void smolov_fix_size(struct smolov *ov, int w, int h)
{
	ov->fixw = w;
	ov->fixh = h;
}

/* ---- sound ---------------------------------------------------------------------- */

void smolov_audio(struct smolov *ov, int16_t *lr, size_t frames)
{
	float v = ov->vol / 100.0f;
	/* a square law, which is roughly what a volume knob sounds like */
	float target = ov->mute ? 0.0f : v * v;
	float g = ov->gain;

	if (g == target && g == 1.0f)
		return;
	for (size_t i = 0; i < frames; i++) {
		/* a ramp, about 10 ms end to end, so a change never clicks */
		if (g < target)
			g = g + 0.002f > target ? target : g + 0.002f;
		else if (g > target)
			g = g - 0.002f < target ? target : g - 0.002f;
		for (int c = 0; c < 2; c++) {
			float s = lr[2 * i + c] * g;

			lr[2 * i + c] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
		}
	}
	ov->gain = g;
}

/* ---- the control file ------------------------------------------------------------- */

int smolov_ctl(struct smolov *ov, const char *cmd)
{
	char a[32], b[1024];
	int n = sscanf(cmd, "%31s %1023[^\n]", a, b);

	if (n < 1)
		return 0;
	if (n == 1)
		b[0] = 0;
	if (!strcmp(a, "volume") && n == 2) {
		ov_volume(ov, atoi(b), ov->mute);
	} else if (!strcmp(a, "mute")) {
		ov_volume(ov, ov->vol, n == 1 || !strcmp(b, "on"));
	} else if (!strcmp(a, "menu")) {
		ov_menu(ov, n == 1 || !strcmp(b, "on"));
	} else if (!strcmp(a, "bar") && n == 2) {
		ov->bar = !strcmp(b, "on");
	} else if (!strcmp(a, "pad") && n == 2) {
		smolov_set_pad(ov, atoi(b), ov->pad_rgb);
	} else if (!strcmp(a, "shot")) {
		ov_shot(ov, n == 2 ? b : NULL, 0);
	} else if (!strcmp(a, "dump") && n == 2) {
		/* the whole frame as the viewer has it, menu and all */
		ov_shot(ov, b, 1);
	} else if (!strcmp(a, "toast") && n == 2) {
		smolov_toast(ov, "%s", b);
	} else if (!strcmp(a, "key") && n == 2) {
		/* "key 0xffc9 ...": as if the viewer pressed and let go of
		   each, for scripted tests of the menu */
		char *p = b, *e;

		for (;;) {
			uint32_t ks = (uint32_t)strtoul(p, &e, 0);

			if (e == p)
				break;
			smolov_key(ov, ks, smol2d_keysym_code(ks), 1);
			smolov_key(ov, ks, smol2d_keysym_code(ks), 0);
			p = e;
		}
	} else if (!strcmp(a, "click") && n == 2) {
		/* "click X Y": a left click at X, Y in the frame */
		int x, y;

		if (sscanf(b, "%d %d", &x, &y) == 2) {
			smolov_pointer(ov, 0, x, y, 0, 0);
			smolov_pointer(ov, 0, x, y, 1, 0);
			smolov_pointer(ov, 0, x, y, 0, 0);
		}
	} else {
		return 0;
	}
	return 1;
}
