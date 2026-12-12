#include "app.h"

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "i18n.h"
#include "paramfile.h"

#define META_WAIT_VERSION 3.0 /* wait this long for AUTOPILOT_VERSION */

static volatile sig_atomic_t g_stop;
static void on_signal(int sig) { g_stop = 1; }

void app_msg(app_t *a, int level, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(a->msg, sizeof a->msg, fmt, ap);
	va_end(ap);
	a->msg_level = level;
	a->msg_time	 = now_s();
	LOG("msg[%d]: %s", level, a->msg);
	if (!a->tui)
		fprintf(stderr, "%s\n", a->msg);
	ui_invalidate(a);
}

static void vehicle_msg(void *ctx, int level, const char *text) { app_msg(ctx, level, "%s", text); }

/* ------------------------------------------------------------------------ */
/* actions                                                                    */

static bool values_same(const param_t *p, double a, double b) {
	if (param_type_is_int(p->type))
		return llround(a) == llround(b);
	return (float)a == (float)b;
}

bool app_set_pending(app_t *a, int idx, double v) {
	param_t *p = &a->ps.v[idx];
	if (PW_BUSY(p->wstate)) {
		app_msg(a, MSG_WARN, _("%s is being written, try again in a moment"), p->name);
		return false;
	}
	a->ps.revision++;
	if (values_same(p, v, p->value)) {
		p->pending = false;
		p->wstate  = PW_NONE;
		return false;
	}
	p->pending		 = true;
	p->pending_value = v;
	p->wstate		 = PW_NONE;
	return true;
}

void app_clear_pending(app_t *a, int idx) {
	param_t *p = &a->ps.v[idx];
	if (PW_BUSY(p->wstate))
		return;
	p->pending = false;
	p->wstate  = PW_NONE;
	a->ps.revision++;
}

int app_clear_all_pending(app_t *a) {
	int n = 0;
	for (int i = 0; i < a->ps.n; i++) {
		if (a->ps.v[i].pending) {
			app_clear_pending(a, i);
			n += !a->ps.v[i].pending;
		}
	}
	return n;
}

void app_write(app_t *a) {
	if (a->phase != PHASE_VEHICLE)
		return;
	if (!a->veh.link_up) {
		app_msg(a, MSG_ERR, "%s", _("Not connected"));
		return;
	}
	if (vehicle_rebooting(&a->veh) || vehicle_resetting(&a->veh)) {
		app_msg(a, MSG_WARN, "%s", _("Wait for the flight controller to restart"));
		return;
	}
	double busy = vehicle_storage_busy(&a->veh, now_s());
	if (busy > 0) {
		app_msg(a, MSG_WARN, _("The flight controller is still rewriting its storage after the reset: wait %.0f s"), ceil(busy));
		return;
	}
	int n = vehicle_write_pending(&a->veh);
	if (n == 0)
		app_msg(a, MSG_INFO, "%s", _("Nothing to write - edit a value first (Enter)"));
	else
		app_msg(a, MSG_INFO, ngettext("Writing %d parameter...", "Writing %d parameters...", n), n);
}

void app_refresh(app_t *a) {
	if (a->phase != PHASE_VEHICLE)
		return;
	if (vehicle_writes_in_flight(&a->veh)) {
		app_msg(a, MSG_WARN, "%s", _("Wait for the write to finish"));
		return;
	}
	if (vehicle_rebooting(&a->veh) || vehicle_resetting(&a->veh)) {
		app_msg(a, MSG_WARN, "%s", _("Wait for the flight controller to restart"));
		return;
	}
	vehicle_request_params(&a->veh);
	app_msg(a, MSG_INFO, "%s", _("Refreshing parameters..."));
}

bool app_can_reboot(app_t *a) {
	vehicle_t *v = &a->veh;
	if (a->phase != PHASE_VEHICLE || !vehicle_alive(v, now_s())) {
		app_msg(a, MSG_ERR, "%s", _("Not connected"));
		return false;
	}
	if (vehicle_rebooting(v)) {
		app_msg(a, MSG_WARN, "%s", _("The flight controller is already rebooting"));
		return false;
	}
	/* the autopilot refuses it too; a reboot in the air would bring the vehicle down */
	if (vehicle_armed(v)) {
		app_msg(a, MSG_ERR, "%s", _("The vehicle is armed: disarm it before rebooting"));
		return false;
	}
	if (vehicle_writes_in_flight(v) || vehicle_resetting(v)) {
		app_msg(a, MSG_WARN, "%s", _("Wait for the write to finish"));
		return false;
	}
	return true;
}

