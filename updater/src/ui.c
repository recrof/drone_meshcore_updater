/*
 * The on-device UI: a 128x64 monochrome display and a five-way joystick.
 *
 * Three jobs, and only three, because they are the ones that let a GDFU run
 * happen with no phone at all:
 *
 *   TARGETS   the GDFU survey — board, target ID, signal
 *   FILES     the .zip files in /lfs1, the ones that look meant for the
 *             chosen board first
 *   RUN       progress while a run is live, then its result
 *
 * plus CONFIRM between FILES and RUN, because a joystick in a pocket is a
 * button that gets pressed, and START erases the target's application.
 *
 * **Nothing here is a second implementation of anything.** Targets come from
 * survey_get() — the rows the browser's scanner shows, ID already a pin —
 * a run is dfu_runner_start() with that pin, and progress is the dfu_status
 * snapshot the status characteristic carries. So a run started here looks
 * exactly like one started from the browser, to the browser, and the reverse:
 * a run the browser (or auto_flash) starts takes over the display too.
 *
 * Text only, 6x8 (ui_font.c): 21 columns by 8 rows. Logs are not shown —
 * 21 columns is too narrow for them to be read — but a failure names its
 * result, which is the line an operator acts on.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/display/cfb.h>
#include <zephyr/fs/fs.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <strings.h>
#include <stdio.h>
#include <string.h>

#include "battery.h"
#include "config.h"
#include "dfu_runner.h"
#include "dfu_status.h"
#include "gdfu.h"
#include "survey.h"

LOG_MODULE_REGISTER(ui, LOG_LEVEL_INF);

#define COLS        21
#define ROWS        8
#define ROW_H       8
#define LIST_ROWS   6           /* rows 1..6; 0 is the title, 7 the footer */
#define MAX_TARGETS 16
#define MAX_FILES   24
#define NAME_MAX_UI 48
#define BUNDLE_DIR  "/lfs1"

/* How often the screen is redrawn. Fast while a run is live so the bar
 * moves; the target list changes once a beacon interval (5 s) at most. */
#define TICK_RUN_MS  250
#define TICK_IDLE_MS 1000
/* Two presses of Left within this window stop a run: one is a slip. */
#define STOP_ARM_MS  3000

enum screen { S_TARGETS, S_FILES, S_CONFIRM, S_RUN };

struct file_row {
	char     name[NAME_MAX_UI];
	uint32_t size;
	bool     match;            /* the name looks meant for the target */
};

static const struct device *const disp = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

K_MSGQ_DEFINE(s_keys, sizeof(uint16_t), 8, 2);

static enum screen s_screen;
static struct survey_row s_targets[MAX_TARGETS];
static size_t s_ntargets;
static struct file_row s_files[MAX_FILES];
static size_t s_nfiles;
static int s_sel;             /* cursor in the current list */
static int s_top;             /* first visible row of the list */
static struct survey_row s_target;   /* the one chosen on TARGETS */
static struct file_row s_file;       /* the one chosen on FILES */
static char s_note[COLS + 1];        /* one-shot message for the footer */
static int64_t s_note_until;
static int64_t s_stop_armed_until;
static bool s_blanked;
static int64_t s_last_key;
static bool s_survey_fresh = true;   /* next survey_start() resets the table */
/* For a rate that excludes START's erase: the first progress seen. */
static uint32_t s_rate_sent0;
static int64_t s_rate_t0;

static void on_input(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type != INPUT_EV_KEY || evt->value == 0) {
		return;   /* presses only; a release is not an action */
	}
	uint16_t code = evt->code;

	(void)k_msgq_put(&s_keys, &code, K_NO_WAIT);
}
INPUT_CALLBACK_DEFINE(NULL, on_input, NULL);

/* ---- Drawing ----------------------------------------------------------- */

static void text(int row, const char *s)
{
	char line[COLS + 1];

	snprintf(line, sizeof(line), "%s", s);
	cfb_print(disp, line, 0, row * ROW_H);
}

static void textf(int row, const char *fmt, ...)
{
	char line[COLS + 1];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	cfb_print(disp, line, 0, row * ROW_H);
}

static void invert_row(int row)
{
	cfb_invert_area(disp, 0, row * ROW_H, COLS * 6, ROW_H);
}

static void note(const char *msg)
{
	snprintf(s_note, sizeof(s_note), "%s", msg);
	s_note_until = k_uptime_get() + 2500;
}

