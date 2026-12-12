/* Parameter files, as Mission Planner and QGroundControl write them.
 *
 * Mission Planner (.param): "NAME,VALUE" per line, '#' comments.
 * QGroundControl (.params): "# ..." header, then tab separated
 *   "Vehicle-Id Component-Id Name Value Type" (Type: MAV_PARAM_TYPE).
 *
 * Loading takes either, line by line: 5 fields with numeric ids and type are
 * QGC, otherwise the first two fields (comma, space or tab separated) are the
 * name and the value, like Mission Planner, MAVProxy and ArduPilot's own
 * .parm files. Values are written so that they read back as the same float32. */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "params.h"

typedef enum { PF_AUTO = 0, PF_MP, PF_QGC } pf_format_t;

/* "mp" / "qgc" */
bool pf_format_parse(const char *s, pf_format_t *out);
/* .param / .parm: PF_MP, .params: PF_QGC, anything else (and "-"): PF_AUTO */
pf_format_t pf_format_from_path(const char *path);

/* What the headers say about the vehicle (NULL strings: not written). */
typedef struct pf_meta {
	const char *note; /* Mission Planner "#NOTE:" line */
	unsigned sysid, compid;
	const char *stack, *vehicle, *version, *saved; /* QGC header lines */
} pf_meta_t;

/* Writes the parameters that have a value, sorted by name, to path ("-":
 * stdout) through a temporary file. Returns how many, -1 on error. */
int paramfile_save(const paramset_t *ps, const char *path, pf_format_t fmt, const pf_meta_t *m, char *err, size_t errlen);

typedef struct pf_entry {
	char name[PARAM_NAME_LEN + 1];
	double value;
	int sysid, compid; /* -1: not in the file (Mission Planner format) */
	int type;		   /* MAV_PARAM_TYPE, -1: not in the file */
} pf_entry_t;

/* Every parameter line in file order ("-": stdin), duplicates included.
 * Returns a malloc'd array (caller frees) and count, or NULL on error. *bad:
 * lines that are neither comments nor parameters. */
pf_entry_t *paramfile_load(const char *path, int *count, int *bad, char *err, size_t errlen);

/* Counters and calibration the vehicle keeps for itself: Mission Planner
 * does not load them from a file, neither do we. */
bool paramfile_skipped_name(const char *name);
