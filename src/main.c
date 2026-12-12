/* fpl (Full Parameter List) - terminal parameter editor for ArduPilot and PX4 over MAVLink. */
#include <getopt.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "detect.h"
#include "i18n.h"
#include "metafetch.h"
#include "util.h"

static void usage(FILE *f) {
	fputs(_("Usage: fpl [options] [CONNECTION]\n"
			"\n"
			"Full Parameter List: terminal parameter editor for ArduPilot and PX4 (MAVLink).\n"
			"Without CONNECTION the vehicle is auto-detected like QGroundControl does:\n"
			"USB flight controllers / SiK radios, UDP :14550 and TCP 127.0.0.1:5760 (SITL).\n"),
			f);
	fputs("\n", f);
	fputs(_("CONNECTION:\n"
			"  /dev/ttyACM0[:BAUD]        serial port (also serial:/dev/ttyUSB0:57600)\n"
			"  udp:[HOST:]PORT            listen for UDP (e.g. udp:14550)\n"
			"  udpout:HOST:PORT           send UDP to HOST:PORT (e.g. udpout:192.168.4.1:14550)\n"
			"  tcp:[HOST:]PORT            TCP client (e.g. tcp:127.0.0.1:5760)\n"),
			f);
	fputs("\n", f);
	fputs(_("Options:\n"
			"  -b, --baud N          serial baud rate (default 115200)\n"
			"  -s, --sysid N         only talk to this vehicle system id\n"
			"      --gcs-sysid N     our MAVLink system id (default 255)\n"
			"      --no-serial       auto-detect: do not probe serial ports\n"
			"      --no-udp          auto-detect: do not listen on UDP\n"
			"      --no-tcp          auto-detect: do not probe TCP (SITL)\n"
			"      --udp-port N      auto-detect UDP port (default 14550)\n"
			"      --tcp-port N      auto-detect TCP port (default 5760)\n"
			"  -m, --meta FILE       parameter metadata (apm.pdef.xml or PX4 .json)\n"
			"      --offline         never download metadata, use cache only\n"
			"      --no-ftp          ArduPilot: don't download parameters via MAVFTP\n"
			"                        (slower PARAM_REQUEST_LIST, no default values)\n"
			"      --meta-lang LANG  PX4 metadata translation, e.g. uk_UA; en = none\n"
			"                        (default: from LANGUAGE / LC_MESSAGES)\n"
			"  -d, --dump            no UI: download parameters, print TSV to stdout, exit\n"
			"      --save FILE       no UI: download parameters, write them to FILE (- for\n"
			"                        stdout), exit\n"
			"      --format mp|qgc   with --save: Mission Planner or QGroundControl format\n"
			"                        (default: .param mp, .params qgc, otherwise mp for\n"
			"                        ArduPilot and qgc for PX4; Mission Planner does not\n"
			"                        read qgc)\n"
			"      --load FILE       no UI: write the parameters of FILE (either format,\n"
			"                        - for stdin), print TSV of what the vehicle confirmed\n"
			"      --set NAME=VALUE  no UI: write a parameter (can be repeated, wins over\n"
			"                        --load), print TSV of what the vehicle confirmed, exit\n"
			"                        (0: all confirmed)\n"
			"      --dry-run         with --load, --set: only print what would change\n"
			"      --reboot          with --load, --set: reboot the flight controller when a\n"
			"                        written parameter needs it (unless armed), check the\n"
			"                        values, then write what the file has and the vehicle\n"
			"                        had not before (new hardware turned on)\n"
			"      --reset[=MODE]    no UI: reset the parameters to their defaults and\n"
			"                        reboot; after --dump / --save, before --load / --set.\n"
			"                        MODE params (default; PX4: the airframe too), full\n"
			"                        (ArduPilot: missions too; PX4: flight time too),\n"
			"                        keep-airframe (PX4: airframe and calibration stay)\n"
			"  -t, --timeout SEC     with --dump, --save, --load, --set: give up after SEC\n"
			"                        seconds (default 90)\n"
			"  -l, --list            list serial ports and how they are classified\n"
			"      --log FILE        write a debug log\n"
			"  -V, --version         print version\n"
			"  -h, --help            this help\n"),
			f);
}

static int list_ports(void) {
	serial_port_info_t p[DETECT_MAX];
	int n = serial_enumerate(p, DETECT_MAX);
	if (n == 0)
		fputs(_("No USB serial ports found.\n"), stdout);
	for (int i = 0; i < n; i++) {
		int baud;
		bool bl;
		char what[160];
		cand_kind_t k	 = serial_classify(&p[i], &baud, &bl, what, sizeof what);
		const char *kind = k == CAND_SERIAL_FC ? _("flight controller") : k == CAND_SERIAL_RADIO ? _("telemetry radio") : _("other");
		/* pad by display width: translated kinds are not ASCII */
		printf("%-16s %s%*s %6d  %s%s\n", p[i].dev, kind, MAX(0, 18 - utf8_width(kind)), "", baud, what, bl ? _("  (bootloader)") : "");
	}
	return 0;
}

