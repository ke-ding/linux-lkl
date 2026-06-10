/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * License verification for ipacc-ng.
 *
 * Ported directly from the Zynq ipacc gateway license system (gateway.c).
 * The hardware binding verifies:
 *   - MAC address of the NIC named in the license data
 *   - Device DNA serial (Zynq FPGA DNA via /dev/mem)
 *
 * License data layout (72 bytes plaintext after RC4 decryption):
 *   Offset  Size  Field
 *   ------  ----  -----
 *   0        2    Magic bytes (0x43, 0x16)
 *   2       16    NIC interface name
 *  18        6    MAC address (binary)
 *  24       16    HD name (descriptive, not verified)
 *  40       24    Device serial string (null-terminated, "0x%016llx" format)
 *  64        8    Dynamic part (XOR obfuscation keys at +2,+3)
 *
 * Verification flow:
 *   1. Read 98 bytes from lic.dat
 *   2. Base64-decode -> 72 bytes
 *   3. RC4-decrypt with static key
 *   4. Check magic bytes
 *   5. XOR-deobfuscate fields with dynamic-part bytes
 *   6. Verify MAC address of the NIC named in the license matches
 *   7. Verify device DNA serial matches
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>

#include "license.h"

/* --- License data layout constants (must match license generator) --- */
#define MAX_NAME_SIZE		16
#define MACADDR_SIZE		6
#define SERIAL_SIZE		24
#define DYNAMIC_PART		8

#define MAGIC_CODE0		0x43
#define MAGIC_CODE1		0x16

#define NIC_NAME_OFFSET		2
#define NIC_MAC_OFFSET		(NIC_NAME_OFFSET + MAX_NAME_SIZE)	/* 18 */
#define HD_NAME_OFFSET		(NIC_MAC_OFFSET + MACADDR_SIZE)		/* 24 */
#define DNA_OFFSET		(HD_NAME_OFFSET + MAX_NAME_SIZE)	/* 40 */
#define DYN_OFFSET		(DNA_OFFSET + SERIAL_SIZE)		/* 64 */
#define TOT_SIZE		(DYN_OFFSET + DYNAMIC_PART)		/* 72 */

#define LIC_FILENAME		"lic.dat"
#define LIC_FILE_SZ		98

/* RC4 key (must match license generator) */
static uint8_t key[] = {0x43, 0x10, 0x23, 0x19, 0x11, 0x14};

/* --- RC4 implementation (embedded) --- */

struct rc4_ctx {
	uint8_t se[256], sd[256];
	uint32_t pose, posd;
	uint8_t te, td;
};

static const uint8_t rc4_table[256] = {
	0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
	0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
	0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23,
	0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
	0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b,
	0x3c, 0x3d, 0x3e, 0x3f, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
	0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f, 0x50, 0x51, 0x52, 0x53,
	0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f,
	0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x6b,
	0x6c, 0x6d, 0x6e, 0x6f, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77,
	0x78, 0x79, 0x7a, 0x7b, 0x7c, 0x7d, 0x7e, 0x7f, 0x80, 0x81, 0x82, 0x83,
	0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
	0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0x9b,
	0x9c, 0x9d, 0x9e, 0x9f, 0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
	0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf, 0xb0, 0xb1, 0xb2, 0xb3,
	0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf,
	0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xcb,
	0xcc, 0xcd, 0xce, 0xcf, 0xd0, 0xd1, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7,
	0xd8, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde, 0xdf, 0xe0, 0xe1, 0xe2, 0xe3,
	0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xef,
	0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xfb,
	0xfc, 0xfd, 0xfe, 0xff,
};

#define SWAP(x, y)		\
	do {			\
		tmp = (x);	\
		(x) = (y);	\
		(y) = tmp;	\
	} while (0)

#define RC4_CRYPT()							\
	do {								\
		t += s[(uint8_t)i];					\
		SWAP(s[(uint8_t)i], s[t]);				\
		new_dst[i] = new_src[i] ^				\
			s[(uint8_t)(s[(uint8_t)i] + s[t])];		\
	} while (0)