void app_reset(app_t *a, reset_mode_t mode) {
	if (!app_can_reboot(a)) /* things may have changed while the question was open */
		return;
	app_clear_all_pending(a); /* edits of values that are about to go */
	vehicle_reset(&a->veh, mode);
}

void app_reboot(app_t *a) {
	if (!app_can_reboot(a)) /* things may have changed while the question was open */
		return;
	vehicle_reboot(&a->veh);
	app_msg(a, MSG_INFO, "%s", _("Rebooting the flight controller..."));
}

void app_toggle_fav(app_t *a, int idx) {
	param_t *p = &a->ps.v[idx];
	p->fav	   = favs_toggle(&a->favs, p->name);
	a->ps.generation++; /* resort: favourites go first */
	a->ps.revision++;
}

void app_default_filename(app_t *a, char *out, size_t n) {
	char ts[32];
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", &tm);
	bool veh	   = a->phase == PHASE_VEHICLE;
	const char *fw = veh ? vehicle_fw_name(&a->veh) : "vehicle";
	const char *ty = veh ? vehicle_type_name(a->veh.mav_type) : "";
	char name[128];
	/* the extension says the format: QGC for PX4, Mission Planner otherwise */
	snprintf(name, sizeof name, "%s-%s-%s.%s", fw, ty, ts, veh && a->veh.fw == VFW_PX4 ? "params" : "param");
	for (char *c = name; *c; c++)
		if (*c == ' ')
			*c = '_';
	snprintf(out, n, "%s", name);
}

/* --format, else the extension, else the firmware: QGroundControl for PX4,
 * Mission Planner for ArduPilot (and the rest). */
static pf_format_t save_format(app_t *a, const char *path, pf_format_t forced) {
	if (forced != PF_AUTO)
		return forced;
	pf_format_t f = pf_format_from_path(path);
	if (f != PF_AUTO)
		return f;
	return a->phase == PHASE_VEHICLE && a->veh.fw == VFW_PX4 ? PF_QGC : PF_MP;
}

/* Returns how many parameters were written, -1 on error (err). */
static int save_params(app_t *a, const char *path, pf_format_t fmt, char *err, size_t errlen) {
	bool veh	 = a->phase == PHASE_VEHICLE;
	char ver[64] = "?";
	if (veh)
		vehicle_version_string(&a->veh, ver, sizeof ver);
	time_t t = time(NULL);
	char ts[64], note[256], saved[128];
	strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&t));
	const char *fw = veh ? vehicle_fw_name(&a->veh) : "?";
	const char *ty = veh ? vehicle_type_name(a->veh.mav_type) : "?";
	snprintf(note, sizeof note, "%s, %s %s %s, saved by fpl", ts, fw, ty, ver);
	snprintf(saved, sizeof saved, "Saved by fpl %s, %s", FPL_VERSION, ts);
	pf_meta_t m = {
			.note	 = note,
			.sysid	 = veh ? a->veh.sysid : 1,
			.compid	 = veh ? a->veh.compid : 1,
			.stack	 = fw,
			.vehicle = ty,
			.version = ver,
			.saved	 = saved,
	};
	return paramfile_save(&a->ps, path, save_format(a, path, fmt), &m, err, errlen);
}

void app_save_file(app_t *a, const char *path_in) {
	char path[1024], err[512];
	/* "-" is stdin / stdout for --load / --save only: here it is a file */
	path_expand_home(strcmp(path_in, "-") == 0 ? "./-" : path_in, path, sizeof path);
	int n = save_params(a, path, PF_AUTO, err, sizeof err);
	if (n >= 0)
		app_msg(a, MSG_OK, ngettext("Saved %d parameter to %s", "Saved %d parameters to %s", n), n, path);
	else
		app_msg(a, MSG_ERR, _("Save failed: %s"), err);
}

/* ArduPilot calibrates the gyros at every boot unless INS_GYR_CAL is 0: the
 * offsets of a file (and the temperature they were taken at) would be
 * replaced by the next ones anyway. */
static bool gyro_offsets_at_boot(app_t *a, const char *name) {
	/* INS_GYR1_CALTEMP .. INS_GYR9_CALTEMP */
	bool caltemp = strlen(name) == 16 && strncmp(name, "INS_GYR", 7) == 0 && name[7] >= '1' && name[7] <= '9' &&
				   memcmp(name + 8, "_CALTEMP", 8) == 0;
	if (!caltemp && strncmp(name, "INS_GYROFFS_", 12) != 0 && strncmp(name, "INS_GYR2OFFS_", 13) != 0 &&
			strncmp(name, "INS_GYR3OFFS_", 13) != 0)
		return false;
	int cal = ps_find(&a->ps, "INS_GYR_CAL");
	return cal >= 0 && a->ps.v[cal].have_value && a->ps.v[cal].value != 0;
}

