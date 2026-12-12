#include "vehicle.h"

#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "i18n.h"
#include "parampck.h"
#include "util.h"

#define HB_PERIOD 1.0
#define HB_TIMEOUT 3.5
#define LIST_TIMEOUT 3.0 /* no PARAM_VALUE at all after REQUEST_LIST */
#define LIST_TRIES 4
#define GAP_TIMEOUT 0.6 /* silence before asking for missing indices */
#define GAP_BATCH 32
#define GAP_MAX_STALLS 12 /* gap rounds without any progress */
#define WRITE_TIMEOUT 1.2
#define WRITE_TRIES 4
#define WRITE_IN_FLIGHT 8
#define RB_ACK_TIMEOUT 3.0 /* no COMMAND_ACK: given up, unless the vehicle went quiet */
#define RB_GONE 2.0		   /* heartbeat silence that means the vehicle is restarting */
#define RB_BOOT_MAX 20.0   /* back but still MAV_STATE_BOOT: download anyway after this */
#define RB_SETTLE_TIME 1.0 /* out of MAV_STATE_BOOT: a moment more before the download */
#define RB_WARN_AFTER 45.0 /* not back yet: say so (and keep waiting) */
/* After a PARAM_SET the firmware still has to write it to flash: ArduPilot
 * does it a line at a time and on an F4 a sector erase takes seconds, while it
 * reboots 200 ms after the command. A reboot in the middle lost every
 * parameter of a SpeedyBee F4 (the storage was formatted at the next boot). */
#define RB_STORE_WAIT 5.0
/* After ArduPilot erased all its storage at boot (FORMAT_VERSION 0) it is
 * still rewriting flash for a while: on a SpeedyBee F4, parameters written in
 * the first seconds after that came back after the next reboot with garbage
 * (INS_ACCOFFS, INS_ACCSCAL: 8.5e-41, 0) twice in three tries; written 60 s
 * later they were kept. Writes and reboots wait this long after that boot. */
#define RB_ERASE_WAIT 30.0

static void vmsg(vehicle_t *v, int level, const char *fmt, ...) PRINTF_LIKE(3, 4);
static void vmsg(vehicle_t *v, int level, const char *fmt, ...) {
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	LOG("vehicle: %s", buf);
	if (v->on_msg)
		v->on_msg(v->on_msg_ctx, level, buf);
}

/* ------------------------------------------------------------------------ */
/* sending                                                                    */

static void send_heartbeat(vehicle_t *v) {
	mavlink_message_t msg;
	mavlink_heartbeat_t hb = {
			.type		   = MAV_TYPE_GCS,
			.autopilot	   = MAV_AUTOPILOT_INVALID,
			.system_status = MAV_STATE_ACTIVE,
	};
	mavlink_msg_heartbeat_encode_status(v->gcs_sysid, v->gcs_compid, &v->link.tx_status, &msg, &hb);
	link_send(&v->link, &msg);
}

static void send_command(vehicle_t *v, uint16_t cmd, float p1) {
	mavlink_message_t msg;
	mavlink_command_long_t c = {
			.target_system	  = v->sysid,
			.target_component = v->compid,
			.command		  = cmd,
			.param1			  = p1,
	};
	mavlink_msg_command_long_encode_status(v->gcs_sysid, v->gcs_compid, &v->link.tx_status, &msg, &c);
	link_send(&v->link, &msg);
}

static void send_request_list(vehicle_t *v) {
	mavlink_message_t msg;
	mavlink_param_request_list_t r = {.target_system = v->sysid, .target_component = v->compid};
	mavlink_msg_param_request_list_encode_status(v->gcs_sysid, v->gcs_compid, &v->link.tx_status, &msg, &r);
	link_send(&v->link, &msg);
	LOG("vehicle: PARAM_REQUEST_LIST (try %d)", v->pdl_list_tries);
}

static void send_request_read(vehicle_t *v, int index) {
	mavlink_message_t msg;
	mavlink_param_request_read_t r = {
			.target_system	  = v->sysid,
			.target_component = v->compid,
			.param_index	  = (int16_t)index,
	};
	mavlink_msg_param_request_read_encode_status(v->gcs_sysid, v->gcs_compid, &v->link.tx_status, &msg, &r);
	link_send(&v->link, &msg);
}

static void send_param_set(vehicle_t *v, param_t *p) {
	mavlink_message_t msg;
	mavlink_param_set_t s = {
			.param_value	  = param_encode(v->enc, p->type, p->pending_value),
			.target_system	  = v->sysid,
			.target_component = v->compid,
			.param_type		  = p->type,
	};
	memcpy(s.param_id, p->name, strnlen(p->name, sizeof s.param_id));
	mavlink_msg_param_set_encode_status(v->gcs_sysid, v->gcs_compid, &v->link.tx_status, &msg, &s);
	link_send(&v->link, &msg);
	p->wstate		  = PW_SENT;
	p->wsent_at		  = now_s();
	v->last_param_set = p->wsent_at;
	p->wtries++;
	LOG("vehicle: PARAM_SET %s = %.9g (try %d)", p->name, p->pending_value, p->wtries);
}

/* PARAM_REQUEST_READ by name: what the vehicle has now, when the echo of the
 * PARAM_SET did not come (it may be the echo that got lost) */
static void send_read_back(vehicle_t *v, param_t *p) {
	mavlink_message_t msg;
	mavlink_param_request_read_t r = {
			.target_system	  = v->sysid,
			.target_component = v->compid,
			.param_index	  = -1,
	};
	memcpy(r.param_id, p->name, strnlen(p->name, sizeof r.param_id));
	mavlink_msg_param_request_read_encode_status(v->gcs_sysid, v->gcs_compid, &v->link.tx_status, &msg, &r);
	link_send(&v->link, &msg);
	p->wstate	= PW_VERIFY;
	p->wsent_at = now_s();
	p->wtries++;
	LOG("vehicle: reading back %s (try %d)", p->name, p->wtries);
}

/* ------------------------------------------------------------------------ */
/* receiving                                                                  */

