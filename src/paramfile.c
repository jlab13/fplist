#include "paramfile.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "util.h"

bool pf_format_parse(const char *s, pf_format_t *out) {
	if (strcasecmp(s, "mp") == 0)
		*out = PF_MP;
	else if (strcasecmp(s, "qgc") == 0)
		*out = PF_QGC;
	else
		return false;
	return true;
}

pf_format_t pf_format_from_path(const char *path) {
	const char *slash = strrchr(path, '/');
	const char *dot	  = strrchr(slash ? slash + 1 : path, '.');
	if (!dot)
		return PF_AUTO;
	if (strcasecmp(dot, ".param") == 0 || strcasecmp(dot, ".parm") == 0)
		return PF_MP;
	if (strcasecmp(dot, ".params") == 0)
		return PF_QGC;
	return PF_AUTO;
}

static int cmp_idx(const void *a, const void *b, void *ctx) {
	const paramset_t *ps = ctx;
	return strcmp(ps->v[*(const int *)a].name, ps->v[*(const int *)b].name);
}

static void write_params(FILE *f, const paramset_t *ps, const int *idx, int n, pf_format_t fmt, const pf_meta_t *m) {
	if (fmt == PF_QGC) {
		fprintf(f, "# Onboard parameters for Vehicle %u\n#\n", m->sysid);
		if (m->stack)
			fprintf(f, "# Stack: %s\n", m->stack);
		if (m->vehicle)
			fprintf(f, "# Vehicle: %s\n", m->vehicle);
		if (m->version)
			fprintf(f, "# Version: %s\n", m->version);
		if (m->saved)
			fprintf(f, "# %s\n", m->saved);
		fputs("#\n# Vehicle-Id Component-Id Name Value Type\n", f);
	} else if (m->note && *m->note) {
		fprintf(f, "#NOTE: %s\n", m->note);
	}
	for (int k = 0; k < n; k++) {
		const param_t *p = &ps->v[idx[k]];
		char val[48];
		fmt_number_exact(p->value, param_type_is_int(p->type), val, sizeof val);
		if (fmt == PF_QGC)
			fprintf(f, "%u\t%u\t%s\t%s\t%u\n", m->sysid, m->compid, p->name, val, p->type);
		else
			fprintf(f, "%s,%s\n", p->name, val);
	}
}

int paramfile_save(const paramset_t *ps, const char *path, pf_format_t fmt, const pf_meta_t *m, char *err, size_t errlen) {
	int *idx = xmalloc((size_t)MAX(ps->n, 1) * sizeof *idx);
	int n	 = 0;
	for (int i = 0; i < ps->n; i++)
		if (ps->v[i].have_value)
			idx[n++] = i;
	sort_r(idx, (size_t)n, sizeof *idx, cmp_idx, (void *)ps);

	if (strcmp(path, "-") == 0) {
		write_params(stdout, ps, idx, n, fmt, m);
		free(idx);
		if (fflush(stdout) != 0 || ferror(stdout)) {
			snprintf(err, errlen, "stdout: %s", strerror(errno));
			return -1;
		}
		return n;
	}

	char tmp[1100];
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		snprintf(err, errlen, "%s: %s", path, strerror(errno));
		free(idx);
		return -1;
	}
	write_params(f, ps, idx, n, fmt, m);
	free(idx);
	bool ok = !ferror(f);
	if (fclose(f) != 0)
		ok = false;
	if (!ok || rename(tmp, path) != 0) {
		snprintf(err, errlen, "%s: %s", path, strerror(errno ? errno : EIO));
		unlink(tmp);
		return -1;
	}
	return n;
}

static bool valid_name(const char *s) {
	size_t n = strlen(s);
	if (n == 0 || n > PARAM_NAME_LEN || !isalpha((unsigned char)s[0]))
		return false;
	for (size_t i = 0; i < n; i++)
		if (!(isalnum((unsigned char)s[i]) || s[i] == '_'))
			return false;
	return true;
}

/* a whole number in [0, max] */
static bool parse_uint(const char *s, int max, int *out) {
	char *end;
	errno  = 0;
	long v = strtol(s, &end, 10);
	if (!isdigit((unsigned char)*s) || *end || errno || v > max)
		return false;
	*out = (int)v;
	return true;
}

pf_entry_t *paramfile_load(const char *path, int *count, int *bad, char *err, size_t errlen) {
	bool std = strcmp(path, "-") == 0;
	FILE *f	 = std ? stdin : fopen(path, "r");
	if (!f) {
		snprintf(err, errlen, "%s: %s", path, strerror(errno));
		return NULL;
	}
	int cap = 256, n = 0;
	*bad			= 0;
	pf_entry_t *out = xmalloc((size_t)cap * sizeof *out);
	char *line		= NULL;
	size_t lcap		= 0;
	bool first		= true;
	while (getline(&line, &lcap, f) >= 0) {
		char *s = line;
		if (first && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
			s += 3; /* UTF-8 BOM */
		first = false;
		s	  = str_trim(s);
		if (!*s || *s == '#')
			continue;
		char *tok[6];
		int nt	   = 0;
		char *save = NULL;
		for (char *t = strtok_r(s, ",\t ", &save); t && nt < 6; t = strtok_r(NULL, ",\t ", &save))
			tok[nt++] = t;
		pf_entry_t e	 = {.sysid = -1, .compid = -1, .type = -1};
		const char *name = NULL, *val = NULL;
		if (nt == 5 && parse_uint(tok[0], 255, &e.sysid) && parse_uint(tok[1], 255, &e.compid) && parse_uint(tok[4], 255, &e.type)) {
			name = tok[2];
			val	 = tok[3];
		} else if (nt >= 2) {
			e.sysid = e.compid = e.type = -1;
			name						= tok[0];
			val							= tok[1];
		}
		char *end = NULL;
		e.value	  = val ? strtod(val, &end) : 0;
		if (!name || !valid_name(name) || end == val || (end && *end) || !isfinite(e.value)) {
			(*bad)++;
			continue;
		}
		xstrlcpy(e.name, name, sizeof e.name);
		if (n == cap) {
			cap *= 2;
			out = xrealloc(out, (size_t)cap * sizeof *out);
		}
		out[n++] = e;
	}
	bool rerr = ferror(f);
	free(line);
	if (!std)
		fclose(f);
	if (rerr) {
		snprintf(err, errlen, "%s: %s", path, strerror(EIO));
		free(out);
		return NULL;
	}
	if (n == 0) {
		snprintf(err, errlen, "%s: no parameters found (%d unparsable lines)", path, *bad);
		free(out);
		return NULL;
	}
	*count = n;
	return out;
}

bool paramfile_skipped_name(const char *name) {
	static const char *const skip[] = {
			"SYSID_SW_MREV",
			"WP_TOTAL",
			"CMD_TOTAL",
			"FENCE_TOTAL",
			"SYS_NUM_RESETS",
			"ARSPD_OFFSET",
			"GND_ABS_PRESS",
			"GND_TEMP",
			"BARO1_GND_PRESS",
			"BARO2_GND_PRESS",
			"BARO3_GND_PRESS",
			"BARO_GND_TEMP",
			"CMD_INDEX",
			"LOG_LASTFILE",
			"FORMAT_VERSION",
	};
	for (size_t i = 0; i < sizeof skip / sizeof *skip; i++)
		if (strcmp(name, skip[i]) == 0)
			return true;
	return false;
}