/* The footer: a pending note if there is one, otherwise `hint`. */
static void footer(const char *hint)
{
	text(ROWS - 1, k_uptime_get() < s_note_until ? s_note : hint);
}

/* ---- Names ------------------------------------------------------------- */

/* A board name that fits beside an 8-digit ID. Keyed on the board ID from
 * the beacon, which is the contract's own numbering (gdfu_frame.c); a board
 * newer than this table falls back to its name, cut. */
static const char *board_short(const struct survey_row *r)
{
	static const char *const tbl[] = {
		NULL, "T114", "ProMicro", "SolarP1", "RAK3401", "RAK4631",
		"XIAO", "XIAO Sense",
	};

	if (r->channel < ARRAY_SIZE(tbl) && tbl[r->channel]) {
		return tbl[r->channel];
	}
	return r->name;
}

/* Lower-case alphanumerics only: "RAK_3401_repeater" -> "rak3401repeater". */
static void squash(const char *in, char *out, size_t cap)
{
	size_t n = 0;

	for (; *in && n + 1 < cap; in++) {
		if (isalnum((unsigned char)*in)) {
			out[n++] = (char)tolower((unsigned char)*in);
		}
	}
	out[n] = '\0';
}

/* Does `file` look meant for the target? A hint for the eye and the sort
 * order, never a gate: MeshCore's file names are a convention, not a
 * contract, and the target's bootloader checks the package anyway. */
static bool file_matches(const char *file, const struct survey_row *t)
{
	char f[NAME_MAX_UI], b[24];

	squash(file, f, sizeof(f));
	squash(board_short(t), b, sizeof(b));
	return b[0] && strstr(f, b) != NULL;
}

static const char *state_str(uint8_t st)
{
	switch (st) {
	case DFU_STATUS_IDLE:          return "Idle";
	case DFU_STATUS_SCANNING:      return "Searching";
	case DFU_STATUS_CONNECTING:    return "Connecting";
	case DFU_STATUS_STARTING:      return "Starting";
	case DFU_STATUS_ENABLING:      return "Entering bootldr";
	case DFU_STATUS_UPLOADING:     return "Sending";
	case DFU_STATUS_VALIDATING:    return "Validating";
	case DFU_STATUS_DISCONNECTING: return "Activating";
	case DFU_STATUS_COOLDOWN:      return "Retry wait";
	case DFU_STATUS_DONE:          return "DONE";
	case DFU_STATUS_FAILED:        return "FAILED";
	case DFU_STATUS_VERIFYING:     return "Verifying";
	case DFU_STATUS_AWAITING_PIN:  return "PIN wanted";
	default:                       return "?";
	}
}

static const char *result_str(uint8_t r)
{
	switch (r) {
	case DFU_STATUS_RESULT_OK:                 return "Target is booting";
	case DFU_STATUS_RESULT_NO_TARGET:          return "Target not found";
	case DFU_STATUS_RESULT_SCAN_ERROR:         return "Radio error";
	case DFU_STATUS_RESULT_BAD_BUNDLE:         return "Bad firmware file";
	case DFU_STATUS_RESULT_CONNECT_FAILED:     return "Connect failed";
	case DFU_STATUS_RESULT_SERVICE_MISSING:
	case DFU_STATUS_RESULT_CHAR_MISSING:       return "Not a DFU target";
	case DFU_STATUS_RESULT_DISCONNECTED:       return "Link lost";
	case DFU_STATUS_RESULT_TIMEOUT:            return "Target stopped answ.";
	case DFU_STATUS_RESULT_REMOTE_ERROR:       return "Target refused";
	case DFU_STATUS_RESULT_FS_ERROR:           return "File read error";
	case DFU_STATUS_RESULT_RETRIES_EXHAUSTED:  return "Retries exhausted";
	case DFU_STATUS_RESULT_TARGET_REJECTED:    return "Image CRC rejected";
	case DFU_STATUS_RESULT_AUTH_REQUIRED:      return "Target wants a PIN";
	case DFU_STATUS_RESULT_AUTH_FAILED:        return "PIN rejected";
	case DFU_STATUS_RESULT_UNREACHABLE_TARGET: return "Wrong kind of target";
	case DFU_STATUS_RESULT_NO_APP_RULE:        return "No app rule";
	default:                                   return "";
	}
}

/* ---- Lists ------------------------------------------------------------- */

static void list_clamp(size_t n)
{
	if (n == 0) {
		s_sel = s_top = 0;
		return;
	}
	s_sel = CLAMP(s_sel, 0, (int)n - 1);
	if (s_sel < s_top) {
		s_top = s_sel;
	} else if (s_sel >= s_top + LIST_ROWS) {
		s_top = s_sel - LIST_ROWS + 1;
	}
}