static bool values_equal(uint8_t type, double a, double b) {
	if (param_type_is_int(type))
		return llround(a) == llround(b);
	return (float)a == (float)b || fabs(a - b) <= 1e-7 * MAX(fabs(a), fabs(b));
}

static void writes_interrupted(vehicle_t *v);
static void writes_resume(vehicle_t *v);

static void write_confirmed(vehicle_t *v, param_t *p, bool read_back) {
	p->wstate		= PW_NONE;
	p->pending		= false;
	p->wreadback	= read_back;
	p->winterrupted = false;
	v->ps->revision++;
	LOG("vehicle: %s written OK%s", p->name, read_back ? " (read back)" : "");
	if (!p->wbatch) /* not while writing: a reload found it */
		vmsg(v, MSG_OK, _("%s: the vehicle has the new value"), p->name);
}

/* A value of p has just come from the vehicle: does it settle the write? */
static void write_check(vehicle_t *v, param_t *p) {
	bool same = values_equal(p->type, p->value, p->pending_value);
	switch (p->wstate) {
	case PW_SENT: /* the echo; with another value the retries go on */
		if (same)
			write_confirmed(v, p, false);
		break;
	case PW_VERIFY:
	case PW_UNCONFIRMED:
	case PW_FAILED: /* what the vehicle has now: read back or downloaded */
		if (!p->pending) {
			p->wstate = PW_NONE;
		} else if (same) {
			write_confirmed(v, p, true);
		} else if (p->winterrupted && p->wstate != PW_FAILED) {
			/* the link went away before the PARAM_SET arrived: send it again */
			p->winterrupted = false;
			p->wstate		= PW_QUEUED;
			p->wtries		= 0;
			p->wbatch		= true;
			v->w_active		= true;
			v->ps->revision++;
			LOG("vehicle: %s did not arrive, writing it again", p->name);
		} else if (p->wstate != PW_FAILED) {
			p->wstate = PW_FAILED;
			v->ps->revision++;
			char cur[32];
			param_format(p, p->value, cur, sizeof cur);
			vmsg(v, MSG_ERR, _("Write %s failed (vehicle value %s)"), p->name, cur);
		}
		break;
	default:
		break;
	}
}

static void redecode_all(vehicle_t *v) {
	for (int i = 0; i < v->ps->n; i++) {
		param_t *p = &v->ps->v[i];
		if (p->have_value)
			p->value = param_decode(v->enc, p->type, p->raw);
	}
	v->ps->revision++;
}

static void download_finished(vehicle_t *v, bool complete) {
	v->pdl			= complete ? PDL_DONE : PDL_FAILED;
	v->pdl_duration = now_s() - v->pdl_started;
	if (complete)
		vmsg(v, MSG_OK, ngettext("Downloaded %d parameter in %.1f s", "Downloaded %d parameters in %.1f s", v->ps->expected),
				v->ps->expected, v->pdl_duration);
	else
		vmsg(v, MSG_ERR, _("Parameter download incomplete: %d of %d received"), v->ps->got_count, v->ps->expected);
}

static void on_param_value(vehicle_t *v, const mavlink_message_t *msg) {
	mavlink_param_value_t pv;
	mavlink_msg_param_value_decode(msg, &pv);
	char name[PARAM_NAME_LEN + 1];
	memcpy(name, pv.param_id, PARAM_NAME_LEN);
	name[PARAM_NAME_LEN] = '\0';
	if (!name[0] || strcmp(name, "_HASH_CHECK") == 0)
		return;

	paramset_t *ps = v->ps;
	int i		   = ps_upsert(ps, name, NULL);
	param_t *p	   = &ps->v[i];
	p->type		   = pv.param_type;
	p->raw		   = pv.param_value;
	p->value	   = param_decode(v->enc, p->type, p->raw);
	p->have_value  = true;
	ps->revision++;

	if (pv.param_index != UINT16_MAX && pv.param_count > 0) {
		ps_set_expected(ps, pv.param_count);
		p->index = pv.param_index;
		ps_mark_index(ps, pv.param_index);
	}

	write_check(v, p);

	if (v->pdl == PDL_LISTING) {
		v->pdl_last_rx = now_s();
		if (ps->expected > 0 && ps->got_count >= ps->expected)
			download_finished(v, true);
	}
}

static void on_autopilot_version(vehicle_t *v, const mavlink_message_t *msg) {
	mavlink_autopilot_version_t av;
	mavlink_msg_autopilot_version_decode(msg, &av);
	bool first			 = !v->have_version;
	v->have_version		 = true;
	v->capabilities		 = av.capabilities;
	v->flight_sw_version = av.flight_sw_version;
	param_enc_t enc		 = v->enc;
	if (av.capabilities & MAV_PROTOCOL_CAPABILITY_PARAM_ENCODE_C_CAST)
		enc = PENC_CCAST;
	else if (av.capabilities & MAV_PROTOCOL_CAPABILITY_PARAM_ENCODE_BYTEWISE)
		enc = PENC_BYTEWISE;
	if (enc != v->enc) {
		v->enc = enc;
		redecode_all(v);
		LOG("vehicle: param encoding switched to %s", enc == PENC_CCAST ? "c-cast" : "bytewise");
	}
	if (first) {
		char ver[64];
		vehicle_version_string(v, ver, sizeof ver);
		LOG("vehicle: AUTOPILOT_VERSION %s caps=0x%llx", ver, (unsigned long long)av.capabilities);
	}
}

/* ------------------------------------------------------------------------ */
/* reboot                                                                     */

static const char *mav_result_text(uint8_t r) {
	switch (r) {
	case MAV_RESULT_TEMPORARILY_REJECTED:
		return _("temporarily rejected");
	case MAV_RESULT_DENIED:
		return _("denied");
	case MAV_RESULT_UNSUPPORTED:
		return _("not supported");
	case MAV_RESULT_FAILED:
		return _("failed");
	default:
		return _("refused");
	}
}

