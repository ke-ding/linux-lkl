#ifndef IPACC_TCP_HOOK_H
#define IPACC_TCP_HOOK_H

#define TCP_HOOK_LAN  0
#define TCP_HOOK_WAN  1

int tcp_hook_register(int nd_id, int hook_type);
int tcp_hook_unregister(int nd_id, int hook_type);

#endif /* IPACC_TCP_HOOK_H */