/* A parameter from a file, before it is compared with the vehicle's value:
 * SET_WRITE (it can be), SET_UNKNOWN (not on the vehicle), SET_SKIPPED
 * (counters and calibration, read-only, another component of a QGC file) or
 * SET_INVALID (a fraction or out of range for an integer). *idx: in ps, -1
 * when not on the vehicle. */
static int check_file_set(app_t *a, const char *name, int compid, double v, int *idx) {
	*idx = ps_find(&a->ps, name);
	if (*idx >= 0 && !a->ps.v[*idx].have_value)
		*idx = -1;
	if (paramfile_skipped_name(name) || (compid >= 0 && a->phase == PHASE_VEHICLE && compid != a->veh.compid))
		return SET_SKIPPED;
	if (*idx < 0)
		return SET_UNKNOWN;
	const param_t *p = &a->ps.v[*idx];
	if (p->meta && p->meta->readonly)
		return SET_SKIPPED;
	if (gyro_offsets_at_boot(a, name))
		return SET_SKIPPED;
	double lo, hi;
	param_type_limits(p->type, &lo, &hi);
	if (v < lo || v > hi || (param_type_is_int(p->type) && v != rint(v)))
		return SET_INVALID;
	return SET_WRITE;
}

void app_load_file(app_t *a, const char *path_in) {
	char path[1024], err[512];
	/* "-" is stdin / stdout for --load / --save only: here it is a file */
	path_expand_home(strcmp(path_in, "-") == 0 ? "./-" : path_in, path, sizeof path);
	int n, bad;
	pf_entry_t *e = paramfile_load(path, &n, &bad, err, sizeof err);
	if (!e) {
		app_msg(a, MSG_ERR, _("Load failed: %s"), err);
		return;
	}
	int changed = 0, same = 0, unknown = 0, skipped = 0, invalid = 0;
	for (int i = 0; i < n; i++) {
		int idx;
		switch (check_file_set(a, e[i].name, e[i].compid, e[i].value, &idx)) {
		case SET_UNKNOWN:
			unknown++;
			break;
		case SET_SKIPPED:
			skipped++;
			break;
		case SET_INVALID:
			invalid++;
			break;
		default:
			if (app_set_pending(a, idx, e[i].value))
				changed++;
			else
				same++;
		}
	}
	free(e);
	char more[128] = "";
	size_t l	   = 0;
	if (skipped)
		l = sappendf(more, sizeof more, l, _(", %d skipped"), skipped);
	if (invalid)
		l = sappendf(more, sizeof more, l, _(", %d invalid"), invalid);
	app_msg(a,
			invalid	  ? MSG_WARN
			: changed ? MSG_OK
					  : MSG_INFO,
			_("Loaded %s: %d changed, %d same, %d not on vehicle%s%s"), path, changed, same, unknown, more,
			changed ? _(" - press w to write") : "");
}

bool app_opts_add_file(app_opts_t *o, const char *path, char *err, size_t errlen) {
	int n, bad;
	pf_entry_t *e = paramfile_load(path, &n, &bad, err, errlen);
	if (!e)
		return false;
	struct app_set *v = xmalloc((size_t)(n + o->nsets) * sizeof *v);
	int k			  = 0;
	for (int i = 0; i < n; i++) {
		bool later = false; /* the last of a name wins, and a --set over all */
		for (int j = i + 1; j < n && !later; j++)
			later = strcmp(e[i].name, e[j].name) == 0;
		for (int j = 0; j < o->nsets && !later; j++)
			later = strcmp(e[i].name, o->sets[j].name) == 0;
		if (later)
			continue;
		struct app_set *s = &v[k++];
		memset(s, 0, sizeof *s);
		xstrlcpy(s->name, e[i].name, sizeof s->name);
		s->value	 = e[i].value;
		s->from_file = true;
		s->sysid	 = e[i].sysid;
		s->compid	 = e[i].compid;
	}
	if (o->nsets)
		memcpy(v + k, o->sets, (size_t)o->nsets * sizeof *v);
	free(o->sets);
	free(e);
	o->sets	 = v;
	o->nsets = k + o->nsets;
	o->load	 = true;
	if (bad)
		fprintf(stderr, ngettext("fpl: %s: %d line is not a parameter\n", "fpl: %s: %d lines are not parameters\n", bad), path, bad);
	return true;
}

/* ------------------------------------------------------------------------ */
/* connection lifecycle                                                       */