static void reboot_send(vehicle_t *v) {
	mavlink_message_t msg;
	/* param1 1: reboot the autopilot; the companion computer (param2) is left alone */
	mavlink_command_long_t c = {
			.target_system	  = v->sysid,
			.target_component = v->compid,
			.command		  = MAV_CMD_PREFLIGHT_REBOOT_SHUTDOWN,
			.param1			  = 1,
	};
	mavlink_msg_command_long_encode_status(v->gcs_sysid, v->gcs_compid, &v->link.tx_status, &msg, &c);
	/* Sent once, never repeated by itself: a repeat that arrives after a reboot
	 * whose COMMAND_ACK got lost would restart the vehicle a second time */
	link_send(&v->link, &msg);
	v->rb			= RB_SENT;
	v->rb_at		= now_s();
	v->rb_went_down = false;
	v->rb_warned	= false;
	LOG("vehicle: reboot command sent");
}

void vehicle_reboot(vehicle_t *v) {
	double now = now_s();
	if ((v->last_param_set > 0 && now - v->last_param_set < RB_STORE_WAIT) || now < v->storage_busy_until) {
		v->rb	 = RB_STORE;
		v->rb_at = now;
		vmsg(v, MSG_INFO, "%s", _("Waiting for the flight controller to store the parameters..."));
		return;
	}
	reboot_send(v);
}

bool vehicle_rebooting(const vehicle_t *v) { return v->rb != RB_IDLE; }

/* Still starting up: ArduPilot says BOOT while it registers parameters (a
 * SpeedyBee F4 has 928 of its 1082 two seconds after the first heartbeat),
 * ArduPlane CALIBRATING (the barometer; a Pixhawk 6C had 1018 of 1028). */
static bool state_starting(uint8_t s) { return s == MAV_STATE_UNINIT || s == MAV_STATE_BOOT || s == MAV_STATE_CALIBRATING; }

void vehicle_start(vehicle_t *v) {
	if (!state_starting(v->system_status)) {
		vehicle_request_params(v);
		return;
	}
	v->rb		   = RB_SETTLE;
	v->rb_at	   = now_s();
	v->rb_ready_at = 0;
	v->starting	   = true;
	vmsg(v, MSG_INFO, "%s", _("The flight controller is starting up - waiting for it..."));
}

bool vehicle_starting(const vehicle_t *v) { return v->rb == RB_SETTLE && v->starting; }

/* the vehicle went quiet or its link went away: it is restarting */
static void reboot_went_down(vehicle_t *v) {
	if (v->rb_went_down)
		return;
	if (v->rb == RB_SENT) /* the COMMAND_ACK was lost, but it restarts */
		v->rb = RB_DOWN;
	v->rb_went_down = true;
	vmsg(v, MSG_INFO, "%s", _("Waiting for the flight controller to restart..."));
}

static void reboot_accepted(vehicle_t *v) {
	v->rb	 = RB_DOWN;
	v->rb_at = now_s();
	/* a download in progress dies with the reboot; not as an MAVFTP failure,
	 * which would turn MAVFTP off for the session */
	if (v->pdl == PDL_FTP)
		ftp_cancel(&v->ftp);
	if (v->pdl == PDL_FTP || v->pdl == PDL_LISTING)
		v->pdl = PDL_IDLE;
	vmsg(v, MSG_OK, "%s", _("The flight controller is rebooting..."));
}

static void reset_ack(vehicle_t *v, uint8_t result);

static void on_command_ack(vehicle_t *v, const mavlink_message_t *msg) {
	mavlink_command_ack_t a;
	mavlink_msg_command_ack_decode(msg, &a);
	if (a.target_system && a.target_system != v->gcs_sysid)
		return; /* another GCS asked */
	if (a.command == MAV_CMD_PREFLIGHT_STORAGE && v->rs == RS_CMD) {
		reset_ack(v, a.result);
		return;
	}
	if (a.command != MAV_CMD_PREFLIGHT_REBOOT_SHUTDOWN || v->rb != RB_SENT)
		return;
	LOG("vehicle: reboot COMMAND_ACK result %u", a.result);
	if (a.result == MAV_RESULT_ACCEPTED) {
		reboot_accepted(v);
	} else if (a.result != MAV_RESULT_IN_PROGRESS) {
		v->rb = RB_IDLE;
		vmsg(v, MSG_ERR, _("The flight controller refused to reboot (%s)"), mav_result_text(a.result));
	}
}

/* ------------------------------------------------------------------------ */
/* reset to defaults                                                          */

#define RS_ACK_TIMEOUT 2.0 /* no COMMAND_ACK: sent again (a repeat is harmless) */
#define RS_TRIES 3

static void reset_send(vehicle_t *v) {
	mavlink_message_t msg;
	/* param1 2: reset the parameters (PX4: all but the flight time), 4: PX4 all;
	 * param2 -1: leave the mission storage alone (as QGroundControl) */
	mavlink_command_long_t c = {
			.target_system	  = v->sysid,
			.target_component = v->compid,
			.command		  = MAV_CMD_PREFLIGHT_STORAGE,
			.param1			  = v->rs_mode == RESET_FULL ? 4 : 2,
			.param2			  = -1,
			.confirmation	  = (uint8_t)(v->rs_tries > 0),
	};
	mavlink_msg_command_long_encode_status(v->gcs_sysid, v->gcs_compid, &v->link.tx_status, &msg, &c);
	link_send(&v->link, &msg);
	v->rs_tries++;
	v->rs_at = now_s();
	/* the firmware writes the reset to flash: the reboot waits for it */
	v->last_param_set = v->rs_at;
	LOG("vehicle: PREFLIGHT_STORAGE %.0f sent (try %d)", c.param1, v->rs_tries);
}

static void reset_done(vehicle_t *v) {
	v->rs		 = RS_IDLE;
	v->rs_result = 1;
	v->rs_erase	 = v->rs_mode == RESET_FULL && v->fw == VFW_ARDUPILOT;
	vmsg(v, MSG_OK, "%s", _("Parameters reset to their defaults - rebooting the flight controller"));
	vehicle_reboot(v);
}

static void reset_failed(vehicle_t *v) {
	v->rs		 = RS_IDLE;
	v->rs_result = -1;
}

