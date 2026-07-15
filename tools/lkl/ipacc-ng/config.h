#ifndef IPACC_CONFIG_H
#define IPACC_CONFIG_H

#include <stdint.h>
#include <lkl_autoconf.h>

struct ipacc_cfg_log {
	int   level;
	int   dedup_level;	/* dedup threshold: messages <= this level are deduped */
	char  path[256];
};

struct ipacc_cfg_net {
	char   lan_ifname[16];
	char   wan_ifname[16];
	int    io_mode;
	int    wan_mtu;
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	int    wan_fd;
#endif
};

struct ipacc_cfg_tcp {
	int	max_sessions;
	int	channel_condition;
	int	connect_timeout_ms;
	int	half_close_timeout_ms;
	int	keepalive_idle;
	int	keepalive_intvl;
	int	keepalive_probes;
	int	scps_tp;
};

/*
 * qdisc configuration for kernel-side HTB+FQ pacing.
 * Replaces the old pacing module.
 */
struct ipacc_cfg_qdisc {
	int		max_non_tcp_pct;	/* default 10 */
	int		pacing_burst;		/* HTB burst = downstream buffer (bytes), default 131072 (128KB) */
	uint64_t	wan_bandwidth_bps;
	int		wan_rtt_ms;
};

struct ipacc_cfg_udp_tunnel {
	int	enabled;
	uint8_t	src_mac[6];
	uint8_t	dst_mac[6];
	uint32_t src_ip;	/* network byte order */
	uint32_t dst_ip;	/* network byte order */
	uint16_t src_port;	/* host byte order */
	uint16_t dst_port;	/* host byte order */
};

struct ipacc_cfg {
	struct ipacc_cfg_log	log;
	struct ipacc_cfg_net	net;
	struct ipacc_cfg_tcp	tcp;
	struct ipacc_cfg_qdisc	qdisc;
	struct ipacc_cfg_udp_tunnel tunnel;
	uint64_t		lkl_memory_mb;
	int			forward_only;	/* bypass LKL, bridge LAN↔WAN */
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	int			test_mode;
#endif
	char			config_file[256];
};

/* BDP in bytes: (bandwidth_bps * rtt_ms) / 8000 */
#define BDP_BYTES(bw_bps, rtt_ms) \
	(((uint64_t)(bw_bps) * (uint64_t)(rtt_ms)) / 8000ULL)

int ipacc_cfg_parse(struct ipacc_cfg *cfg, int argc, char **argv);
int ipacc_cfg_load_file(struct ipacc_cfg *cfg, const char *path);
int ipacc_cfg_validate(const struct ipacc_cfg *cfg);

#endif /* IPACC_CONFIG_H */
