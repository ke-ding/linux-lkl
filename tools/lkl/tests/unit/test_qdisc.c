/* SPDX-License-Identifier: GPL-2.0 */
/*
 * qdisc API link verification — confirms lib symbols compile and link.
 */
#include <stdio.h>
#include <string.h>
#include "test_common.h"
#include "config.h"

#undef main
int main(void)
{
	struct ipacc_cfg_qdisc qdisc;

	memset(&qdisc, 0, sizeof(qdisc));
	qdisc.max_non_tcp_pct = 10;
	qdisc.pacing_burst = 131072;
	qdisc.wan_bandwidth_bps = 100000000;
	qdisc.wan_rtt_ms = 500;

	printf("qdisc config: bw=%llu rtt=%dms non_tcp=%d%% burst=%d\n",
	       (unsigned long long)qdisc.wan_bandwidth_bps,
	       qdisc.wan_rtt_ms,
	       qdisc.max_non_tcp_pct,
	       qdisc.pacing_burst);

	printf("PASS: qdisc struct size=%zu\n", sizeof(qdisc));
	return 0;
}