static void reset_ack(vehicle_t *v, uint8_t result) {
	LOG("vehicle: PREFLIGHT_STORAGE COMMAND_ACK result %u", result);
	if (result == MAV_RESULT_ACCEPTED) {
		v->last_param_set = now_s();
		reset_done(v);
	} else if (result != MAV_RESULT_IN_PROGRESS) {
		vmsg(v, MSG_ERR, _("The flight controller refused to reset the parameters (%s)"), mav_result_text(result));
		reset_failed(v);
	}
}

bool vehicle_reset(vehicle_t *v, reset_mode_t mode) {
	bool ardupilot = v->fw == VFW_ARDUPILOT;
	v->rs_mode	   = mode;
	v->rs_tries	   = 0;
	v->rs_result   = 0;
	/* ArduPilot erases all its storage when FORMAT_VERSION does not match at
	 * boot (as Mission Planner resets); PX4 resets to the airframe's defaults
	 * at boot with SYS_AUTOCONFIG 1 */
	const char *pname = mode == RESET_FULL && ardupilot ? "FORMAT_VERSION" : mode == RESET_KEEP_AIRFRAME ? "SYS_AUTOCONFIG" : NULL;
	if (mode == RESET_KEEP_AIRFRAME && v->fw != VFW_PX4) {
		vmsg(v, MSG_ERR, "%s", _("Keeping the airframe is for PX4 only"));
		v->rs_result = -1;
		return false;
	}
	if (!pname) {
		v->rs = RS_CMD;
		reset_send(v);
		vmsg(v, MSG_INFO, "%s", _("Resetting the parameters to their defaults..."));
		return true;
	}
	int idx = ps_find(v->ps, pname);
	if (idx < 0 || !v->ps->v[idx].have_value) {
		vmsg(v, MSG_ERR, _("The vehicle has no parameter %s: can't reset this way"), pname);
		v->rs_result = -1;
		return false;
	}
	param_t *p		 = &v->ps->v[idx];
	p->pending		 = true;
	p->pending_value = mode == RESET_FULL ? 0 : 1;
	p->wstate		 = PW_NONE;
	v->rs			 = RS_WRITE;
	v->rs_idx		 = idx;
	v->rs_at		 = now_s();
	vehicle_write_pending(v);
	vmsg(v, MSG_INFO, _("Resetting the parameters to their defaults (%s = %.0f)..."), pname, p->pending_value);
	return true;
}

bool vehicle_resetting(const vehicle_t *v) { return v->rs != RS_IDLE; }

double vehicle_storage_busy(const vehicle_t *v, double now) { return now < v->storage_busy_until ? v->storage_busy_until - now : 0; }

static void tick_reset(vehicle_t *v, double now) {
	switch (v->rs) {
	case RS_IDLE:
		break;
	case RS_CMD:
		if (now - v->rs_at < RS_ACK_TIMEOUT)
			break;
		if (v->rs_tries < RS_TRIES) {
			reset_send(v);
		} else {
			vmsg(v, MSG_ERR, "%s", _("The flight controller did not answer the reset command"));
			reset_failed(v);
		}
		break;
	case RS_WRITE: {
		const param_t *p = &v->ps->v[v->rs_idx];
		if (PW_BUSY(p->wstate))
			break;
		if (p->wstate == PW_NONE && !p->pending)
			reset_done(v);
		else if (p->wstate == PW_FAILED || (p->wstate == PW_UNCONFIRMED && !vehicle_alive(v, now)))
			reset_failed(v); /* the write said why */
		break;
	}
	}
}

static void tick_reboot(vehicle_t *v, double now) {
	switch (v->rb) {
	case RB_IDLE:
		break;
	case RB_STORE:
		if (now - v->last_param_set >= RB_STORE_WAIT && now >= v->storage_busy_until)
			reboot_send(v);
		break;
	case RB_SENT:
		if (now - v->last_hb_rx >= RB_GONE && now - v->rb_at >= RB_GONE) {
			reboot_went_down(v); /* went quiet: the COMMAND_ACK was lost */
		} else if (now - v->rb_at >= RB_ACK_TIMEOUT) {
			v->rb = RB_IDLE;
			vmsg(v, MSG_ERR, "%s", _("The flight controller did not answer the reboot command"));
		}
		break;
	case RB_DOWN:
		if (!v->rb_went_down && v->link_up && now - v->last_hb_rx >= RB_GONE)
			reboot_went_down(v);
		if (!v->rb_warned && now - v->rb_at >= RB_WARN_AFTER) {
			v->rb_warned = true;
			vmsg(v, MSG_WARN, "%s", _("The flight controller has not come back yet - still waiting"));
		}
		break;
	case RB_SETTLE:
		if (!v->rb_ready_at && now - v->rb_at >= RB_BOOT_MAX)
			v->rb_ready_at = now; /* never says it finished: go ahead */
		if (v->rb_ready_at && now - v->rb_ready_at >= RB_SETTLE_TIME) {
			/* values can differ now: parameters that only take effect, or
			 * only appear, after a reboot */
			v->rb		= RB_IDLE;
			v->starting = false;
			if (v->pdl != PDL_FTP && v->pdl != PDL_LISTING)
				vehicle_request_params(v);
		}
		break;
	}
}