static void poll_targets(void)
{
	enum survey_kind k = survey_active();

	/* Someone else's survey — the browser on the Bluetooth tab — is left
	 * alone: one kind replaces the other (survey.h), and taking the radio
	 * back once a second would make that tab useless while the display is
	 * on. Polling resumes when it ends. */
	if (k != SURVEY_NONE && k != SURVEY_GDFU) {
		s_ntargets = 0;
		return;
	}
	/* Polling *is* the keep-alive: the survey stops itself when nobody
	 * has asked for a while, which is what a blanked display wants. */
	int rc = survey_start(SURVEY_GDFU, s_survey_fresh);

	if (rc) {
		s_ntargets = 0;
		return;
	}
	s_survey_fresh = false;

	size_t total = 0;

	s_ntargets = survey_get(s_targets, MAX_TARGETS, 0, &total);
}

static int file_cmp(const void *a, const void *b)
{
	const struct file_row *x = a, *y = b;

	if (x->match != y->match) {
		return x->match ? -1 : 1;
	}
	return strcmp(x->name, y->name);
}

static void load_files(void)
{
	struct fs_dir_t dir;
	struct fs_dirent ent;

	s_nfiles = 0;
	fs_dir_t_init(&dir);
	if (fs_opendir(&dir, BUNDLE_DIR) != 0) {
		return;
	}
	while (s_nfiles < MAX_FILES && fs_readdir(&dir, &ent) == 0 && ent.name[0]) {
		size_t len = strlen(ent.name);

		/* GDFU carries the legacy nrfutil package and nothing else. */
		if (ent.type != FS_DIR_ENTRY_FILE || len < 5 ||
		    strcasecmp(&ent.name[len - 4], ".zip") != 0 ||
		    len >= NAME_MAX_UI) {
			continue;
		}
		struct file_row *f = &s_files[s_nfiles++];

		memcpy(f->name, ent.name, len + 1);
		f->size = ent.size;
		f->match = file_matches(f->name, &s_target);
	}
	fs_closedir(&dir);
	qsort(s_files, s_nfiles, sizeof(s_files[0]), file_cmp);
}

/* ---- Screens ----------------------------------------------------------- */

static void draw_targets(void)
{
	const struct app_config *cfg = app_config_current();
	struct battery_status bat;
	char bat_s[8] = "";

	if (battery_last(&bat)) {
		snprintf(bat_s, sizeof(bat_s), "%u%%", bat.percent);
	}
	textf(0, "GDFU %3uMHz%10s",
	      (unsigned)(gdfu_profile_hz(cfg->gdfu_profile) / 1000000u), bat_s);

	if (s_ntargets == 0) {
		enum survey_kind k = survey_active();

		if (k != SURVEY_NONE && k != SURVEY_GDFU) {
			text(2, "Radio busy: the");
			text(3, "browser is scanning");
		} else {
			text(2, "Listening for GDFU");
			text(3, "beacons...");
			text(5, "Target: 'start ota'");
		}
		footer("");
		return;
	}
	list_clamp(s_ntargets);
	for (int i = 0; i < LIST_ROWS && s_top + i < (int)s_ntargets; i++) {
		const struct survey_row *r = &s_targets[s_top + i];

		/* "gdfu:7BEB7A0C" -> the 8 digits */
		textf(1 + i, "%-11.11s %s", board_short(r), r->id + 5);
		if (s_top + i == s_sel) {
			invert_row(1 + i);
		}
	}
	const struct survey_row *r = &s_targets[s_sel];
	char hint[32];   /* text() cuts it to the panel */

	snprintf(hint, sizeof(hint), "%d dBm  x%u  >file", r->rssi, r->count);
	footer(hint);
}

static void draw_files(void)
{
	textf(0, "File for %s", board_short(&s_target));
	if (s_nfiles == 0) {
		text(2, "No .zip in /lfs1.");
		text(3, "Upload one from the");
		text(4, "browser first.");
		footer("<back");
		return;
	}
	list_clamp(s_nfiles);
	for (int i = 0; i < LIST_ROWS && s_top + i < (int)s_nfiles; i++) {
		const struct file_row *f = &s_files[s_top + i];

		textf(1 + i, "%c%s", f->match ? '*' : ' ', f->name);
		if (s_top + i == s_sel) {
			invert_row(1 + i);
		}
	}
	char hint[32];   /* text() cuts it to the panel */

	snprintf(hint, sizeof(hint), "%u KB  <back  >ok",
		 (unsigned)(s_files[s_sel].size / 1024u));
	footer(hint);
}