static void start_vehicle(app_t *a) {
	link_t l;
	mavlink_message_t hb;
	if (!detector_take(&a->det, &l, &hb))
		return;
	ps_clear(&a->ps);
	vehicle_init(&a->veh, &l, &hb, a->opt.gcs_sysid, a->opt.gcs_compid, &a->ps, vehicle_msg, a);
	a->veh.ftp_disabled = a->opt.no_ftp;
	a->phase			= PHASE_VEHICLE;
	a->connected_at		= now_s();
	app_msg(a, MSG_OK, _("Connected to %s %s (sysid %u) via %s"), vehicle_fw_name(&a->veh), _(vehicle_type_name(a->veh.mav_type)),
			a->veh.sysid, a->veh.link.name);
	vehicle_start(&a->veh);
}

static void maybe_start_meta(app_t *a, double now) {
	if (a->meta_requested || a->phase != PHASE_VEHICLE)
		return;
	vehicle_t *v = &a->veh;
	if (!a->opt.meta_path[0] && !v->have_version && now - a->connected_at < META_WAIT_VERSION)
		return;
	metafetch_req_t r = {0};
	r.offline		  = a->opt.offline;
	if (strcmp(a->opt.meta_lang, "auto") == 0)
		i18n_meta_lang(r.lang, sizeof r.lang);
	else
		snprintf(r.lang, sizeof r.lang, "%s", a->opt.meta_lang);
	snprintf(r.override_path, sizeof r.override_path, "%s", a->opt.meta_path);
	r.ardupilot = v->fw != VFW_PX4;
	if (r.ardupilot) {
		vehicle_apm_catalog(v, r.apm_master, sizeof r.apm_master, r.apm_versioned, sizeof r.apm_versioned);
		uint32_t sw = v->flight_sw_version;
		if (v->have_version && sw && (sw & 0xff) == FIRMWARE_VERSION_TYPE_OFFICIAL)
			snprintf(r.version, sizeof r.version, "%u.%u.%u", (sw >> 24) & 0xff, (sw >> 16) & 0xff, (sw >> 8) & 0xff);
	}
	a->meta_requested = true;
	snprintf(a->meta_status, sizeof a->meta_status, "%s", _("loading metadata..."));
	metafetch_start(&a->mf, &r);
	ui_invalidate(a);
}

static void poll_meta(app_t *a) {
	meta_db_t *db;
	char msg[512];
	if (!metafetch_poll(&a->mf, &db, msg, sizeof msg))
		return;
	a->meta_finished = true;
	if (db) {
		meta_db_free(a->meta);
		a->meta = db;
		snprintf(a->meta_status, sizeof a->meta_status, "%s", db->source);
		ps_attach_meta(&a->ps, a->meta);
		ps_assign_groups(&a->ps, a->veh.fw != VFW_PX4);
		a->attached_gen = a->ps.generation;
		app_msg(a, MSG_INFO, "%s", msg);
	} else {
		snprintf(a->meta_status, sizeof a->meta_status, "%s", _("no metadata"));
		app_msg(a, MSG_WARN, "%s", msg);
	}
}

/* ------------------------------------------------------------------------ */
/* headless dump                                                              */

static int cmp_name(const void *x, const void *y, void *ctx) {
	const paramset_t *ps = ctx;
	return strcmp(ps->v[*(const int *)x].name, ps->v[*(const int *)y].name);
}

static void dump_params(app_t *a) {
	int *idx = xmalloc((size_t)MAX(a->ps.n, 1) * sizeof *idx);
	for (int i = 0; i < a->ps.n; i++)
		idx[i] = i;
	sort_r(idx, (size_t)a->ps.n, sizeof *idx, cmp_name, &a->ps);
	printf("Command\tValue\tUnits\tOptions\tDesc\tFav\n");
	for (int k = 0; k < a->ps.n; k++) {
		const param_t *p = &a->ps.v[idx[k]];
		char val[48];
		param_format(p, p->value, val, sizeof val);
		const param_meta_t *m = p->meta;
		printf("%s\t%s\t%s\t%s\t%s\t%s\n", p->name, val, m && m->units ? m->units : "", m && m->options ? m->options : "",
				m && m->desc ? m->desc : "", p->fav ? "1" : "0");
	}
	free(idx);
	fflush(stdout);
}

static bool dump_finished(app_t *a, double now) {
	if (a->phase != PHASE_VEHICLE)
		return false;
	if (a->veh.pdl != PDL_DONE && a->veh.pdl != PDL_FAILED)
		return false;
	return a->meta_finished;
}

/* ------------------------------------------------------------------------ */
/* headless write (--set)                                                     */

/* Compares the sets with the vehicle and queues those that change. Pass 1:
 * all; later passes (after a --reboot): the parameters of the file the
 * vehicle did not have before. Returns how many are queued. */