static void on_message(void *ctx, link_t *l, const mavlink_message_t *msg) {
	vehicle_t *v = ctx;
	if (msg->sysid != v->sysid)
		return;

	switch (msg->msgid) {
	case MAVLINK_MSG_ID_HEARTBEAT: {
		if (msg->compid != v->compid)
			break;
		mavlink_heartbeat_t hb;
		mavlink_msg_heartbeat_decode(msg, &hb);
		bool was_alive = vehicle_alive(v, now_s());
		if (hb.system_status != v->system_status || hb.base_mode != v->base_mode)
			LOG("vehicle: heartbeat system_status %u base_mode 0x%02x", hb.system_status, hb.base_mode);
		v->mav_type		 = hb.type;
		v->autopilot	 = hb.autopilot;
		v->base_mode	 = hb.base_mode;
		v->custom_mode	 = hb.custom_mode;
		v->system_status = hb.system_status;
		v->last_hb_rx	 = now_s();
		bool v1			 = msg->magic == MAVLINK_STX_MAVLINK1;
		if (v1 != v->mavlink1) {
			v->mavlink1 = v1;
			link_set_mavlink1(&v->link, v1);
		}
		v->hb_lost	 = false;
		bool started = !state_starting(hb.system_status);
		if (v->rb == RB_SETTLE && !v->rb_ready_at && started)
			v->rb_ready_at = now_s();
		if (v->rb == RB_DOWN && v->rb_went_down) {
			/* back after the reboot. ArduPilot registers parameters while it
			 * starts up (a SpeedyBee F4 has 928 of its 1082 two seconds after
			 * the first heartbeat), and says MAV_STATE_BOOT until it is done:
			 * the download waits for that */
			v->reconnecting = false;
			if (v->rs_erase) { /* it erased its storage while starting: still writing flash */
				v->storage_busy_until = now_s() + RB_ERASE_WAIT;
				v->rs_erase			  = false;
			}
			v->rb		   = RB_SETTLE;
			v->rb_at	   = now_s();
			v->rb_ready_at = started ? v->rb_at : 0;
			vmsg(v, MSG_OK, "%s", _("The flight controller has restarted - reloading the parameters"));
		} else if (v->reconnecting) {
			v->reconnecting = false;
			vmsg(v, MSG_OK, _("Reconnected via %s"), v->link.name);
		} else if (!was_alive) {
			vmsg(v, MSG_OK, "%s", _("Vehicle heartbeat restored"));
		}
		if (!was_alive && v->rb == RB_IDLE)
			writes_resume(v);
		break;
	}
	case MAVLINK_MSG_ID_COMMAND_ACK:
		if (msg->compid == v->compid)
			on_command_ack(v, msg);
		break;
	case MAVLINK_MSG_ID_PARAM_VALUE:
		if (msg->compid == v->compid)
			on_param_value(v, msg);
		break;
	case MAVLINK_MSG_ID_AUTOPILOT_VERSION:
		if (msg->compid == v->compid)
			on_autopilot_version(v, msg);
		break;
	case MAVLINK_MSG_ID_FILE_TRANSFER_PROTOCOL: {
		if (msg->compid != v->compid)
			break;
		mavlink_file_transfer_protocol_t f;
		mavlink_msg_file_transfer_protocol_decode(msg, &f);
		if (f.target_system == v->gcs_sysid || f.target_system == 0)
			ftp_handle(&v->ftp, f.payload, now_s());
		break;
	}
	case MAVLINK_MSG_ID_STATUSTEXT: {
		mavlink_statustext_t st;
		mavlink_msg_statustext_decode(msg, &st);
		char text[51];
		memcpy(text, st.text, 50);
		text[50] = '\0';
		xstrlcpy(v->statustext, text, sizeof v->statustext);
		v->statustext_sev  = st.severity;
		v->statustext_time = now_s();
		int level		   = st.severity <= MAV_SEVERITY_ERROR ? MSG_ERR : st.severity <= MAV_SEVERITY_WARNING ? MSG_WARN : MSG_INFO;
		char buf[80];
		snprintf(buf, sizeof buf, "FC: %s", text);
		LOG("vehicle: STATUSTEXT[%u] %s", st.severity, text);
		if (v->on_msg)
			v->on_msg(v->on_msg_ctx, level, buf);
		break;
	}
	default:
		break;
	}
}

/* ------------------------------------------------------------------------ */
/* lifecycle                                                                  */

static bool ftp_send(void *ctx, const uint8_t payload[FTP_PAYLOAD_LEN]);

void vehicle_init(vehicle_t *v, link_t *link, const mavlink_message_t *hbmsg, uint8_t gcs_sysid, uint8_t gcs_compid, paramset_t *ps,
		vehicle_msg_fn fn, void *ctx) {
	memset(v, 0, sizeof *v);
	v->link = *link;
	link_init(link);
	v->spec		  = v->link.spec;
	v->link_up	  = true;
	v->gcs_sysid  = gcs_sysid;
	v->gcs_compid = gcs_compid;
	v->ps		  = ps;
	v->on_msg	  = fn;
	v->on_msg_ctx = ctx;
	v->sysid	  = hbmsg->sysid;
	v->compid	  = hbmsg->compid;

	mavlink_heartbeat_t hb;
	mavlink_msg_heartbeat_decode(hbmsg, &hb);
	v->mav_type		 = hb.type;
	v->autopilot	 = hb.autopilot;
	v->base_mode	 = hb.base_mode;
	v->custom_mode	 = hb.custom_mode;
	v->system_status = hb.system_status;
	v->last_hb_rx	 = now_s();
	v->mavlink1		 = hbmsg->magic == MAVLINK_STX_MAVLINK1;
	link_set_mavlink1(&v->link, v->mavlink1);

	switch (hb.autopilot) {
	case MAV_AUTOPILOT_ARDUPILOTMEGA:
		v->fw = VFW_ARDUPILOT;
		break;
	case MAV_AUTOPILOT_PX4:
		v->fw = VFW_PX4;
		break;
	default:
		v->fw = VFW_OTHER;
		break;
	}
	/* Defaults until AUTOPILOT_VERSION tells us otherwise. */
	v->enc			= v->fw == VFW_ARDUPILOT ? PENC_CCAST : PENC_BYTEWISE;
	v->version_next = 0;
	ftp_init(&v->ftp, ftp_send, v);
	LOG("vehicle: connected sysid=%u compid=%u autopilot=%u type=%u mavlink%d via %s", v->sysid, v->compid, hb.autopilot, hb.type,
			v->mavlink1 ? 1 : 2, v->link.name);
}

void vehicle_close(vehicle_t *v) {
	ftp_cancel(&v->ftp);
	ftp_free(&v->ftp);
	link_close(&v->link);
	v->link_up = false;
}

/* heard lately, and since the link was (re)opened */
bool vehicle_alive(const vehicle_t *v, double now) { return v->link_up && !v->reconnecting && now - v->last_hb_rx < HB_TIMEOUT; }