static int parse_int(const char *s, int lo, int hi, const char *what) {
	char *end;
	long v = strtol(s, &end, 10);
	if (end == s || *end || v < lo || v > hi) {
		/* TRANSLATORS: first %s is what was expected (baud rate, port, ...) */
		fprintf(stderr, _("fpl: invalid %s '%s'\n"), what, s);
		exit(2);
	}
	return (int)v;
}

int main(int argc, char **argv) {
	setlocale(LC_ALL, "");
	/* UTF-8 for the terminal, but numbers are always "1.5": parameter files,
	 * metadata and MAVLink tools all use the C decimal point. */
	setlocale(LC_NUMERIC, "C");
	i18n_init();

	static app_t app; /* large (link buffers): keep off the stack */
	app_opts_t *o = &app.opt;
	o->baud		  = 115200;
	o->serial = o->udp = o->tcp = true;
	o->udp_port					= 14550;
	o->tcp_port					= 5760;
	o->target_sysid				= -1;
	o->gcs_sysid				= 255;
	o->gcs_compid				= MAV_COMP_ID_MISSIONPLANNER;
	o->dump_timeout				= 90;
	snprintf(o->meta_lang, sizeof o->meta_lang, "auto");

	enum {
		O_GCS = 1000,
		O_NOSER,
		O_NOUDP,
		O_NOTCP,
		O_UDPP,
		O_TCPP,
		O_OFFLINE,
		O_LOG,
		O_MLANG,
		O_NOFTP,
		O_SET,
		O_SAVE,
		O_LOAD,
		O_FORMAT,
		O_DRY,
		O_REBOOT,
		O_RESET
	};
	static const struct option lo[] = {
			{"baud",	  required_argument, 0, 'b'		 },
			{"sysid",	  required_argument, 0, 's'		 },
			{"gcs-sysid", required_argument, 0, O_GCS	 },
			{"no-serial", no_argument,		 0, O_NOSER	 },
			{"no-udp",	  no_argument,		 0, O_NOUDP	 },
			{"no-tcp",	  no_argument,		 0, O_NOTCP	 },
			{"udp-port",  required_argument, 0, O_UDPP	 },
			{"tcp-port",  required_argument, 0, O_TCPP	 },
			{"meta",	  required_argument, 0, 'm'		 },
			{"offline",	  no_argument,		 0, O_OFFLINE},
			{"meta-lang", required_argument, 0, O_MLANG	 },
			{"no-ftp",	  no_argument,		 0, O_NOFTP	 },
			{"dump",	  no_argument,		 0, 'd'		 },
			{"set",		  required_argument, 0, O_SET	 },
			{"save",	  required_argument, 0, O_SAVE	 },
			{"load",	  required_argument, 0, O_LOAD	 },
			{"format",	  required_argument, 0, O_FORMAT },
			{"dry-run",	  no_argument,		 0, O_DRY	 },
			{"reboot",	  no_argument,		 0, O_REBOOT },
			{"reset",	  optional_argument, 0, O_RESET	 },
			{"timeout",	  required_argument, 0, 't'		 },
			{"list",	  no_argument,		 0, 'l'		 },
			{"log",		  required_argument, 0, O_LOG	 },
			{"version",	  no_argument,		 0, 'V'		 },
			{"help",	  no_argument,		 0, 'h'		 },
			{0,			  0,				 0, 0		 },
	};
	int c;
	const char *log_path = NULL, *load_path = NULL;
	while ((c = getopt_long(argc, argv, "b:s:m:dt:lVh", lo, NULL)) != -1) {
		switch (c) {
		case 'b':
			o->baud = parse_int(optarg, 1200, 4000000, _("baud rate"));
			break;
		case 's':
			o->target_sysid = parse_int(optarg, 1, 255, _("system id"));
			break;
		case O_GCS:
			o->gcs_sysid = (uint8_t)parse_int(optarg, 1, 255, _("system id"));
			break;
		case O_NOSER:
			o->serial = false;
			break;
		case O_NOUDP:
			o->udp = false;
			break;
		case O_NOTCP:
			o->tcp = false;
			break;
		case O_UDPP:
			o->udp_port = parse_int(optarg, 1, 65535, _("port"));
			break;
		case O_TCPP:
			o->tcp_port = parse_int(optarg, 1, 65535, _("port"));
			break;
		case 'm':
			path_expand_home(optarg, o->meta_path, sizeof o->meta_path);
			break;
		case O_OFFLINE:
			o->offline = true;
			break;
		case O_NOFTP:
			o->no_ftp = true;
			break;
		case O_MLANG:
			/* "en" / "none" disable metadata translations */
			snprintf(o->meta_lang, sizeof o->meta_lang, "%s", strcmp(optarg, "en") == 0 || strcmp(optarg, "none") == 0 ? "" : optarg);
			break;
		case 'd':
			o->dump = true;
			break;
		case O_SET: {
			const char *eq = strchr(optarg, '=');
			char *end	   = NULL;
			double val	   = eq ? strtod(eq + 1, &end) : 0;
			if (!eq || eq == optarg || eq - optarg > 16 || end == eq + 1 || *end || !isfinite(val)) {
				fprintf(stderr, _("fpl: invalid %s '%s'\n"), "--set NAME=VALUE", optarg);
				return 2;
			}
			o->sets			   = xrealloc(o->sets, (size_t)(o->nsets + 1) * sizeof *o->sets);
			struct app_set *st = &o->sets[o->nsets++];
			memset(st, 0, sizeof *st);
			memcpy(st->name, optarg, (size_t)(eq - optarg));
			st->value = val;
			st->sysid = st->compid = -1;
			break;
		}
		case O_SAVE:
			if (!*optarg) {
				fprintf(stderr, _("fpl: invalid %s '%s'\n"), "--save FILE", optarg);
				return 2;
			}
			if (strcmp(optarg, "-") == 0)
				snprintf(o->save_path, sizeof o->save_path, "-");
			else
				path_expand_home(optarg, o->save_path, sizeof o->save_path);
			break;
		case O_LOAD:
			if (!*optarg) {
				fprintf(stderr, _("fpl: invalid %s '%s'\n"), "--load FILE", optarg);
				return 2;
			}
			if (load_path) {
				fputs(_("fpl: --load can be given once\n"), stderr);
				return 2;
			}
			load_path = optarg;
			break;
		case O_FORMAT:
			if (!pf_format_parse(optarg, &o->save_format)) {
				fprintf(stderr, _("fpl: invalid %s '%s'\n"), "--format mp|qgc", optarg);
				return 2;
			}
			break;
		case O_DRY:
			o->dry_run = true;
			break;
		case O_REBOOT:
			o->reboot = true;
			break;
		case O_RESET:
			o->reset = true;
			if (!optarg || strcmp(optarg, "params") == 0) {
				o->reset_mode = RESET_PARAMS;
			} else if (strcmp(optarg, "full") == 0) {
				o->reset_mode = RESET_FULL;
			} else if (strcmp(optarg, "keep-airframe") == 0) {
				o->reset_mode = RESET_KEEP_AIRFRAME;
			} else {
				fprintf(stderr, _("fpl: invalid %s '%s'\n"), "--reset=params|full|keep-airframe", optarg);
				return 2;
			}
			break;
		case 't':
			o->dump_timeout = parse_int(optarg, 1, 86400, _("timeout"));
			break;
		case 'l':
			return list_ports();
		case O_LOG:
			log_path = optarg;
			break;
		case 'V':
			printf("fpl (Full Parameter List) %s\n", FPL_VERSION);
			return 0;
		case 'h':
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 2;
		}
	}
	if (optind < argc) {
		char err[256];
		if (!link_spec_parse(argv[optind], o->baud, &o->forced_spec, err, sizeof err)) {
			fprintf(stderr, "fpl: %s\n", err);
			return 2;
		}
		o->forced = true;
		if (optind + 1 < argc) {
			fputs(_("fpl: only one connection can be given\n"), stderr);
			return 2;
		}
	}
	/* with --reset in between, a copy before and a load after go together */
	if (o->reset ? o->dump && o->save_path[0] : (o->dump + !!o->save_path[0] + (load_path || o->nsets)) > 1) {
		fputs(_("fpl: --dump, --save and --load/--set cannot be used together\n"), stderr);
		return 2;
	}
	if (o->save_format != PF_AUTO && !o->save_path[0]) {
		fputs(_("fpl: --format only works with --save (--load reads either format)\n"), stderr);
		return 2;
	}
	if (o->dry_run && !load_path && !o->nsets) {
		fputs(_("fpl: --dry-run only works with --load or --set\n"), stderr);
		return 2;
	}
	if (o->reset && o->dry_run) {
		fputs(_("fpl: --reset can't be a --dry-run\n"), stderr);
		return 2;
	}
	if (o->reboot && ((!load_path && !o->nsets) || o->dry_run)) {
		fputs(_("fpl: --reboot only works with --load or --set, without --dry-run\n"), stderr);
		return 2;
	}
	if (load_path) {
		char path[1024], err[1200];
		if (strcmp(load_path, "-") == 0)
			snprintf(path, sizeof path, "-");
		else
			path_expand_home(load_path, path, sizeof path);
		if (!app_opts_add_file(o, path, err, sizeof err)) {
			fprintf(stderr, "fpl: %s\n", err);
			return 1;
		}
	}
	if (!o->forced && !o->serial && !o->udp && !o->tcp) {
		fputs(_("fpl: nothing to connect to (all auto-detect sources disabled)\n"), stderr);
		return 2;
	}
	if (log_path && !log_open(log_path)) {
		perror(log_path);
		return 1;
	}
	LOG("fpl %s starting", FPL_VERSION);

	metafetch_global_init();
	int rc = app_run(&app);
	metafetch_global_cleanup();
	log_close();
	return rc;
}
