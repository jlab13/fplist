/* Application state and the single-threaded poll() main loop that glues
 * detection, the vehicle session, metadata loading and the UI together. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "detect.h"
#include "favs.h"
#include "meta.h"
#include "metafetch.h"
#include "paramfile.h"
#include "params.h"
#include "ui.h"
#include "util.h"
#include "vehicle.h"

typedef struct app_opts {
	bool forced;
	link_spec_t forced_spec;
	int baud;
	bool serial, udp, tcp;
	int udp_port, tcp_port;
	int target_sysid; /* -1: first vehicle seen */
	uint8_t gcs_sysid, gcs_compid;
	char meta_path[1024];
	char meta_lang[16]; /* "auto" (from locale), "" = none, or ll_CC */
	bool offline;
	bool no_ftp; /* never use MAVFTP for parameters */
	bool dump;	 /* headless: print parameters and exit */
	double dump_timeout;
	/* headless: download and write a parameter file (--save) */
	char save_path[1024];
	pf_format_t save_format; /* PF_AUTO: by the extension, then the firmware */
	/* headless: write these (--load FILE first, then --set) and report what
	 * the vehicle has; --dry-run: only report what would change */
	struct app_set {
		char name[17];
		double value;
		bool from_file;	   /* --load: other rules, see check_file_set() */
		int sysid, compid; /* from a QGC file, -1: not given */
		int idx;		   /* in ps, -1: no such parameter */
		enum { SET_WRITE, SET_UNCHANGED, SET_UNKNOWN, SET_SKIPPED, SET_INVALID } status;
		int pass;		 /* written in this pass (--reboot: 2 and on after reboots), 0: not */
		const char *res; /* --reboot: the result of the pass, set when it is over */
	} *sets;
	int nsets;
	bool dry_run;
	bool load;	 /* the sets include a file */
	bool reboot; /* reboot after the writes that need it, write what appears */
	bool reset;	 /* --reset: after --dump / --save, before --load / --set */
	reset_mode_t reset_mode;
} app_opts_t;

typedef enum { PHASE_DETECT, PHASE_VEHICLE } app_phase_t;

typedef struct app {
	app_opts_t opt;
	app_phase_t phase;
	detector_t det;
	vehicle_t veh;
	paramset_t ps;
	double connected_at;

	meta_db_t *meta;
	metafetch_t mf;
	bool meta_requested, meta_finished;
	char meta_status[256];

	favs_t favs;
	unsigned attached_gen;

	ui_t ui;
	bool tui;
	bool quit;
	int exit_code;
	bool sets_started;	  /* --set: the writes are queued */
	bool sets_incomplete; /* --load: the download was not complete, nothing written */
	int pass;			  /* --load / --set: 1, then one more after each --reboot */
	bool rebooting;		  /* --reboot: waiting for the vehicle and its parameters */
	double reboot_sent_at;
	int reboots;
	double started; /* --timeout counts from here */
	/* headless: --dump / --save, --reset, --load / --set in this order */
	enum { H_PRE, H_RESET, H_SETS } hstage;
	double reset_sent_at;
	double *pre_values; /* before the reset, NAN: no value */
	int pre_n;
	bool erase_wait_said;
	bool reset_reported;
	int reboot_rc; /* 4: --reboot did not reboot, or after it something is wrong */

	char msg[256];
	int msg_level;
	double msg_time;
} app_t;

int app_run(app_t *a);
void app_msg(app_t *a, int level, const char *fmt, ...) PRINTF_LIKE(3, 4);

/* Actions (used by the UI). */
bool app_set_pending(app_t *a, int idx, double v); /* false: equals vehicle value */
void app_clear_pending(app_t *a, int idx);
int app_clear_all_pending(app_t *a);
void app_write(app_t *a);
void app_refresh(app_t *a);
/* Reboot the flight controller. app_can_reboot() says why not (a message). */
bool app_can_reboot(app_t *a);
void app_reboot(app_t *a);
/* Reset the parameters to their defaults (the edits are dropped), then reboot. */
void app_reset(app_t *a, reset_mode_t mode);
void app_toggle_fav(app_t *a, int idx);
void app_save_file(app_t *a, const char *path);
void app_load_file(app_t *a, const char *path);
/* --load: the file's parameters go before the --set ones (a --set of the same
 * name wins, and the last of a name in the file). false: *err says why. */
bool app_opts_add_file(app_opts_t *o, const char *path, char *err, size_t errlen);
void app_default_filename(app_t *a, char *out, size_t n);