bool vehicle_armed(const vehicle_t *v) { return v->base_mode & MAV_MODE_FLAG_SAFETY_ARMED; }

int vehicle_pollfd(vehicle_t *v, struct pollfd *pfd) {
	if (!v->link_up || !link_is_open(&v->link))
		return 0;
	pfd->fd		 = v->link.fd;
	pfd->events	 = link_poll_events(&v->link);
	pfd->revents = 0;
	return 1;
}

/* The link failed, reading or writing: reopened every second from now on */
static void link_lost(vehicle_t *v) {
	v->link_up		  = false;
	v->next_reconnect = now_s() + 1.0;
	if (v->rb == RB_SENT || v->rb == RB_DOWN)
		reboot_went_down(v); /* USB: the port goes away while it restarts */
	else if (!v->reconnecting)
		vmsg(v, MSG_ERR, _("Link lost (%s) - reconnecting"), v->link.err);
	v->reconnecting = true;
	writes_interrupted(v);
}

void vehicle_service(vehicle_t *v, short revents) {
	if (!v->link_up)
		return;
	if (!link_service(&v->link, revents, on_message, v))
		link_lost(v);
}

/* ------------------------------------------------------------------------ */
/* parameter protocol                                                         */

#define FTP_PARAM_PATH "@PARAM/param.pck?withdefaults=1"

static bool ftp_send(void *ctx, const uint8_t payload[FTP_PAYLOAD_LEN]) {
	vehicle_t *v = ctx;
	mavlink_message_t msg;
	mavlink_file_transfer_protocol_t f = {.target_network = 0, .target_system = v->sysid, .target_component = v->compid};
	memcpy(f.payload, payload, sizeof f.payload);
	mavlink_msg_file_transfer_protocol_encode_status(v->gcs_sysid, v->gcs_compid, &v->link.tx_status, &msg, &f);
	return link_send(&v->link, &msg);
}

static void start_param_list(vehicle_t *v) {
	ps_reset_download(v->ps);
	v->pdl		   = PDL_LISTING;
	v->pdl_started = v->pdl_last_rx = now_s();
	v->pdl_next_action				= 0;
	v->pdl_list_tries				= 1;
	v->pdl_stall_rounds				= 0;
	v->pdl_last_count				= 0;
	v->gap_n						= 0;
	send_request_list(v);
}

/* Like QGC / Mission Planner: ArduPilot parameters (with their defaults)
 * come as one file over MAVFTP; PARAM_REQUEST_LIST is the fallback. */
void vehicle_request_params(vehicle_t *v) {
	if (v->fw != VFW_ARDUPILOT || v->ftp_disabled) {
		start_param_list(v);
		return;
	}
	ps_reset_download(v->ps);
	v->pdl		   = PDL_FTP;
	v->pdl_started = now_s();
	ftp_start(&v->ftp, FTP_PARAM_PATH, v->pdl_started);
}

static void pck_param(void *ctx, const char *name, uint8_t type, double value, bool has_default, double def) {
	vehicle_t *v	  = ctx;
	int idx			  = ps_upsert(v->ps, name, NULL); /* may realloc v->ps->v: index first */
	param_t *p		  = &v->ps->v[idx];
	p->type			  = type;
	p->value		  = value;
	p->raw			  = param_encode(v->enc, type, value);
	p->have_value	  = true;
	p->fw_has_default = has_default;
	p->fw_default	  = def;
	write_check(v, p);
}

static void tick_ftp(vehicle_t *v, double now) {
	if (v->pdl != PDL_FTP)
		return;
	ftp_tick(&v->ftp, now);
	if (v->ftp.st == FTP_DONE) {
		char err[160];
		int n = parampck_parse(v->ftp.buf, (size_t)v->ftp.size, pck_param, v, err, sizeof err);
		ftp_free(&v->ftp);
		if (n > 0) {
			v->ps->revision++;
			v->ps->generation++;
			v->via_ftp		= true;
			v->pdl			= PDL_DONE;
			v->pdl_duration = now - v->pdl_started;
			vmsg(v, MSG_OK, ngettext("Downloaded %d parameter via MAVFTP in %.1f s", "Downloaded %d parameters via MAVFTP in %.1f s", n), n,
					v->pdl_duration);
			return;
		}
		LOG("vehicle: %s", err);
		xstrlcpy(v->ftp.err, err, sizeof v->ftp.err);
		v->ftp.st = FTP_FAILED;
	}
	if (v->ftp.st == FTP_FAILED) {
		/* don't try again on this connection: the next refresh goes straight to the list */
		v->ftp_disabled = true;
		v->via_ftp		= false;
		ftp_free(&v->ftp);
		vmsg(v, MSG_WARN, _("MAVFTP unavailable (%s), using PARAM_REQUEST_LIST"), v->ftp.err);
		start_param_list(v);
	}
}

int vehicle_write_pending(vehicle_t *v) {
	int n = 0;
	for (int i = 0; i < v->ps->n; i++) {
		param_t *p = &v->ps->v[i];
		if (!p->pending || PW_BUSY(p->wstate))
			continue;
		p->wstate		= PW_QUEUED;
		p->wtries		= 0;
		p->wbatch		= true;
		p->wreadback	= false;
		p->winterrupted = false;
		n++;
	}
	if (n)
		v->w_active = true;
	v->ps->revision++;
	return n;
}

int vehicle_writes_in_flight(const vehicle_t *v) {
	int n = 0;
	for (int i = 0; i < v->ps->n; i++)
		n += PW_BUSY(v->ps->v[i].wstate);
	return n;
}

/* No link or no heartbeat: what was sent may or may not have arrived. Queued
 * writes wait for the vehicle; the rest are read back once it is heard again. */
static void writes_interrupted(vehicle_t *v) {
	int n = 0;
	for (int i = 0; i < v->ps->n; i++) {
		param_t *p = &v->ps->v[i];
		if (p->wstate == PW_SENT || p->wstate == PW_VERIFY) {
			p->wstate		= PW_UNCONFIRMED;
			p->winterrupted = true;
			n++;
		}
	}
	if (n) {
		v->ps->revision++;
		LOG("vehicle: %d writes interrupted, not confirmed", n);
	}
}