static int sets_queue(app_t *a) {
	bool first = a->pass == 1;
	int n = 0, other = -1;
	for (int k = 0; k < a->opt.nsets; k++) {
		struct app_set *s = &a->opt.sets[k];
		if (!first && !(s->from_file && s->status == SET_UNKNOWN))
			continue;
		if (s->from_file) {
			if (s->sysid >= 0 && s->sysid != a->veh.sysid)
				other = s->sysid;
			s->status = check_file_set(a, s->name, s->compid, s->value, &s->idx);
		} else {
			s->idx	  = ps_find(&a->ps, s->name);
			s->status = s->idx >= 0 && a->ps.v[s->idx].have_value ? SET_WRITE : SET_UNKNOWN;
			if (s->status == SET_WRITE) { /* --set: a float out of range would be inf */
				double lo, hi;
				param_type_limits(a->ps.v[s->idx].type, &lo, &hi);
				if (s->value < lo || s->value > hi)
					s->status = SET_INVALID;
			}
		}
		if (s->status == SET_UNKNOWN) {
			s->idx = -1;
			if (!s->from_file)
				fprintf(stderr, _("fpl: the vehicle has no parameter %s\n"), s->name);
			continue;
		}
		if (s->status != SET_WRITE)
			continue;
		if (!app_set_pending(a, s->idx, s->value)) {
			s->status = SET_UNCHANGED;
		} else if (a->opt.dry_run) {
			app_clear_pending(a, s->idx);
		} else {
			s->pass = a->pass;
			n++;
		}
	}
	if (first && other >= 0)
		fprintf(stderr, _("fpl: the file is for system id %d, the vehicle is system id %u\n"), other, a->veh.sysid);
	if (n && vehicle_write_pending(&a->veh))
		app_msg(a, MSG_INFO, ngettext("Writing %d parameter...", "Writing %d parameters...", n), n);
	return n;
}

static void sets_start(app_t *a) {
	a->sets_started = true;
	if (a->opt.load && a->veh.pdl != PDL_DONE) {
		/* a parameter that did not come would be "not on the vehicle": a file
		 * is loaded into a complete set only */
		a->sets_incomplete = true;
		return;
	}
	a->pass = 1;
	sets_queue(a);
}

/* Every write has an outcome; one not confirmed waits while the vehicle is
 * silent: it is read back when the vehicle is heard again. */
static bool sets_finished(app_t *a, double now) {
	if (a->sets_incomplete)
		return true;
	bool alive = vehicle_alive(&a->veh, now);
	for (int k = 0; k < a->opt.nsets; k++) {
		const struct app_set *s = &a->opt.sets[k];
		if (s->status != SET_WRITE || a->opt.dry_run)
			continue;
		const param_t *p = &a->ps.v[s->idx];
		if (PW_BUSY(p->wstate) || (p->wstate == PW_UNCONFIRMED && !alive))
			return false;
	}
	return true;
}

/* the Result of a set the vehicle has */
static const char *set_result(app_t *a, const struct app_set *s) {
	if (s->res)
		return s->res;
	const param_t *p = &a->ps.v[s->idx];
	if (s->status == SET_SKIPPED)
		return "skipped";
	if (s->status == SET_INVALID)
		return "invalid";
	if (s->status == SET_UNCHANGED)
		return "unchanged";
	if (a->opt.dry_run)
		return "would-change";
	if (p->wstate == PW_FAILED)
		return "failed";
	if (p->wstate == PW_NONE && !p->pending)
		return p->wreadback ? "ok-readback" : "ok";
	if (p->wstate == PW_UNCONFIRMED || p->wstate == PW_SENT || p->wstate == PW_VERIFY)
		return "unconfirmed";
	return "not-sent"; /* queued (timeout) */
}

#define SETS_MAX_REBOOTS 3

/* The writes of a pass are finished. --reboot: when one of them takes effect
 * only after a reboot (or the metadata can't tell), reboot; the vehicle is
 * followed until it is back with its parameters downloaded again. Returns
 * true when there is nothing more to do. */
static bool sets_pass_done(app_t *a) {
	if (!a->opt.reboot || a->sets_incomplete)
		return true;
	bool need = false;
	for (int k = 0; k < a->opt.nsets; k++) {
		struct app_set *s = &a->opt.sets[k];
		if (s->pass != a->pass)
			continue;
		s->res			 = set_result(a, s); /* the reload must not change it */
		const param_t *p = &a->ps.v[s->idx];
		need |= strncmp(s->res, "ok", 2) == 0 && (!p->meta || p->meta->reboot_required);
	}
	if (!need)
		return true;
	if (a->reboots >= SETS_MAX_REBOOTS) {
		fprintf(stderr, _("fpl: not rebooting again after %d reboots\n"), a->reboots);
		a->reboot_rc = 4;
		return true;
	}
	if (vehicle_armed(&a->veh)) {
		fprintf(stderr, "%s\n", _("fpl: the vehicle is armed: not rebooting"));
		a->reboot_rc = 4;
		return true;
	}
	vehicle_reboot(&a->veh);
	a->started		  = now_s(); /* --timeout: again for each reboot */
	a->rebooting	  = true;
	a->reboot_sent_at = now_s();
	a->reboots++;
	return false;
}

