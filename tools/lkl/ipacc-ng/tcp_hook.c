#include <lkl.h>
#include <lkl_host.h>
#include "tcp_hook.h"
#include "log.h"

/*
 * Kernel functions exported from arch/lkl/kernel/tcp_proxy_hook.c.
 * Since ipacc-ng links against liblkl.a (which contains the full LKL
 * kernel), these symbols are resolved at link time.
 */
extern int lkl_tcp_hook_register_by_index(int ifindex);
extern void lkl_tcp_hook_unregister_by_index(int ifindex);

int tcp_hook_register(int nd_id, int hook_type)
{
	int ifindex;

	(void)hook_type;

	ifindex = lkl_netdev_get_ifindex(nd_id);
	if (ifindex < 0) {
		ipacc_log(LOG_ERR, "tcp_hook_register: netdev %d has no ifindex",
			  nd_id);
		return -1;
	}

	if (lkl_tcp_hook_register_by_index(ifindex) < 0) {
		ipacc_log(LOG_ERR, "tcp_hook_register: kernel registration failed "
			  "for ifindex=%d type=%s",
			  ifindex,
			  hook_type == TCP_HOOK_LAN ? "LAN" : "WAN");
		return -1;
	}

	ipacc_log(LOG_INFO, "tcp_hook registered: nd_id=%d ifindex=%d type=%s",
		  nd_id, ifindex,
		  hook_type == TCP_HOOK_LAN ? "LAN" : "WAN");

	return 0;
}

int tcp_hook_unregister(int nd_id, int hook_type)
{
	int ifindex;

	(void)hook_type;

	ifindex = lkl_netdev_get_ifindex(nd_id);
	if (ifindex < 0) {
		ipacc_log(LOG_ERR, "tcp_hook_unregister: netdev %d has no "
			  "ifindex", nd_id);
		return -1;
	}

	lkl_tcp_hook_unregister_by_index(ifindex);

	ipacc_log(LOG_INFO, "tcp_hook unregistered: nd_id=%d type=%s",
		  nd_id, hook_type == TCP_HOOK_LAN ? "LAN" : "WAN");

	return 0;
}
