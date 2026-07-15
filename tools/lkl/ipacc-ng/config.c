// SPDX-License-Identifier: GPL-2.0+
/*
 * ipacc-ng transparent gateway - configuration management
 *
 * Parses command-line arguments and configuration files for the
 * SCPS-TP transparent gateway. Command-line arguments take
 * precedence over configuration file values, which in turn
 * override built-in defaults.
 *
 * Copyright (C) 2025
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <ctype.h>
#include <errno.h>
#include <arpa/inet.h>

#include "config.h"
#include "log.h"

/* Command-line option IDs (must be > 255 to not conflict with short opts) */
enum {
	OPT_LAN = 256,
	OPT_WAN,
	OPT_WAN_BANDWIDTH,
	OPT_WAN_RTT,
	OPT_MAX_SESSIONS,
	OPT_CC_ALGO,
	OPT_CONNECT_TIMEOUT,
	OPT_KEEPALIVE_TIMEOUT,
	OPT_WAN_MTU,
	OPT_IO_MODE,
	OPT_LKL_MEMORY,
	OPT_SCPS_TP,
	OPT_PACING_BURST,
	OPT_MAX_NON_TCP_PCT,
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	OPT_FORWARD_ONLY,
#endif
	OPT_LOG_LEVEL,
	OPT_LOG_FILE,
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	OPT_TEST_MODE,
	OPT_WAN_FD,
#endif
	OPT_CONFIG,
};

static struct option long_options[] = {
	{"lan",               required_argument, 0, OPT_LAN},
	{"wan",               required_argument, 0, OPT_WAN},
	{"wan-bandwidth",     required_argument, 0, OPT_WAN_BANDWIDTH},
	{"wan-rtt",           required_argument, 0, OPT_WAN_RTT},
	{"max-tcp-connections", required_argument, 0, OPT_MAX_SESSIONS},
	{"max-sessions",       required_argument, 0, OPT_MAX_SESSIONS},
	{"cc-algo",           required_argument, 0, OPT_CC_ALGO},
	{"connect-timeout",   required_argument, 0, OPT_CONNECT_TIMEOUT},
	{"keepalive-timeout", required_argument, 0, OPT_KEEPALIVE_TIMEOUT},
	{"wan-mtu",           required_argument, 0, OPT_WAN_MTU},
	{"io-mode",           required_argument, 0, OPT_IO_MODE},
	{"lkl-memory",        required_argument, 0, OPT_LKL_MEMORY},
	{"scps-tp",           required_argument, 0, OPT_SCPS_TP},
	{"pacing-burst",     required_argument, 0, OPT_PACING_BURST},
	{"max-non-tcp-pct",  required_argument, 0, OPT_MAX_NON_TCP_PCT},
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	{"forward-only",     no_argument,       0, OPT_FORWARD_ONLY},
#endif
	{"log-level",         required_argument, 0, OPT_LOG_LEVEL},
	{"log-file",          required_argument, 0, OPT_LOG_FILE},
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	{"test-mode",         no_argument,       0, OPT_TEST_MODE},
	{"wan-fd",            required_argument, 0, OPT_WAN_FD},
#endif
	{"config",            required_argument, 0, OPT_CONFIG},
	{"help",              no_argument,       0, 'h'},
	{0, 0, 0, 0}
};

/* Safe integer parser: returns 0 on success, -1 on parse error or overflow */
static int parse_int(const char *str, int *out)
{
	char *end;

	errno = 0;
	*out = (int)strtol(str, &end, 10);
	if (*end != '\0' || errno == ERANGE)
		return -1;
	return 0;
}

/* Safe float parser: returns 0 on success, -1 on parse error */
static int parse_double(const char *str, double *out)
{
	char *end;

	errno = 0;
	*out = strtod(str, &end);
	if (*end != '\0' || errno == ERANGE)
		return -1;
	return 0;
}

/* Trim leading and trailing whitespace from a string in place */
static char *trim(char *str)
{
	char *end;

	while (isspace((unsigned char)*str))
		str++;
	if (*str == '\0')
		return str;

	end = str + strlen(str) - 1;
	while (end > str && isspace((unsigned char)*end))
		end--;
	*(end + 1) = '\0';

	return str;
}