/* The vehicle is heard again: read back the writes it never answered. */
static void writes_resume(vehicle_t *v) {
	int n = 0;
	for (int i = 0; i < v->ps->n; i++) {
		param_t *p = &v->ps->v[i];
		if (p->wstate != PW_UNCONFIRMED || !p->pending)
			continue;
		p->wstate	= PW_VERIFY;
		p->wtries	= 0;
		p->wsent_at = 0;
		p->wbatch	= true;
		n++;
	}
	if (!n)
		return;
	v->w_active = true;
	v->ps->revision++;
	vmsg(v, MSG_INFO, ngettext("Reading back %d unconfirmed parameter...", "Reading back %d unconfirmed parameters...", n), n);
}

/* Everything of the write has an outcome: confirmed, failed, or no answer. */
static void writes_report(vehicle_t *v) {
	int total = 0, ok = 0, read_back = 0, failed = 0, unconfirmed = 0;
	bool reboot = false;
	for (int i = 0; i < v->ps->n; i++) {
		param_t *p = &v->ps->v[i];
		if (!p->wbatch)
			continue;
		p->wbatch = false;
		total++;
		if (p->wstate == PW_FAILED) {
			failed++;
		} else if (p->wstate == PW_UNCONFIRMED) {
			unconfirmed++;
		} else if (!p->pending) {
			ok++;
			read_back += p->wreadback;
			reboot |= p->meta && p->meta->reboot_required;
		}
	}
	v->w_active = false;
	v->ps->revision++;
	if (!total)
		return;
	const char *rb = reboot ? _(" - reboot required for changes to take effect (R)") : "";
	if (failed || unconfirmed)
		vmsg(v, MSG_ERR,
				ngettext("Wrote %d of %d parameter: %d failed, %d not confirmed%s",
						"Wrote %d of %d parameters: %d failed, %d not confirmed%s", total),
				ok, total, failed, unconfirmed, unconfirmed ? _(" - they will be read back when the vehicle answers") : "");
	else if (read_back)
		vmsg(v, MSG_OK,
				ngettext("Wrote %d parameter (%d confirmed by reading back)%s", "Wrote %d parameters (%d confirmed by reading back)%s", ok),
				ok, read_back, rb);
	else
		vmsg(v, MSG_OK, ngettext("Wrote %d parameter%s", "Wrote %d parameters%s", ok), ok, rb);
}

static void tick_download(vehicle_t *v, double now) {
	paramset_t *ps = v->ps;
	if (v->pdl != PDL_LISTING)
		return;
	if (ps->expected == 0) {
		if (now - v->pdl_last_rx < LIST_TIMEOUT)
			return;
		if (v->pdl_list_tries >= LIST_TRIES) {
			v->pdl = PDL_FAILED;
			vmsg(v, MSG_ERR, "%s", _("No response to parameter list request"));
			return;
		}
		v->pdl_list_tries++;
		v->pdl_last_rx = now;
		send_request_list(v);
		return;
	}
	/* Next batch as soon as the previous one fully arrived (fast links), or
	 * after a quiet period (lossy / slow links). */
	bool batch_done = v->gap_n > 0;
	for (int i = 0; i < v->gap_n && batch_done; i++)
		batch_done = v->gap_req[i] >= ps->expected || ps->got[v->gap_req[i]];
	if (!batch_done && (now - v->pdl_last_rx < GAP_TIMEOUT || now < v->pdl_next_action))
		return;

	if (ps->got_count == v->pdl_last_count)
		v->pdl_stall_rounds++;
	else
		v->pdl_stall_rounds = 0;
	v->pdl_last_count = ps->got_count;
	if (v->pdl_stall_rounds > GAP_MAX_STALLS) {
		download_finished(v, false);
		return;
	}
	int sent = 0;
	for (int i = 0; i < ps->expected && sent < GAP_BATCH; i++) {
		if (!ps->got[i]) {
			send_request_read(v, i);
			v->gap_req[sent++] = i;
		}
	}
	v->gap_n = sent;
	LOG("vehicle: requested %d missing params (%d/%d)", sent, ps->got_count, ps->expected);
	v->pdl_next_action = now + GAP_TIMEOUT;
}

static void tick_writes(vehicle_t *v, double now) {
	paramset_t *ps = v->ps;
	if (!v->w_active)
		return;
	/* no heartbeat (UDP, a radio out of range): no answer can come */
	bool alive = vehicle_alive(v, now);
	if (!alive)
		writes_interrupted(v);
	int in_flight = 0, queued = 0;
	for (int i = 0; i < ps->n; i++) {
		param_t *p = &ps->v[i];
		if (p->wstate == PW_QUEUED)
			queued++;
		if (p->wstate != PW_SENT && p->wstate != PW_VERIFY)
			continue;
		in_flight++;
		if (now - p->wsent_at < WRITE_TIMEOUT)
			continue;
		if (p->wtries < WRITE_TRIES) {
			if (p->wstate == PW_SENT)
				send_param_set(v, p);
			else
				send_read_back(v, p);
		} else if (p->wstate == PW_SENT) { /* maybe only the echoes got lost */
			p->wtries = 0;
			send_read_back(v, p);
			ps->revision++;
		} else {
			p->wstate = PW_UNCONFIRMED;
			in_flight--;
			ps->revision++;
			LOG("vehicle: %s: no answer, not confirmed", p->name);
		}
	}
	for (int i = 0; i < ps->n && alive && in_flight < WRITE_IN_FLIGHT && queued > 0; i++) {
		param_t *p = &ps->v[i];
		if (p->wstate == PW_QUEUED) {
			send_param_set(v, p);
			in_flight++;
			queued--;
		}
	}
	if (in_flight == 0 && queued == 0)
		writes_report(v);
}

