#ifndef IPACC_CONFIG_H
#define IPACC_CONFIG_H

#include <stdint.h>
#include <lkl_autoconf.h>
#include "rate_ctl.h"

struct ipacc_cfg_log {
	int   level;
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
	char	cc_algo[16];
	int	connect_timeout_ms;
	int	keepalive_timeout_ms;
	int	keepalive_idle;
	int	keepalive_intvl;
	int	keepalive_probes;
	int	scps_tp;
};

struct ipacc_cfg {
	struct ipacc_cfg_log	log;
	struct ipacc_cfg_net	net;
	struct ipacc_cfg_tcp	tcp;
	struct rate_ctl_cfg	rate;
	uint64_t		lkl_memory_mb;
#ifdef LKL_HOST_CONFIG_IPACC_TEST_MODE
	int			test_mode;
	int			forward_only;	/* bypass LKL, bridge LAN↔WAN */
#endif
	char			config_file[256];
};

int ipacc_cfg_parse(struct ipacc_cfg *cfg, int argc, char **argv);
int ipacc_cfg_load_file(struct ipacc_cfg *cfg, const char *path);
int ipacc_cfg_validate(const struct ipacc_cfg *cfg);

#endif /* IPACC_CONFIG_H */