/* Convert a string log level name to its numeric constant */
static int parse_log_level(const char *str)
{
	if (!strcmp(str, "trace"))
		return LOG_TRACE;
	if (!strcmp(str, "debug"))
		return LOG_DEBUG;
	if (!strcmp(str, "info"))
		return LOG_INFO;
	if (!strcmp(str, "warn"))
		return LOG_WARN;
	if (!strcmp(str, "err"))
		return LOG_ERR;
	return -1;
}

/* Convert a string I/O mode name to its numeric constant */
static int parse_io_mode(const char *str)
{
	if (!strcmp(str, "netmap"))
		return 0;
	if (!strcmp(str, "rawsock"))
		return 1;
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	if (!strcmp(str, "fd"))
		return 2;
#endif
	return -1;
}

/* Parse MAC address string "aa:bb:cc:dd:ee:ff" into 6-byte array */
static int parse_mac(const char *str, uint8_t mac[6])
{
	unsigned int m[6];
	int i;

	if (sscanf(str, "%x:%x:%x:%x:%x:%x",
		   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
		return -1;
	for (i = 0; i < 6; i++) {
		if (m[i] > 0xff)
			return -1;
		mac[i] = (uint8_t)m[i];
	}
	return 0;
}

/* Parse IPv4 address string "a.b.c.d" into uint32_t (network byte order) */
static int parse_ip4(const char *str, uint32_t *ip)
{
	struct in_addr addr;

	if (inet_pton(AF_INET, str, &addr) != 1)
		return -1;
	*ip = addr.s_addr;
	return 0;
}

/* Set all configuration fields to their built-in defaults */
static void set_defaults(struct ipacc_cfg *cfg)
{
	memset(cfg, 0, sizeof(*cfg));

	/* TCP defaults */
	cfg->tcp.max_sessions = 256;
	strncpy(cfg->tcp.cc_algo, "bbr", sizeof(cfg->tcp.cc_algo) - 1);
	cfg->tcp.connect_timeout_ms = 30000;
	cfg->tcp.half_close_timeout_ms = 0;
	cfg->tcp.keepalive_idle = 60;
	cfg->tcp.keepalive_intvl = 10;
	cfg->tcp.keepalive_probes = 5;
	cfg->tcp.scps_tp = 1;

	/* Network defaults */
	cfg->net.wan_mtu = 1500;
	cfg->net.io_mode = 0;	/* netmap */

	/* LKL defaults */
	cfg->lkl_memory_mb = 0;	/* 0 = auto-calculate from BDP and max_sessions */

	/* Logging defaults */
	cfg->log.level = LOG_INFO;
	cfg->log.dedup_level = LOG_INFO;	/* dedup TRACE, DEBUG, INFO;
					   WARN and ERR always emitted */
	cfg->log.path[0] = '\0';	/* stderr */

	/* Qdisc defaults */
	cfg->qdisc.pacing_burst = 131072;	/* 128 KB HTB burst */
	cfg->qdisc.max_non_tcp_pct = 10;	/* 10% max non-TCP share */

	/* Other defaults */
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	cfg->forward_only = 0;
#endif
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	cfg->test_mode = 0;
	cfg->net.wan_fd = -1;
#endif
	strncpy(cfg->config_file, "./ipacc-ng.conf",
		sizeof(cfg->config_file) - 1);
}

/**
 * ipacc_cfg_load_file - Load configuration from a key=value file
 * @cfg:  Configuration structure to populate
 * @path: Path to the configuration file
 *
 * Returns 0 on success, -1 if the file cannot be opened.
 * Lines starting with # are treated as comments and ignored.
 * Keys use underscores (e.g. "wan_bandwidth") matching the config
 * file naming convention.
 */
int ipacc_cfg_load_file(struct ipacc_cfg *cfg, const char *path)
{
	FILE *fp;
	char line[512];
	char *key, *value, *p;
	int lineno = 0;
	int lvl, mode;

	fp = fopen(path, "r");
	if (!fp) {
		fprintf(stderr, "config: cannot open %s, using defaults\n",
			path);
		return -1;
	}

	while (fgets(line, sizeof(line), fp)) {
		lineno++;

		/* Strip trailing newline */
		p = strchr(line, '\n');
		if (p)
			*p = '\0';

		/* Trim and skip comments / empty lines */
		p = trim(line);
		if (*p == '#' || *p == '\0')
			continue;

		/* Split on first '=' */
		key = p;
		value = strchr(p, '=');
		if (!value) {
			fprintf(stderr, "config:%d: missing '=', skipping\n",
				lineno);
			continue;
		}
		*value = '\0';
		value++;

		key = trim(key);
		value = trim(value);
		if (*key == '\0') {
			fprintf(stderr, "config:%d: empty key, skipping\n",
				lineno);
			continue;
		}

		/* Map config file keys (underscores) to struct fields */
		if (!strcmp(key, "lan")) {
			strncpy(cfg->net.lan_ifname, value,
				sizeof(cfg->net.lan_ifname) - 1);
		} else if (!strcmp(key, "wan")) {
			strncpy(cfg->net.wan_ifname, value,
				sizeof(cfg->net.wan_ifname) - 1);
		} else if (!strcmp(key, "wan_bandwidth")) {
			double tmp;

			if (parse_double(value, &tmp) == 0)
				cfg->qdisc.wan_bandwidth_bps =
					(uint64_t)(tmp * 1000000.0);
			else
				fprintf(stderr,
					"config:%d: bad wan_bandwidth '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "wan_rtt")) {
			int tmp;

			if (parse_int(value, &tmp) == 0)
				cfg->qdisc.wan_rtt_ms = tmp;
			else
				fprintf(stderr,
					"config:%d: bad wan_rtt '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "max_tcp_connections")) {
			int tmp;

			if (parse_int(value, &tmp) == 0)
				cfg->tcp.max_sessions = tmp << 1;
			else
				fprintf(stderr,
					"config:%d: bad max_tcp_connections '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "cc_algo")) {
			strncpy(cfg->tcp.cc_algo, value,
				sizeof(cfg->tcp.cc_algo) - 1);
		} else if (!strcmp(key, "connect_timeout")) {
			cfg->tcp.connect_timeout_ms = atoi(value);
		} else if (!strcmp(key, "wan_mtu")) {
			cfg->net.wan_mtu = atoi(value);
		} else if (!strcmp(key, "io_mode")) {
			mode = parse_io_mode(value);
			if (mode >= 0)
				cfg->net.io_mode = mode;
			else
				fprintf(stderr,
					"config:%d: bad io_mode '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "lkl_memory")) {
			cfg->lkl_memory_mb = (uint64_t)atoi(value);
		} else if (!strcmp(key, "scps_tp")) {
			cfg->tcp.scps_tp = atoi(value);
		} else if (!strcmp(key, "pacing_burst")) {
			cfg->qdisc.pacing_burst = atoi(value);
		} else if (!strcmp(key, "log_level")) {
			lvl = parse_log_level(value);
			if (lvl >= 0)
				cfg->log.level = lvl;
			else
				fprintf(stderr,
					"config:%d: bad log_level '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "log_dedup_level")) {
			lvl = parse_log_level(value);
			if (lvl >= 0)
				cfg->log.dedup_level = lvl;
			else
				fprintf(stderr,
					"config:%d: bad log_dedup_level '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "log_file")) {
			strncpy(cfg->log.path, value,
				sizeof(cfg->log.path) - 1);
		} else if (!strcmp(key, "udp_tunnel")) {
			cfg->tunnel.enabled = !strcmp(value, "true");
		} else if (!strcmp(key, "tunnel_src_mac")) {
			if (parse_mac(value, cfg->tunnel.src_mac) < 0)
				fprintf(stderr,
					"config:%d: bad tunnel_src_mac '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "tunnel_dst_mac")) {
			if (parse_mac(value, cfg->tunnel.dst_mac) < 0)
				fprintf(stderr,
					"config:%d: bad tunnel_dst_mac '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "tunnel_src_ip")) {
			if (parse_ip4(value, &cfg->tunnel.src_ip) < 0)
				fprintf(stderr,
					"config:%d: bad tunnel_src_ip '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "tunnel_dst_ip")) {
			if (parse_ip4(value, &cfg->tunnel.dst_ip) < 0)
				fprintf(stderr,
					"config:%d: bad tunnel_dst_ip '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "tunnel_src_port")) {
			int tmp;

			if (parse_int(value, &tmp) == 0 &&
			    tmp > 0 && tmp <= 65535)
				cfg->tunnel.src_port = (uint16_t)tmp;
			else
				fprintf(stderr,
					"config:%d: bad tunnel_src_port '%s'\n",
					lineno, value);
		} else if (!strcmp(key, "tunnel_dst_port")) {
			int tmp;

			if (parse_int(value, &tmp) == 0 &&
			    tmp > 0 && tmp <= 65535)
				cfg->tunnel.dst_port = (uint16_t)tmp;
			else
				fprintf(stderr,
					"config:%d: bad tunnel_dst_port '%s'\n",
					lineno, value);
		} else {
			fprintf(stderr, "config:%d: unknown key '%s'\n",
				lineno, key);
		}
	}

	fclose(fp);
	return 0;
}

static void print_usage(const char *prog)
{
	printf("Usage: %s [OPTIONS]\n"
	       "\n"
	       "Required:\n"
	       "  -L, --lan <ifname>           LAN physical interface name\n"
	       "  -W, --wan <ifname>           WAN physical interface name\n"
	       "  -B, --wan-bandwidth <Mbps>   WAN bandwidth in Mbps"
	       " (supports decimals)\n"
	       "  -R, --wan-rtt <ms>           WAN RTT (ms)\n"
	       "\n"
	       "Optional:\n"
	       "  -c, --config <file>          Config file path"
	       " (default: ./ipacc-ng.conf)\n"
	       "  -M, --max-tcp-connections <n>  Max concurrent TCP connections"
	       " (default: 128)\n"
	       "  -C, --cc-algo <algo>         Congestion control algorithm"
	       " (default: bbr)\n"
	       "  -t, --connect-timeout <ms>   Connection timeout ms"
	       " (default: 30000)\n"
	       "  -K, --keepalive-timeout <ms> Keepalive timeout ms"
	       " (default: 120000)\n"
	       "  -m, --wan-mtu <bytes>        WAN MTU (default: 1500)\n"
	       "  -i, --io-mode <mode>         Access method: netmap|rawsock"
	       " (default: netmap)\n"
	       "  -E, --lkl-memory <mb>        LKL kernel memory"
	       " (default: 0=auto)\n"
	       "  -S, --scps-tp <0|1>          SCPS-TP Option 20"
	       "  -b, --pacing-burst <bytes>   Max bytes per pacing tick"
	       " (default: auto)\n"
	       "  -N, --max-non-tcp-pct <pct>   Max non-TCP bandwidth share"
	       " (%%), default: 10\n"
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	       "  -f, --forward-only          Transparent L2 bridge: forward all"
	       " packets directly\n"
#endif
	       "  -l, --log-level <level>      Log level: debug|info|warn|err"
	       " (default: info)\n"
	       "  -F, --log-file <path>        Log file path"
	       " (default: stderr)\n"
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	       "  -T, --test-mode              Test mode (no physical NICs)\n"
	       "  --wan-fd <fd>                WAN file descriptor for test mode\n"
#endif
	       "  -h, --help                   Print this help\n",
	       prog);
}

/**
 * ipacc_cfg_parse - Parse command line arguments and config file
 * @cfg:  Configuration structure to populate (initialised with defaults first)
 * @argc: Argument count
 * @argv: Argument vector
 *
 * Processing order:
 *   1. Set built-in defaults
 *   2. Locate config file path (--config on command line, or default)
 *   3. Load config file (overrides defaults)
 *   4. Parse command line arguments (overrides config file)
 *
 * Returns 0 on success. On --help, prints usage and calls exit(0).
 */
int ipacc_cfg_parse(struct ipacc_cfg *cfg, int argc, char **argv)
{
	int i;

	set_defaults(cfg);

	/*
	 * First pass: scan for --config to determine which config file to
	 * load, and for -h/--help which must be handled immediately.
	 */
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			print_usage(argv[0]);
			exit(0);
		}
		if ((!strcmp(argv[i], "--config") || !strcmp(argv[i], "-c")) && i + 1 < argc) {
			strncpy(cfg->config_file, argv[i + 1],
				sizeof(cfg->config_file) - 1);
			cfg->config_file[sizeof(cfg->config_file) - 1] = '\0';
		}
	}

	/* Load config file (may override defaults) */
	ipacc_cfg_load_file(cfg, cfg->config_file);

	/* half_close_timeout_ms = 8 * RTT */
	if (cfg->qdisc.wan_rtt_ms > 0)
		cfg->tcp.half_close_timeout_ms = cfg->qdisc.wan_rtt_ms * 8;

	/*
	 * Second pass: parse all command line arguments with getopt_long.
	 * These override any values set by the config file.
	 */
	optind = 1;
	while (1) {
		int opt;
		int idx = 0;
		int lvl;

		opt = getopt_long(argc, argv, "hL:W:B:R:c:M:C:t:K:m:i:E:S:b:N:l:F:Tf",
			  long_options, &idx);
		if (opt == -1)

			break;
		switch (opt) {
		case 'h':
			print_usage(argv[0]);
			exit(0);
		case 'L': case OPT_LAN:
			strncpy(cfg->net.lan_ifname, optarg,
				sizeof(cfg->net.lan_ifname) - 1);
			cfg->net.lan_ifname[
				sizeof(cfg->net.lan_ifname) - 1] = '\0';
			break;
		case 'W': case OPT_WAN:
			strncpy(cfg->net.wan_ifname, optarg,
				sizeof(cfg->net.wan_ifname) - 1);
			cfg->net.wan_ifname[
				sizeof(cfg->net.wan_ifname) - 1] = '\0';
			break;
		case 'B': case OPT_WAN_BANDWIDTH: {
			double tmp;

			if (parse_double(optarg, &tmp) == 0)
				cfg->qdisc.wan_bandwidth_bps =
					(uint64_t)(tmp * 1000000.0);
			break;
		}
		case 'R': case OPT_WAN_RTT: {
			int tmp;

			if (parse_int(optarg, &tmp) == 0)
				cfg->qdisc.wan_rtt_ms = tmp;
			break;
		}
		case 'M': case OPT_MAX_SESSIONS: {
			int tmp;

			if (parse_int(optarg, &tmp) == 0)
				cfg->tcp.max_sessions = tmp << 1;
			break;
		}
		case 'C': case OPT_CC_ALGO:
			strncpy(cfg->tcp.cc_algo, optarg,
				sizeof(cfg->tcp.cc_algo) - 1);
			cfg->tcp.cc_algo[sizeof(cfg->tcp.cc_algo) - 1] = '\0';
			break;
		case 't': case OPT_CONNECT_TIMEOUT:
			cfg->tcp.connect_timeout_ms = atoi(optarg);
			break;
		case 'K': case OPT_KEEPALIVE_TIMEOUT:
			cfg->tcp.keepalive_timeout_ms = atoi(optarg);
			break;
		case 'm': case OPT_WAN_MTU:
			cfg->net.wan_mtu = atoi(optarg);
			break;
		case 'i': case OPT_IO_MODE:
			cfg->net.io_mode = parse_io_mode(optarg);
			break;
		case 'E': case OPT_LKL_MEMORY:
			cfg->lkl_memory_mb = (uint64_t)atoi(optarg);
			break;
		case 'S': case OPT_SCPS_TP:
			cfg->tcp.scps_tp = atoi(optarg);
			break;
		case 'b': case OPT_PACING_BURST:
			cfg->qdisc.pacing_burst = atoi(optarg);
			break;
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
		case 'f': case OPT_FORWARD_ONLY:
			cfg->forward_only = 1;
			break;
#endif
		case 'N': case OPT_MAX_NON_TCP_PCT:
			cfg->qdisc.max_non_tcp_pct = atoi(optarg);
			break;
		case 'l': case OPT_LOG_LEVEL:
			lvl = parse_log_level(optarg);
			if (lvl >= 0)
				cfg->log.level = lvl;
			break;
		case 'F': case OPT_LOG_FILE:
			strncpy(cfg->log.path, optarg,
				sizeof(cfg->log.path) - 1);
			cfg->log.path[sizeof(cfg->log.path) - 1] = '\0';
			break;
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
		case 'T': case OPT_TEST_MODE:
			cfg->test_mode = 1;
			break;
		case OPT_WAN_FD:
			cfg->net.wan_fd = atoi(optarg);
			break;
#endif
		case 'c': case OPT_CONFIG:
			/* Already handled in first pass, update for
			 * consistency in case getopt encounters it again.
			 */
			strncpy(cfg->config_file, optarg,
				sizeof(cfg->config_file) - 1);
			cfg->config_file[sizeof(cfg->config_file) - 1] = '\0';
			break;
		default:
			print_usage(argv[0]);
			return -1;
		}
	}

	return 0;
}

/**
 * ipacc_cfg_validate - Validate configuration sanity
 * @cfg: Configuration to validate
 *
 * Returns 0 if valid, -1 with an error message on stderr otherwise.
 * In test_mode, NIC name uniqueness checks are relaxed.
 */
int ipacc_cfg_validate(const struct ipacc_cfg *cfg)
{
	int check_ifnames = 1;

#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	if (cfg->test_mode)
		check_ifnames = 0;
#endif

	if (check_ifnames) {
		if (cfg->net.lan_ifname[0] == '\0') {
			fprintf(stderr, "lan interface not specified\n");
			return -1;
		}
		if (cfg->net.wan_ifname[0] == '\0') {
			fprintf(stderr, "wan interface not specified\n");
			return -1;
		}
		if (!strcmp(cfg->net.lan_ifname, cfg->net.wan_ifname)) {
			fprintf(stderr, "lan and wan must differ\n");
			return -1;
		}
	}

	if (cfg->qdisc.wan_bandwidth_bps == 0) {
		fprintf(stderr, "wan-bandwidth must be > 0\n");
		return -1;
	}

	if (cfg->qdisc.wan_rtt_ms <= 0 || cfg->qdisc.wan_rtt_ms > 10000) {
		fprintf(stderr, "wan-rtt must be in 1..10000 ms\n");
		return -1;
	}

	if (cfg->tcp.max_sessions < 1) {
		fprintf(stderr, "max-tcp-connections must be >= 1\n");
		return -1;
	}

	if (cfg->qdisc.max_non_tcp_pct < 0 ||
	    cfg->qdisc.max_non_tcp_pct > 100) {
		fprintf(stderr, "max-non-tcp-pct must be in [0, 100]\n");
		return -1;
	}

	if (cfg->tunnel.enabled) {
		static const uint8_t zero_mac[6] = {0};

		if (!memcmp(cfg->tunnel.src_mac, zero_mac, 6)) {
			fprintf(stderr,
				"tunnel enabled but tunnel_src_mac not set\n");
			return -1;
		}
		if (!memcmp(cfg->tunnel.dst_mac, zero_mac, 6)) {
			fprintf(stderr,
				"tunnel enabled but tunnel_dst_mac not set\n");
			return -1;
		}
		if (cfg->tunnel.src_ip == 0 || cfg->tunnel.dst_ip == 0) {
			fprintf(stderr,
				"tunnel enabled but tunnel src/dst IP not set\n");
			return -1;
		}
		if (cfg->tunnel.src_port == 0 || cfg->tunnel.dst_port == 0) {
			fprintf(stderr,
				"tunnel enabled but tunnel src/dst port not set\n");
			return -1;
		}
	}

	return 0;
}
