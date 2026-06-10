/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef IPACC_LICENSE_H
#define IPACC_LICENSE_H

/*
 * License verification for ipacc-ng.
 *
 * Ported directly from the Zynq ipacc gateway license system.
 * The license file (lic.dat) is a base64-encoded, RC4-encrypted blob
 * that binds the software to specific hardware identifiers:
 *   - MAC address of a designated NIC
 *   - Device DNA serial (Zynq FPGA DNA via /dev/mem)
 *
 * On verification failure the program exits immediately.
 */

void check_license(void);

#endif /* IPACC_LICENSE_H */
