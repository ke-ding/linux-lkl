#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <lkl.h>
#include <lkl_host.h>

int main(void)
{
    int ret, ifindex, nd_id;

    if (lkl_init(&lkl_host_ops) < 0) {
        printf("FAIL: lkl_init\n");
        return 1;
    }

    /* Use tap backend */
    struct lkl_netdev *nd = lkl_netdev_tap_create("fl0", 0);
    if (!nd) {
        printf("FAIL: netdev_tap_create\n");
        lkl_cleanup();
        return 1;
    }

    struct lkl_netdev_args nd_args;
    __lkl__u8 mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    memset(&nd_args, 0, sizeof(nd_args));
    nd_args.mac = mac;
    nd_id = lkl_netdev_add(nd, &nd_args);
    if (nd_id < 0) {
        printf("FAIL: netdev_add: %s\n", lkl_strerror(nd_id));
        lkl_netdev_free(nd);
        lkl_cleanup();
        return 1;
    }
    printf("nd_id=%d\n", nd_id);

    ret = lkl_start_kernel("mem=64M loglevel=8");
    if (ret < 0) {
        printf("FAIL: start_kernel: %s\n", lkl_strerror(ret));
        lkl_netdev_remove(nd_id);
        lkl_netdev_free(nd);
        lkl_cleanup();
        return 1;
    }

    ifindex = lkl_netdev_get_ifindex(nd_id);
    if (ifindex < 0) {
        printf("FAIL: get_ifindex: %s\n", lkl_strerror(ifindex));
        lkl_sys_halt();
        goto cleanup;
    }
    printf("ifindex=%d\n", ifindex);

    ret = lkl_if_up(ifindex);
    if (ret < 0) {
        printf("FAIL: if_up: %s\n", lkl_strerror(ret));
        lkl_sys_halt();
        goto cleanup;
    }

    /* HTB root */
    printf("\n=== HTB root ===\n");
    ret = lkl_qdisc_add(ifindex, "1:0", "htb");
    printf("HTB root: ret=%d (%s)\n", ret, ret < 0 ? lkl_strerror(ret) : "OK");
    if (ret < 0) goto out;

    /* HTB class 1:1 */
    printf("\n=== HTB class 1:1 ===\n");
    ret = lkl_htb_class_add(ifindex,
                           LKL_TC_H_MAKE(1 << 16, 0),
                           LKL_TC_H_MAKE(1 << 16, 1),
                           80000000ULL, 100000000ULL,
                           131072ULL, 131072ULL, 0);
    printf("HTB class 1:1: ret=%d (%s)\n", ret, ret < 0 ? lkl_strerror(ret) : "OK");
    if (ret < 0) goto out;

    /* FQ leaf */
    printf("\n=== FQ leaf ===\n");
    ret = lkl_qdisc_add(ifindex, "1:1", "fq");
    printf("FQ leaf: ret=%d (%s)\n", ret, ret < 0 ? lkl_strerror(ret) : "OK");

    /* Flower filter */
    printf("\n=== Flower filter ===\n");
    ret = lkl_flower_filter_add(ifindex,
                               LKL_TC_H_MAKE(1 << 16, 0),
                               LKL_TC_H_MAKE(1 << 16, 1), 6);
    printf("Flower filter: ret=%d (%s)\n", ret, ret < 0 ? lkl_strerror(ret) : "OK");

out:
    lkl_sys_halt();
cleanup:
    lkl_netdev_remove(nd_id);
    lkl_netdev_free(nd);
    lkl_cleanup();
    return (ret < 0) ? 1 : 0;
}