static void draw_confirm(void)
{
	size_t len = strlen(s_file.name);

	text(0, "Flash this file:");
	/* The whole name, wrapped: on this screen it is the thing being
	 * checked, and the list cut it to 20 columns. */
	for (int i = 0; i < 3 && (size_t)i * COLS < len; i++) {
		textf(1 + i, "%.*s", COLS, s_file.name + i * COLS);
	}
	textf(4, "to %s %s", board_short(&s_target), s_target.id + 5);
	text(6, "Press: START");
	footer("<cancel");
}

static void draw_run(const struct dfu_status_view *v)
{
	bool done = !v->running &&
		    (v->state == DFU_STATUS_DONE || v->state == DFU_STATUS_FAILED);

	if (v->retries > 1 && v->attempt > 0 && !done) {
		textf(0, "%-14s %u/%u", state_str(v->state), v->attempt, v->retries);
	} else {
		text(0, state_str(v->state));
	}
	/* "GDFU wiscore_rak3401 7BEB7A0C": the prefix says nothing here. */
	text(1, strncmp(v->name, "GDFU ", 5) == 0 ? v->name + 5 : v->name);
	text(2, v->file);

	if (done) {
		text(4, result_str(v->result));
		textf(5, "after %u:%02u", (unsigned)(v->elapsed_ms / 60000u),
		      (unsigned)(v->elapsed_ms / 1000u % 60u));
		footer("Press: back");
		return;
	}

	/* The bar: an outline across the panel, filled to the percentage. */
	const int x0 = 0, y0 = 4 * ROW_H, w = COLS * 6, h = ROW_H - 1;
	struct cfb_position a = { x0, y0 }, b = { x0 + w - 1, y0 + h - 1 };

	cfb_draw_rect(disp, &a, &b);
	if (v->percent > 0) {
		cfb_invert_area(disp, x0 + 1, y0 + 1,
				(uint16_t)((w - 2) * MIN(v->percent, 100u) / 100u),
				(uint16_t)(h - 2));
	}

	if (v->total > 0) {
		textf(5, "%3u%%  %u/%u KB", v->percent, (unsigned)(v->sent / 1024u),
		      (unsigned)(v->total / 1024u));
	}
	/* Rate over the transfer only: elapsed_ms includes the search and
	 * START's erase, which would make every run look slow. */
	if (v->state == DFU_STATUS_UPLOADING && v->sent > 0) {
		int64_t now = k_uptime_get();

		if (s_rate_t0 == 0 || v->sent < s_rate_sent0) {
			s_rate_t0 = now;
			s_rate_sent0 = v->sent;
		}
		int64_t ms = now - s_rate_t0;

		if (ms > 1000) {
			uint32_t bps = (uint32_t)((v->sent - s_rate_sent0) * 1000u / ms);

			textf(6, "%u.%u KB/s  %u:%02u", bps / 1024u, bps % 1024u * 10u / 1024u,
			      (unsigned)(v->elapsed_ms / 60000u),
			      (unsigned)(v->elapsed_ms / 1000u % 60u));
		}
	}
	footer(k_uptime_get() < s_stop_armed_until ? "<again: STOP" : "<<: stop");
}

/* ---- Keys -------------------------------------------------------------- */

static void enter_screen(enum screen s)
{
	s_screen = s;
	s_sel = s_top = 0;
}

static void start_run(void)
{
	char path[sizeof(BUNDLE_DIR) + NAME_MAX_UI];

	snprintf(path, sizeof(path), BUNDLE_DIR "/%s", s_file.name);
	int rc = dfu_runner_start(path, s_target.id, NULL);

	if (rc) {
		LOG_WRN("start %s -> %s: rc=%d", path, s_target.id, rc);
		note(rc == -EBUSY ? "Busy - try again" : "Could not start");
		return;
	}
	LOG_INF("started from the display: %s -> %s", s_file.name, s_target.id);
	s_rate_t0 = 0;
	enter_screen(S_RUN);
}