void vehicle_tick(vehicle_t *v, double now) {
	/* link_send closes the link when a write fails (the peer reset it): without
	 * this nothing would poll it again, and it would never be reopened */
	if (v->link_up && !link_is_open(&v->link))
		link_lost(v);
	if (!v->link_up) {
		if (now < v->next_reconnect)
			return;
		v->next_reconnect = now + 1.0;
		link_t nl;
		link_init(&nl);
		if (!link_open(&nl, &v->spec))
			return;
		bool v1 = v->mavlink1;
		v->link = nl;
		link_set_mavlink1(&v->link, v1);
		v->link_up		= true;
		v->reconnecting = true;
		LOG("vehicle: link re-opened: %s", v->link.name);
	}
	if (v->link.connecting)
		return;

	tick_reset(v, now);
	tick_reboot(v, now);
	if (!v->hb_lost && !v->reconnecting && v->rb == RB_IDLE && now - v->last_hb_rx >= HB_TIMEOUT) {
		v->hb_lost = true;
		vmsg(v, MSG_WARN, "%s", _("No heartbeat from the vehicle"));
	}
	if (now - v->last_hb_tx >= HB_PERIOD) {
		v->last_hb_tx = now;
		send_heartbeat(v);
	}
	if (!v->have_version && v->version_tries < 4 && now >= v->version_next) {
		v->version_tries++;
		v->version_next = now + 1.0;
		if (v->version_tries <= 3)
			send_command(v, MAV_CMD_REQUEST_MESSAGE, MAVLINK_MSG_ID_AUTOPILOT_VERSION);
		else /* older firmware */
			send_command(v, MAV_CMD_REQUEST_AUTOPILOT_CAPABILITIES, 1);
	}
	tick_ftp(v, now);
	tick_download(v, now);
	tick_writes(v, now);
}

/* ------------------------------------------------------------------------ */
/* descriptions                                                               */

const char *vehicle_fw_name(const vehicle_t *v) {
	switch (v->fw) {
	case VFW_ARDUPILOT:
		return "ArduPilot";
	case VFW_PX4:
		return "PX4";
	default:
		return "MAVLink";
	}
}

/* Returns the untranslated (English) name: wrap in _() for display. */
const char *vehicle_type_name(uint8_t t) {
	switch (t) {
	case MAV_TYPE_FIXED_WING:
		return N_("Plane");
	case MAV_TYPE_QUADROTOR:
		return N_("Quadrotor");
	case MAV_TYPE_COAXIAL:
		return N_("Coaxial");
	case MAV_TYPE_HELICOPTER:
		return N_("Helicopter");
	case MAV_TYPE_ANTENNA_TRACKER:
		return N_("Antenna tracker");
	case MAV_TYPE_AIRSHIP:
		return N_("Airship");
	case MAV_TYPE_GROUND_ROVER:
		return N_("Rover");
	case MAV_TYPE_SURFACE_BOAT:
		return N_("Boat");
	case MAV_TYPE_SUBMARINE:
		return N_("Submarine");
	case MAV_TYPE_HEXAROTOR:
		return N_("Hexarotor");
	case MAV_TYPE_OCTOROTOR:
		return N_("Octorotor");
	case MAV_TYPE_TRICOPTER:
		return N_("Tricopter");
	case MAV_TYPE_DODECAROTOR:
		return N_("Dodecarotor");
	case MAV_TYPE_DECAROTOR:
		return N_("Decarotor");
	case MAV_TYPE_VTOL_TAILSITTER_DUOROTOR:
	case MAV_TYPE_VTOL_TAILSITTER_QUADROTOR:
	case MAV_TYPE_VTOL_TILTROTOR:
	case MAV_TYPE_VTOL_FIXEDROTOR:
	case MAV_TYPE_VTOL_TAILSITTER:
	case MAV_TYPE_VTOL_TILTWING:
	case MAV_TYPE_VTOL_RESERVED5:
		return N_("VTOL");
	default:
		return N_("Vehicle");
	}
}

void vehicle_version_string(const vehicle_t *v, char *out, size_t n) {
	if (!v->have_version || !v->flight_sw_version) {
		snprintf(out, n, "?");
		return;
	}
	uint32_t sw		 = v->flight_sw_version;
	const char *type = "";
	switch (sw & 0xff) {
	case FIRMWARE_VERSION_TYPE_DEV:
		type = "-dev";
		break;
	case FIRMWARE_VERSION_TYPE_ALPHA:
		type = "-alpha";
		break;
	case FIRMWARE_VERSION_TYPE_BETA:
		type = "-beta";
		break;
	case FIRMWARE_VERSION_TYPE_RC:
		type = "-rc";
		break;
	default:
		break;
	}
	snprintf(out, n, "%u.%u.%u%s", (sw >> 24) & 0xff, (sw >> 16) & 0xff, (sw >> 8) & 0xff, type);
}

void vehicle_apm_catalog(const vehicle_t *v, char *master, size_t mn, char *versioned, size_t vn) {
	const char *m = "ArduCopter", *ver = "Copter";
	switch (v->mav_type) {
	case MAV_TYPE_FIXED_WING:
	case MAV_TYPE_VTOL_TAILSITTER_DUOROTOR:
	case MAV_TYPE_VTOL_TAILSITTER_QUADROTOR:
	case MAV_TYPE_VTOL_TILTROTOR:
	case MAV_TYPE_VTOL_FIXEDROTOR:
	case MAV_TYPE_VTOL_TAILSITTER:
	case MAV_TYPE_VTOL_TILTWING:
	case MAV_TYPE_VTOL_RESERVED5:
		m	= "ArduPlane";
		ver = "Plane";
		break;
	case MAV_TYPE_GROUND_ROVER:
	case MAV_TYPE_SURFACE_BOAT:
		m	= "Rover";
		ver = "Rover";
		break;
	case MAV_TYPE_SUBMARINE:
		m	= "ArduSub";
		ver = "Sub";
		break;
	case MAV_TYPE_ANTENNA_TRACKER:
		m	= "AntennaTracker";
		ver = "Tracker";
		break;
	case MAV_TYPE_AIRSHIP:
		m	= "Blimp";
		ver = "";
		break;
	case MAV_TYPE_HELICOPTER:
		m	= "Heli";
		ver = "";
		break;
	default:
		break;
	}
	snprintf(master, mn, "%s", m);
	snprintf(versioned, vn, "%s", ver);
}