static void rc4_ks(struct rc4_ctx *ctx, const uint8_t *k, uint32_t key_len)
{
	uint32_t i;
	uint8_t *s;
	uint8_t t, tmp;

	t = 0;
	s = ctx->se;

	ctx->pose = 1;
	ctx->posd = 1;
	ctx->te = 0;
	ctx->td = 0;

	memcpy(s, rc4_table, 256);

	for (i = 0; i < 256; i++) {
		t += s[i] + k[i % key_len];
		SWAP(s[i], s[t]);
	}

	memcpy(ctx->sd, s, 256);
}

static void rc4_decrypt(struct rc4_ctx *ctx, const uint8_t *src, uint8_t *dst,
			uint32_t len)
{
	uint32_t i;
	uint32_t pos;
	const uint8_t *new_src;
	uint8_t *s, *new_dst;
	uint8_t t, tmp;

	pos = ctx->posd;
	s = ctx->sd;
	t = ctx->td;

	new_src = src - pos;
	new_dst = dst - pos;

	for (i = pos; i < len + pos; i++)
		RC4_CRYPT();

	ctx->posd = i;
	ctx->td = t;
}

/* --- Base64 decode (embedded, from original base64.c) --- */

static const unsigned char base64_table[65] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static unsigned char *base64_decode_buf(const unsigned char *src, size_t len,
				       size_t *out_len)
{
	unsigned char dtable[256], *out, *pos, block[4], tmp;
	size_t i, count, olen;
	int pad = 0;

	memset(dtable, 0x80, 256);
	for (i = 0; i < sizeof(base64_table) - 1; i++)
		dtable[base64_table[i]] = (unsigned char)i;
	dtable['='] = 0;

	count = 0;
	for (i = 0; i < len; i++) {
		if (dtable[src[i]] != 0x80)
			count++;
	}

	if (count == 0 || count % 4)
		return NULL;

	olen = count / 4 * 3;
	pos = out = (unsigned char *)malloc(olen);
	if (!out)
		return NULL;

	count = 0;
	for (i = 0; i < len; i++) {
		tmp = dtable[src[i]];
		if (tmp == 0x80)
			continue;

		if (src[i] == '=')
			pad++;
		block[count] = tmp;
		count++;
		if (count == 4) {
			*pos++ = (block[0] << 2) | (block[1] >> 4);
			*pos++ = (block[1] << 4) | (block[2] >> 2);
			*pos++ = (block[2] << 6) | block[3];
			count = 0;
			if (pad) {
				if (pad == 1)
					pos--;
				else if (pad == 2)
					pos -= 2;
				else {
					/* Invalid padding */
					free(out);
					return NULL;
				}
				break;
			}
		}
	}

	*out_len = pos - out;
	return out;
}

/* --- Hardware identification (exact copies from gateway.c) --- */

#define MEM_DEV_NAME	"/dev/mem"
#define DNA_MEM_START	0x40000000
#define DNA_MEM_SIZE	0x3000

typedef uint64_t u64;

static u64 ip_read_dna(void)
{
	int mem_fd;
	unsigned int *mem;

	uint32_t rd_dna_low, rd_dna_high;
	uint64_t value = 0;

	mem_fd = open(MEM_DEV_NAME, O_RDWR | O_SYNC);
	if (mem_fd < 0) {
		perror("open dev");
		goto out;
	}

	mem = (unsigned int *)mmap(
			NULL,
			DNA_MEM_SIZE,
			PROT_READ | PROT_WRITE,
			MAP_SHARED,
			mem_fd,
			DNA_MEM_START);
	if (mem == MAP_FAILED) {
		perror("mmap");
		close(mem_fd);
		goto out;
	}

	*((volatile unsigned int *)mem + 0x0) = 0x1;
	usleep(10);

	rd_dna_low = (*(mem + 0x800));
	rd_dna_high = (*(mem + 0x801));

	value = ((uint64_t)rd_dna_high << 32) | rd_dna_low;

	munmap(mem, DNA_MEM_SIZE);
	close(mem_fd);

out:
	return value;
}