/* --reboot: the vehicle is back with its parameters. The values written must
 * still be there; the parameters of the file that it has now (turned on by
 * the values written) are written in another pass. Returns true when there is
 * nothing more to do. */
static bool sets_reboot_tick(app_t *a) {
	vehicle_t *v = &a->veh;
	if (vehicle_rebooting(v))
		return false;
	if (v->pdl_started <= a->reboot_sent_at) { /* refused, or no answer: said already */
		a->rebooting = false;
		a->reboot_rc = 4;
		return true;
	}
	if (v->pdl != PDL_DONE && v->pdl != PDL_FAILED)
		return false;
	a->rebooting = false;
	if (v->pdl == PDL_FAILED) {
		fprintf(stderr, "%s\n", _("fpl: the parameters were not downloaded after the reboot"));
		a->reboot_rc = 4;
		return true;
	}
	for (int k = 0; k < a->opt.nsets; k++) {
		struct app_set *s = &a->opt.sets[k];
		/* written, or the vehicle had it already: it must still have it */
		bool had = (s->pass && s->res && strncmp(s->res, "ok", 2) == 0) || s->status == SET_UNCHANGED;
		if (had && !values_same(&a->ps.v[s->idx], s->value, a->ps.v[s->idx].value))
			s->res = "not-kept";
	}
	a->pass++;
	return sets_queue(a) == 0;
}

/* TSV: Command, the value asked for, the vehicle's value ("?" if not known),
 * and the outcome: ok, ok-readback, unchanged, failed, unconfirmed, not-sent,
 * unknown; from a file also skipped and invalid; --dry-run: would-change;
 * --reboot: not-kept (the vehicle has another value after the reboot).
 * Exit code: 0 all confirmed, 2 no such parameter (--set; not on the vehicle
 * is normal for a file), 4 otherwise. */
static int sets_report(app_t *a) {
	if (a->sets_incomplete) {
		fprintf(stderr, "%s\n", _("fpl: not all parameters were downloaded; nothing written"));
		return 2;
	}
	int rc = a->reboot_rc, unknown = 0;
	printf("Command\tValue\tVehicle\tResult\n");
	for (int k = 0; k < a->opt.nsets; k++) {
		const struct app_set *s = &a->opt.sets[k];
		if (s->idx < 0) {
			char want[48];
			fmt_number_exact(s->value, s->value == rint(s->value) && fabs(s->value) < 1e15, want, sizeof want);
			printf("%s\t%s\t?\t%s\n", s->name, want, s->status == SET_SKIPPED ? "skipped" : "unknown");
			if (s->status == SET_UNKNOWN) {
				unknown += s->from_file;
				if (!s->from_file)
					rc = MAX(rc, 2);
			}
			continue;
		}
		const param_t *p = &a->ps.v[s->idx];
		char want[48], have[48];
		param_format(p, s->value, want, sizeof want);
		param_format(p, p->value, have, sizeof have);
		const char *res = set_result(a, s); /* never NULL; GCC 13 can't tell */
		if (!res)
			res = "?";
		if (s->status == SET_INVALID) /* as written in the file */
			fmt_number_exact(s->value, false, want, sizeof want);
		bool known = strcmp(res, "unconfirmed") != 0; /* the table has the value from before */
		printf("%s\t%s\t%s\t%s\n", p->name, want, known ? have : "?", res);
		if (strcmp(res, "invalid") == 0 || strcmp(res, "failed") == 0 || strcmp(res, "unconfirmed") == 0 || strcmp(res, "not-sent") == 0 ||
				strcmp(res, "not-kept") == 0)
			rc = MAX(rc, 4);
	}
	fflush(stdout);
	if (unknown && !a->opt.dry_run && !a->opt.reboot)
		fprintf(stderr,
				ngettext("fpl: %d parameter from the file is not on the vehicle; if the file turns on hardware or features, "
						 "load it again with --reboot\n",
						"fpl: %d parameters from the file are not on the vehicle; if the file turns on hardware or features, "
						"load it again with --reboot\n",
						unknown),
				unknown);
	return rc;
}

