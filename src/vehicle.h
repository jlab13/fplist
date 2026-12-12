/* A connected vehicle: heartbeat bookkeeping, AUTOPILOT_VERSION, and the
 * MAVLink parameter protocol (download with gap filling, writes with retry).
 * Mirrors what QGroundControl's ParameterManager and Mission Planner do. */
#pragma once

#include <poll.h>
#include <stdbool.h>
#include <stdint.h>

#include "ftp.h"
#include "link.h"
#include "params.h"

typedef enum { VFW_ARDUPILOT, VFW_PX4, VFW_OTHER } vehicle_fw_t;

typedef enum {
	PDL_IDLE,
	PDL_FTP,	 /* MAVFTP @PARAM/param.pck (ArduPilot) */
	PDL_LISTING, /* PARAM_REQUEST_LIST sent, streaming / filling gaps */
	PDL_DONE,
	PDL_FAILED,
} pdl_state_t;

/* Reboot of the autopilot (MAV_CMD_PREFLIGHT_REBOOT_SHUTDOWN) */
typedef enum {
	RB_IDLE,
	RB_STORE,  /* a parameter was just written: waiting for it to reach flash */
	RB_SENT,   /* command sent, waiting for its COMMAND_ACK */
	RB_DOWN,   /* accepted: waiting for the vehicle to go away and come back */
	RB_SETTLE, /* it talks again: waiting until it finished starting up */
} reboot_state_t;

/* Reset of the parameters to their defaults (then a reboot) */
typedef enum {
	RESET_PARAMS,		 /* the parameters (ArduPilot: missions stay; PX4: but the flight time) */
	RESET_FULL,			 /* ArduPilot: all storage, missions too (FORMAT_VERSION 0); PX4: all */
	RESET_KEEP_AIRFRAME, /* PX4 only: the airframe's defaults, airframe and calibration stay */
} reset_mode_t;

typedef enum {
	RS_IDLE,
	RS_CMD,	  /* MAV_CMD_PREFLIGHT_STORAGE sent, waiting for its COMMAND_ACK */
	RS_WRITE, /* FORMAT_VERSION / SYS_AUTOCONFIG being written */
} reset_state_t;

typedef void (*vehicle_msg_fn)(void *ctx, int level, const char *text);

enum { MSG_INFO = 0, MSG_OK, MSG_WARN, MSG_ERR };

typedef struct vehicle {
	link_t link;
	link_spec_t spec; /* for reconnects */
	bool link_up;
	bool reconnecting; /* link re-opened, waiting for the vehicle to talk */
	double next_reconnect;

	uint8_t gcs_sysid, gcs_compid;
	uint8_t sysid, compid;

	/* last heartbeat */
	uint8_t mav_type, autopilot, base_mode, system_status;
	uint32_t custom_mode;
	double last_hb_rx, last_hb_tx;
	bool mavlink1;
	bool hb_lost; /* already reported */

	/* AUTOPILOT_VERSION */
	bool have_version;
	uint64_t capabilities;
	uint32_t flight_sw_version;
	int version_tries;
	double version_next;

	vehicle_fw_t fw;
	param_enc_t enc;

	paramset_t *ps;
	pdl_state_t pdl;
	double pdl_started, pdl_last_rx, pdl_next_action;
	int pdl_list_tries;
	int pdl_stall_rounds;
	int pdl_last_count;
	double pdl_duration;
	int gap_req[64]; /* indices asked for in the current gap-fill batch */
	int gap_n;

	/* MAVFTP parameter download (ArduPilot), with defaults */
	ftp_t ftp;
	bool ftp_disabled; /* failed before: use PARAM_REQUEST_LIST */
	bool via_ftp;	   /* last complete download came over MAVFTP */

	/* write session statistics */
	bool w_active; /* a write is being done: report it when it ends */

	/* reboot */
	reboot_state_t rb;
	double rb_at;		   /* when the current reboot state began */
	bool rb_went_down;	   /* link or heartbeat lost since the command */
	double last_param_set; /* when the last PARAM_SET was sent */
	/* reset */
	reset_state_t rs;
	reset_mode_t rs_mode;
	double rs_at;
	int rs_tries;
	int rs_idx;				   /* RS_WRITE: the parameter written */
	int rs_result;			   /* 1: done, the reboot follows; -1: failed; 0: none yet */
	bool rs_erase;			   /* the reboot after it erases all the storage (ArduPilot full) */
	double storage_busy_until; /* after that erase: no reboot before this */
	bool rb_warned;			   /* "has not come back" reported */
	double rb_ready_at;		   /* RB_SETTLE: heartbeat out of MAV_STATE_BOOT, 0 not yet */
	bool starting;			   /* RB_SETTLE of a vehicle found while it starts up, not rebooted */

	char statustext[160];
	uint8_t statustext_sev;
	double statustext_time;

	vehicle_msg_fn on_msg;
	void *on_msg_ctx;
} vehicle_t;

/* Takes ownership of an already-open link (from the detector). */
void vehicle_init(vehicle_t *v, link_t *link, const mavlink_message_t *hb, uint8_t gcs_sysid, uint8_t gcs_compid, paramset_t *ps,
		vehicle_msg_fn fn, void *ctx);
void vehicle_close(vehicle_t *v);

/* poll() integration */
int vehicle_pollfd(vehicle_t *v, struct pollfd *pfd);
void vehicle_service(vehicle_t *v, short revents);
void vehicle_tick(vehicle_t *v, double now);

bool vehicle_alive(const vehicle_t *v, double now);
bool vehicle_armed(const vehicle_t *v);

/* Reboot the autopilot: sends the command (5 s after the last PARAM_SET at
 * the earliest, for the firmware to store it), then follows the vehicle until
 * it is back and downloads the parameters again. The caller checks first that
 * it is connected, disarmed and not writing. */
void vehicle_reboot(vehicle_t *v);
bool vehicle_rebooting(const vehicle_t *v);
/* The first download: when the vehicle has finished starting up (it was just
 * powered on: ArduPilot still registers its parameters then). */
void vehicle_start(vehicle_t *v);
/* Reset the parameters to their defaults, then reboot (and download them
 * again). The caller checks first as for vehicle_reboot() and clears the
 * edits. false: this firmware can't (said why). rs_result tells the outcome. */
bool vehicle_reset(vehicle_t *v, reset_mode_t mode);
bool vehicle_resetting(const vehicle_t *v);
/* After a full reset of ArduPilot it is still rewriting its storage: writes
 * wait. Seconds left, 0: not busy. */
double vehicle_storage_busy(const vehicle_t *v, double now);
bool vehicle_starting(const vehicle_t *v);

/* Parameter operations */
void vehicle_request_params(vehicle_t *v);
/* Queue all pending edits for writing. Returns number queued. */
int vehicle_write_pending(vehicle_t *v);
int vehicle_writes_in_flight(const vehicle_t *v);

/* Descriptions */
const char *vehicle_fw_name(const vehicle_t *v);
const char *vehicle_type_name(uint8_t mav_type);
void vehicle_version_string(const vehicle_t *v, char *out, size_t n);
/* Metadata catalog names for ArduPilot ("ArduCopter"/"Copter" ...). */
void vehicle_apm_catalog(const vehicle_t *v, char *master, size_t mn, char *versioned, size_t vn);
