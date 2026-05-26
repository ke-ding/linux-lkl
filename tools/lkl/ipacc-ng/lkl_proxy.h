#ifndef IPACC_LKL_PROXY_H
#define IPACC_LKL_PROXY_H

struct ipacc_ctx;

int  lkl_proxy_init(struct ipacc_ctx *ctx);
int  lkl_proxy_poll(struct ipacc_ctx *ctx);
void lkl_proxy_shutdown(struct ipacc_ctx *ctx);

/* WAN socket optimization */
int wan_socket_setup(int fd, struct ipacc_ctx *ctx);
void wan_tcp_info_dump(int fd, struct ipacc_ctx *ctx);

#endif /* IPACC_LKL_PROXY_H */