/* --save: only a complete download is written, a backup with parameters
 * missing would restore them silently as they are. */
static int save_report(app_t *a) {
	char err[512];
	if (a->veh.pdl != PDL_DONE) {
		fprintf(stderr, _("fpl: not all parameters were downloaded; %s not written\n"), a->opt.save_path);
		return 2;
	}
	int n = save_params(a, a->opt.save_path, a->opt.save_format, err, sizeof err);
	if (n < 0) {
		fprintf(stderr, _("fpl: save failed: %s\n"), err);
		return 1;
	}
	if (strcmp(a->opt.save_path, "-") != 0) {
		fprintf(stderr, ngettext("Saved %d parameter to %s", "Saved %d parameters to %s", n), n, a->opt.save_path);
		fputc('\n', stderr);
	}
	return 0;
}

/* ------------------------------------------------------------------------ */
/* headless reset (--reset)                                                   */

static bool reset_start(app_t *a) {
	vehicle_t *v = &a->veh;
	if (vehicle_armed(v)) {
		fprintf(stderr, "%s\n", _("fpl: the vehicle is armed: not resetting"));
		return false;
	}
	/* the values before, to say what the reset changed */
	a->pre_n	  = a->ps.n;
	a->pre_values = xrealloc(a->pre_values, (size_t)MAX(a->pre_n, 1) * sizeof *a->pre_values);
	for (int i = 0; i < a->pre_n; i++)
		a->pre_values[i] = a->ps.v[i].have_value ? a->ps.v[i].value : NAN;
	a->reset_sent_at = now_s();
	a->started		 = a->reset_sent_at; /* --timeout: again */
	return vehicle_reset(v, a->opt.reset_mode);
}

/* 0: still at it, 1: reset, rebooted and downloaded again, -1: failed */
static int reset_tick(app_t *a) {
	vehicle_t *v = &a->veh;
	if (a->reset_reported)
		return 1;
	if (v->rs_result < 0)
		return -1;
	if (vehicle_resetting(v) || v->rs_result == 0 || vehicle_rebooting(v))
		return 0;
	if (v->pdl_started <= a->reset_sent_at) /* the reboot was refused: said why */
		return -1;
	if (v->pdl != PDL_DONE && v->pdl != PDL_FAILED)
		return 0;
	if (v->pdl == PDL_FAILED) {
		fprintf(stderr, "%s\n", _("fpl: the parameters were not downloaded after the reboot"));
		return -1;
	}
	int changed = 0, added = 0;
	for (int i = 0; i < a->ps.n; i++) {
		const param_t *p = &a->ps.v[i];
		if (!p->have_value)
			continue;
		if (i >= a->pre_n || isnan(a->pre_values[i]))
			added++;
		else if (!values_same(p, a->pre_values[i], p->value))
			changed++;
	}
	app_msg(a, MSG_OK, ngettext("Reset: %d parameter changed, %d appeared", "Reset: %d parameters changed, %d appeared", changed), changed,
			added);
	a->reset_reported = true;
	return 1;
}

/* --dump / --save, then --reset, then --load / --set. true: done, exit_code set. */
static bool headless_tick(app_t *a, double now) {
	switch (a->hstage) {
	case H_PRE:
		if (!dump_finished(a, now))
			return false;
		if (a->opt.dump) {
			dump_params(a);
			if (a->veh.pdl != PDL_DONE) { /* not a complete copy: no reset after it */
				a->exit_code = 2;
				return true;
			}
		} else if (a->opt.save_path[0]) {
			a->exit_code = save_report(a);
			if (a->exit_code)
				return true;
		}
		if (a->opt.reset) {
			a->hstage = H_RESET;
			if (!reset_start(a)) {
				a->exit_code = 4;
				return true;
			}
			return false;
		}
		break;
	case H_RESET: {
		int r = reset_tick(a);
		if (r == 0)
			return false;
		if (r < 0) {
			a->exit_code = 4;
			return true;
		}
		double busy = vehicle_storage_busy(&a->veh, now);
		if (busy > 0 && a->opt.nsets) { /* the writes wait for the storage to settle */
			if (!a->erase_wait_said) {
				a->erase_wait_said = true;
				app_msg(a, MSG_INFO, _("Waiting %.0f s for the flight controller to rewrite its storage after the reset..."), ceil(busy));
			}
			a->started = now; /* not a timeout */
			return false;
		}
		break;
	}
	case H_SETS:
		if (!a->rebooting && sets_finished(a, now) && sets_pass_done(a)) {
			a->exit_code = sets_report(a);
			return true;
		}
		if (a->rebooting && sets_reboot_tick(a)) {
			a->exit_code = sets_report(a);
			return true;
		}
		return false;
	}
	/* the download (and the reset) are done */
	if (!a->opt.nsets) {
		a->exit_code = 0;
		return true;
	}
	a->hstage = H_SETS;
	sets_start(a);
	return false;
}