static void on_key(uint16_t code, const struct dfu_status_view *v)
{
	int n = s_screen == S_TARGETS ? (int)s_ntargets
	      : s_screen == S_FILES   ? (int)s_nfiles : 0;

	switch (code) {
	case INPUT_KEY_UP:
		s_sel = MAX(s_sel - 1, 0);
		return;
	case INPUT_KEY_DOWN:
		s_sel = MIN(s_sel + 1, MAX(n - 1, 0));
		return;
	default:
		break;
	}

	bool fwd = code == INPUT_KEY_RIGHT || code == INPUT_KEY_ENTER;
	bool back = code == INPUT_KEY_LEFT;

	switch (s_screen) {
	case S_TARGETS:
		if (fwd && s_ntargets > 0) {
			s_target = s_targets[s_sel];
			enter_screen(S_FILES);
			load_files();
		}
		break;
	case S_FILES:
		if (back) {
			enter_screen(S_TARGETS);
		} else if (fwd && s_nfiles > 0) {
			s_file = s_files[s_sel];
			enter_screen(S_CONFIRM);
		}
		break;
	case S_CONFIRM:
		/* Enter only — Right is how you got here, and a run should
		 * take a deliberate press, not a joystick held over. */
		if (code == INPUT_KEY_ENTER) {
			start_run();
		} else if (back) {
			enter_screen(S_FILES);
			load_files();
		}
		break;
	case S_RUN:
		if (v->running || dfu_runner_busy()) {
			if (!back) {
				break;
			}
			if (k_uptime_get() < s_stop_armed_until) {
				dfu_runner_stop();
				s_stop_armed_until = 0;
				note("Stopping...");
			} else {
				s_stop_armed_until = k_uptime_get() + STOP_ARM_MS;
			}
		} else if (fwd || back) {
			s_survey_fresh = true;
			enter_screen(S_TARGETS);
		}
		break;
	}
}

/* ---- The thread -------------------------------------------------------- */

static void set_blank(bool on)
{
	if (on != s_blanked) {
		s_blanked = on;
		if (on) {
			display_blanking_on(disp);
		} else {
			display_blanking_off(disp);
		}
	}
}

static void ui_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	if (!device_is_ready(disp)) {
		LOG_ERR("display not ready — no on-device UI this boot");
		return;
	}
	display_blanking_on(disp);   /* hide the controller's stale RAM */
	if (cfb_framebuffer_init(disp)) {
		LOG_ERR("framebuffer init failed — no on-device UI this boot");
		return;
	}
	cfb_framebuffer_set_font(disp, 0);   /* the only one: ui_font.c */
	cfb_framebuffer_clear(disp, true);
	display_blanking_off(disp);
	s_last_key = k_uptime_get();
	LOG_INF("display UI up");

	bool was_busy = false;

	for (;;) {
		struct dfu_status_view v;
		uint16_t code;
		bool busy = dfu_runner_busy();
		int tick = (busy || s_screen == S_RUN) ? TICK_RUN_MS : TICK_IDLE_MS;
		bool key = k_msgq_get(&s_keys, &code, K_MSEC(tick)) == 0;

		busy = dfu_runner_busy();
		dfu_status_get(&v);

		/* A run starting or ending — from here, the browser or
		 * auto_flash — is worth waking up for and owns the screen. */
		if (busy != was_busy) {
			s_last_key = k_uptime_get();
			if (busy) {
				s_rate_t0 = 0;
				enter_screen(S_RUN);
			}
			was_busy = busy;
		}
		if (key) {
			s_last_key = k_uptime_get();
			if (s_blanked) {
				set_blank(false);   /* a wake is not an action */
			} else {
				on_key(code, &v);
			}
		}
		if (!busy && CONFIG_APP_UI_BLANK_S > 0 &&
		    k_uptime_get() - s_last_key > CONFIG_APP_UI_BLANK_S * 1000LL) {
			set_blank(true);
		}
		if (s_blanked) {
			continue;   /* and the survey, unpolled, stops itself */
		}

		if (s_screen == S_TARGETS) {
			poll_targets();
		}
		cfb_framebuffer_clear(disp, false);
		switch (s_screen) {
		case S_TARGETS: draw_targets(); break;
		case S_FILES:   draw_files();   break;
		case S_CONFIRM: draw_confirm(); break;
		case S_RUN:     draw_run(&v);   break;
		}
		cfb_framebuffer_finalize(disp);
	}
}

/* 4 KB: this thread reaches fs_opendir/fs_readdir, and a thread here that
 * can reach fs_* needs several KB beyond what its own code wants (CLAUDE.md,
 * "Four threads have overflowed"). Low priority: it only draws. */
K_THREAD_DEFINE(ui_tid, 4096, ui_thread, NULL, NULL, NULL,
		K_LOWEST_APPLICATION_THREAD_PRIO, 0, 1000);