static char *get_macaddr(char *ifn)
{
	static char macaddr[6];
	int sd;
	struct ifreq ifr;

	sd = socket(PF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (sd < 0) {
		perror("socket() failed to get socket descriptor for using ioctl() ");
		return NULL;
	}

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, ifn, sizeof(ifr.ifr_name) - 1);
	if (ioctl(sd, SIOCGIFHWADDR, &ifr) != 0) {
		perror("ioctl() failed to read HWADDR");
		close(sd);
		return NULL;
	}
	memcpy(macaddr, ifr.ifr_hwaddr.sa_data, 6);
	close(sd);

	return macaddr;
}

static char *get_dna_str(void)
{
	static char serial[SERIAL_SIZE];

	snprintf(serial, SERIAL_SIZE - 1, "0x%016llx",
		 (unsigned long long)ip_read_dna());
	serial[SERIAL_SIZE - 1] = 0;

	return serial;
}

/* --- License decoding and verification (exact copies from gateway.c) --- */

/*
 * decode_mac_hdlic - decode the base64/RC4-encrypted license string
 * @crypt_str: base64-encoded license string (null-terminated)
 *
 * Returns a pointer to a static 72-byte plaintext buffer, or NULL on failure.
 */
static char *decode_mac_hdlic(char *crypt_str)
{
	static char plain_lic_str[TOT_SIZE];
	unsigned char *crypt_bin;
	struct rc4_ctx ctx;
	size_t olen;
	int i;

	crypt_bin = base64_decode_buf((unsigned char *)crypt_str,
				      strlen(crypt_str), &olen);
	if (!crypt_bin || olen != TOT_SIZE) {
		if (crypt_bin)
			free(crypt_bin);
		return NULL;
	}

	rc4_ks(&ctx, key, sizeof(key));
	rc4_decrypt(&ctx, crypt_bin, (uint8_t *)plain_lic_str, TOT_SIZE);
	free(crypt_bin);

	if ((plain_lic_str[0] != MAGIC_CODE0) ||
	    (plain_lic_str[1] != MAGIC_CODE1))
		return NULL;

	for (i = NIC_NAME_OFFSET; i < DYN_OFFSET; ++i) {
		plain_lic_str[i] ^= plain_lic_str[DYN_OFFSET + 3];
		plain_lic_str[i] ^= plain_lic_str[DYN_OFFSET + 2];
	}

	return plain_lic_str;
}

/*
 * mac_dna_verify - verify MAC and DNA serial against license data
 * @dat: pointer to the 72-byte decoded license plaintext
 *
 * Returns 1 on success (pass), 0 on failure.
 */
static int mac_dna_verify(char *dat)
{
	char *mac;
	char *serial;

	mac = get_macaddr(dat + NIC_NAME_OFFSET);
	serial = get_dna_str();
	if (mac && serial &&
	    !strncmp(mac, dat + NIC_MAC_OFFSET, MACADDR_SIZE) &&
	    !strncmp(serial, dat + DNA_OFFSET, SERIAL_SIZE))
		return 1;
	else
		return 0;
}

/* --- Public API --- */

/*
 * check_license - load and verify the license file
 *
 * Reads lic.dat from the current working directory.
 * On any verification failure, exits with EXIT_FAILURE.
 */
void check_license(void)
{
	int fd;
	char lic_str[LIC_FILE_SZ];
	char *decoded_lic;
	int len;

	fd = open(LIC_FILENAME, O_RDONLY, 0);
	if (fd <= 0) {
		perror("\ncan't open file " LIC_FILENAME);
		goto out;
	}

	len = read(fd, lic_str, LIC_FILE_SZ);
	if (len != LIC_FILE_SZ) {
		printf("license filesize mismatch\n");
		goto out;
	}
	lic_str[LIC_FILE_SZ - 1] = 0;
	close(fd);

	decoded_lic = decode_mac_hdlic(lic_str);
	if (!decoded_lic) {
		printf("unrecognized license file!\n");
		goto out;
	}

	if (mac_dna_verify(decoded_lic))
		return;
	printf("license verification failed!\n");
out:
	exit(1);
}