/* ------------------------------------------------------------------------ */
/* main loop                                                                  */

int app_run(app_t *a) {
	detect_opts_t dopt = {
			.forced		  = a->opt.forced,
			.forced_spec  = a->opt.forced_spec,
			.serial		  = a->opt.serial,
			.udp		  = a->opt.udp,
			.tcp		  = a->opt.tcp,
			.udp_port	  = a->opt.udp_port,
			.tcp_port	  = a->opt.tcp_port,
			.target_sysid = a->opt.target_sysid,
			.gcs_sysid	  = a->opt.gcs_sysid,
			.gcs_compid	  = a->opt.gcs_compid,
	};
	detector_init(&a->det, &dopt);
	ps_init(&a->ps);
	favs_load(&a->favs);
	a->phase = PHASE_DETECT;
	a->tui	 = !a->opt.dump && !a->opt.nsets && !a->opt.save_path[0] && !a->opt.reset;

	if (!a->tui) {
		signal(SIGINT, on_signal);
		signal(SIGTERM, on_signal);
	}
	signal(SIGPIPE, SIG_IGN);

	if (a->tui && !ui_init(a)) {
		fputs(_("fpl: cannot initialise the terminal\n"), stderr);
		return 1;
	}
	if (!a->tui)
		fputs(_("Searching for vehicle...\n"), stderr);

	a->started = now_s();
	while (!a->quit && !g_stop) {
		struct pollfd pfd[DETECT_MAX + 2];
		int cand[DETECT_MAX + 2];
		int n = 0, ui_slot = -1, veh_slot = -1;
		if (a->tui) {
			pfd[n].fd	   = ui_input_fd(a);
			pfd[n].events  = POLLIN;
			pfd[n].revents = 0;
			ui_slot		   = n++;
		}
		int det_first = n;
		if (a->phase == PHASE_DETECT) {
			n += detector_pollfds(&a->det, pfd + n, cand + n, DETECT_MAX);
		} else if (vehicle_pollfd(&a->veh, &pfd[n])) {
			veh_slot = n++;
		}

		int rc = poll(pfd, (nfds_t)n, 50);
		if (rc < 0 && errno != EINTR) {
			a->exit_code = 1;
			break;
		}
		double now = now_s();

		if (ui_slot >= 0 && (pfd[ui_slot].revents & POLLIN))
			ui_handle_input(a);

		if (a->phase == PHASE_DETECT) {
			for (int i = det_first; i < n; i++)
				if (pfd[i].revents)
					detector_service(&a->det, cand[i], pfd[i].revents);
			detector_tick(&a->det, now);
			if (a->det.winner >= 0)
				start_vehicle(a);
			ui_invalidate(a); /* candidate status / spinner */
		} else {
			if (veh_slot >= 0 && pfd[veh_slot].revents)
				vehicle_service(&a->veh, pfd[veh_slot].revents);
			vehicle_tick(&a->veh, now);
			maybe_start_meta(a, now);
			poll_meta(a);
			if (a->ps.generation != a->attached_gen) {
				ps_attach_meta(&a->ps, a->meta);
				ps_assign_groups(&a->ps, a->veh.fw != VFW_PX4);
				favs_apply(&a->favs, &a->ps);
				a->attached_gen = a->ps.generation;
			}
		}

		if (a->tui) {
			ui_maybe_render(a, now);
		} else {
			if (headless_tick(a, now))
				break;
			if (a->opt.dump_timeout > 0 && now - a->started > a->opt.dump_timeout) {
				fprintf(stderr, _("fpl: timeout (%s)\n"),
						a->phase == PHASE_DETECT ? _("no vehicle found")
						: a->hstage == H_RESET	 ? _("parameter reset")
						: a->sets_started		 ? _("parameter write")
												 : _("parameter download"));
				if (a->sets_started)
					sets_report(a);
				else if (a->hstage == H_PRE && a->opt.dump && a->phase == PHASE_VEHICLE && a->ps.n)
					dump_params(a);
				a->exit_code = 3;
				break;
			}
		}
	}

	if (a->tui)
		ui_shutdown(a);
	metafetch_cancel(&a->mf);
	if (a->phase == PHASE_VEHICLE)
		vehicle_close(&a->veh);
	detector_shutdown(&a->det);
	meta_db_free(a->meta);
	ps_free(&a->ps);
	free(a->pre_values);
	favs_free(&a->favs);
	return a->exit_code;
}
