/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Mike Scott
 *
 * cp15a: flashes firmware onto a Synaptics VMM7100 USB-C-to-HDMI adapter
 * (such as the Cabletime CP15A) from an Apple Silicon Mac, over DisplayPort
 * AUX. No Windows, VM or USB tool needed.
 *
 *   clang cp15a.c -o cp15a -framework IOKit -framework CoreFoundation
 *
 *   ./cp15a check            verify the adapter is a supported VMM7100 (read-only)
 *   ./cp15a banks            show each bank's firmware version and validity (read-only)
 *   ./cp15a backup FILE      save the current 1 MB flash, your way back (read-only)
 *   ./cp15a stage FILE       erase scratch, write a firmware image there, verify it
 *   ./cp15a activate         commit the staged image to the inactive bank
 *
 * This tool does NOT contain or distribute any firmware. Supply your own
 * firmware image (a 1 MB .fullrom or a single 0x50000 bank) that you have
 * legally obtained for your hardware.
 *
 * Flashing model (reverse-engineered from the device; see ADAPTER.md):
 * the write path only reaches a scratch "staging" area; "stage" erases it and
 * writes one 0x50000 bank image there and verifies every block with the
 * device's own sum and CRC commands; "activate" makes the firmware re-check
 * both RSA signatures in staging and copy the image to the bank that is NOT
 * running, then flips the bank selection. The running bank is never written
 * during stage, so an interrupted or rejected flash still boots the old one.
 *
 * Typical use:
 *   ./cp15a check
 *   ./cp15a backup original.fullrom        # keep this safe, off the machine too
 *   ./cp15a stage new-firmware.fullrom     # wait for "verified byte-for-byte"
 *   ./cp15a activate                       # then unplug and replug the adapter
 *   ./cp15a banks                          # confirm the new version is in a bank
 * To restore: ./cp15a stage original.fullrom  then  ./cp15a activate
 *
 * Risk: flashing can brick the adapter. Verify with "check", keep the "backup",
 * and never unplug during "activate". Uses private macOS functions, so a macOS
 * update could break it. Protocol: fwupd synaptics-mst plugin. macOS AUX calls:
 * TinkeringDao/auxpane (MIT).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern void *IODPDeviceCreateWithService(CFAllocatorRef allocator, io_service_t service);
extern IOReturn IODPDeviceReadDPCD(void *device, uint32_t address, void *buffer, uint32_t size);
extern IOReturn IODPDeviceWriteDPCD(void *device, uint32_t address, const void *buffer, uint32_t size);

enum { ENABLE_RC = 0x01, DISABLE_RC = 0x02, READ_MEMORY = 0x31 };
/* Read-only: the adapter sums, or CRC-16/UMTSes, a range of its flash and
 * returns 4 bytes. fwupd uses these to verify writes; we use them to verify
 * staging and, two bytes at a time, to read flash back (reads via 0x30 return
 * zeros on this adapter). */
enum { FLASH_SUM = 0x11, FLASH_CRC16 = 0x17 };
/* Flash-writing commands. The firmware adds 0xA0000 to every erase/write/sum/
 * crc offset, so writes land in the scratch area (physical 0xA0000..0xFFFFF).
 * These are refused unless flash_armed is set, so a stray call can't fire. */
enum { FLASH_ERASE = 0x14, ACTIVATE_FIRMWARE = 0x18, WRITE_TO_EEPROM = 0x20 };
#define BANK_SIZE 0x50000u      /* one firmware bank */
#define FLASH_SIZE 0x100000u    /* whole chip */
#define FBLOCK 0x1000u          /* backup read granularity */
static int flash_armed;         /* gates every flash-writing command */

static void *dev;

static int command_allowed(uint8_t c, uint32_t offset, uint32_t len, const uint8_t *data)
{
	if (flash_armed) {
		if (c == FLASH_ERASE)       /* scratch-only full erase (0xFFFF) */
			return offset == 0 && len == 2 && data && data[0] == 0xFF && data[1] == 0xFF;
		if (c == WRITE_TO_EEPROM)
			return data && len >= 1 && len <= 32 && offset + len <= BANK_SIZE;
		if (c == ACTIVATE_FIRMWARE)
			return offset == 0 && len == 0 && !data;
	}
	return c == ENABLE_RC || c == DISABLE_RC || c == READ_MEMORY || c == FLASH_SUM || c == FLASH_CRC16;
}

static int rd(uint32_t addr, uint8_t *out, uint32_t len)
{
	for (uint32_t i = 0; i < len; i += 16) {
		uint32_t n = len - i < 16 ? len - i : 16;
		IOReturn r = kIOReturnError;
		for (int t = 0; t < 5 && r != kIOReturnSuccess; t++) {
			if (t) usleep(2000);
			r = IODPDeviceReadDPCD(dev, addr + i, out + i, n);
		}
		if (r != kIOReturnSuccess) {
			fprintf(stderr, "\nDPCD read 0x%x failed (0x%08x)\n", addr + i, (unsigned)r);
			return -1;
		}
	}
	return 0;
}

static int wr(uint32_t addr, const void *data, uint32_t len)
{
	if (addr < 0x4B2 || addr + len > 0x4E0) {
		fprintf(stderr, "refusing to write 0x%x\n", addr);
		return -1;
	}
	IOReturn r = IODPDeviceWriteDPCD(dev, addr, data, len);
	if (r != kIOReturnSuccess) {
		fprintf(stderr, "\nrequest register 0x%x could not be written (0x%08x)\n", addr, (unsigned)r);
		return -1;
	}
	return 0;
}

/* Returns 0, -1 on failure, or the adapter's own error code. */
static int command(uint8_t cmd, uint32_t offset, uint32_t len, const void *data)
{
	uint8_t go = cmd | 0x80, st[2];
	if (!command_allowed(cmd, offset, len, data)) {
		fprintf(stderr, "refusing command 0x%02x\n", cmd);
		return -1;
	}
	if (data && wr(0x4C0, data, len)) return -1;
	if (wr(0x4BC, &offset, 4) || wr(0x4B8, &len, 4) || wr(0x4B2, &go, 1)) return -1;
	int lim = cmd == ACTIVATE_FIRMWARE ? 6000 : 400;   /* activate can take a minute+ */
	for (int i = 0; i < lim; i++) {
		if (rd(0x4B2, st, 2)) return -1;
		if (!(st[0] & 0x80)) return st[1];
		usleep(i < 20 ? 200 : (cmd == ACTIVATE_FIRMWARE ? 20000 : 3000));
	}
	fprintf(stderr, "\ncommand 0x%02x timed out\n", cmd);
	return -1;
}

static int fetch(uint8_t cmd, uint32_t offset, uint8_t *out, uint32_t len)
{
	int r = -1;
	for (int t = 0; t < 3; t++) {
		r = command(cmd, offset, len, NULL);
		if (r == 0) return rd(0x4C0, out, len);
		usleep(5000);
	}
	return r;
}

static void hex(const char *label, const uint8_t *b, uint32_t n)
{
	printf("%-22s", label);
	for (uint32_t i = 0; i < n; i++) printf("%02x", b[i]);
	printf("\n");
}

static int find_adapter(void)
{
	io_iterator_t it = 0;
	io_service_t s;
	int seen = 0;
	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("DCPDPDeviceProxy"), &it) != kIOReturnSuccess)
		return -1;
	while ((s = IOIteratorNext(it)) != 0) {
		void *d = IODPDeviceCreateWithService(kCFAllocatorDefault, s);
		IOObjectRelease(s);
		if (!d) continue;
		uint8_t b[16] = {0};
		IOReturn r = IODPDeviceReadDPCD(d, 0x500, b, 16);
		printf("DisplayPort device %d: ", ++seen);
		if (r != kIOReturnSuccess) printf("no answer (0x%08x)\n", (unsigned)r);
		else hex("", b, 16);
		if (!dev && r == kIOReturnSuccess && b[0] == 0x90 && b[1] == 0xCC && b[2] == 0x24 && !memcmp(b + 3, "SYNA", 4))
			dev = d;
		else
			CFRelease(d);
	}
	IOObjectRelease(it);
	return dev ? 0 : -1;
}

/* Enable remote control, retrying once if a stale session is open. */
static int open_rc(void)
{
	if (find_adapter()) {
		fprintf(stderr, "No Synaptics adapter found over DisplayPort. Is there a picture on the TV?\n");
		return -1;
	}
	int r = command(ENABLE_RC, 0, 5, "PRIUS");
	if (r > 0) {
		command(DISABLE_RC, 0, 0, NULL);
		r = command(ENABLE_RC, 0, 5, "PRIUS");
	}
	if (r) {
		fprintf(stderr, "Could not enable remote control (%d)\n", r);
		return -1;
	}
	return 0;
}

static void close_rc(void)
{
	command(DISABLE_RC, 0, 0, NULL);
	CFRelease(dev);
}

static uint16_t crc16(const uint8_t *d, uint32_t n)	/* CRC-16/UMTS, poly 0x8005, init 0 */
{
	uint16_t c = 0;
	while (n--) {
		c ^= (uint16_t)(*d++ << 8);
		for (int i = 0; i < 8; i++) c = c & 0x8000 ? (uint16_t)(c << 1 ^ 0x8005) : (uint16_t)(c << 1);
	}
	return c;
}

static uint8_t crc8_dvbs2(const uint8_t *d, uint32_t n)	/* bank-trailer checksum */
{
	uint8_t c = 0;
	while (n--) {
		c ^= *d++;
		for (int i = 0; i < 8; i++) c = c & 0x80 ? (uint8_t)(c << 1 ^ 0xD5) : (uint8_t)(c << 1);
	}
	return c;
}

/* Asks the adapter to sum or CRC a flash range. Returns 0, -1 or its error. */
static int flash_calc(uint8_t cmd, uint32_t from, uint32_t len, uint32_t *out)
{
	uint8_t b[4];
	int r = command(cmd, from, len, NULL);
	if (r) return r;
	if (rd(0x4C0, b, 4)) return -1;
	*out = b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
	return 0;
}

static int calc_retry(uint8_t cmd, uint32_t at, uint32_t len, uint32_t *v)
{
	for (int t = 0; t < 4; t++) {
		if (!flash_calc(cmd, at, len, v)) return 0;
		usleep(20000);
	}
	fprintf(stderr, "\nflash %s at %05x failed\n", cmd == FLASH_SUM ? "sum" : "CRC", at);
	return -1;
}

/* Builds the inverse of crc16 over all 2-byte messages (one-to-one with init
 * 0), so a CRC read of 2 bytes recovers those 2 bytes. */
static int build_inverse(uint16_t *inv)
{
	static uint8_t seen[65536];
	memset(seen, 0, sizeof seen);
	for (uint32_t x = 0; x < 65536; x++) {
		uint8_t m[2] = {(uint8_t)(x >> 8), (uint8_t)x};
		uint16_t c = crc16(m, 2);
		if (seen[c]) { fprintf(stderr, "internal error: CRC table isn't one-to-one\n"); return -1; }
		seen[c] = 1;
		inv[c] = (uint16_t)x;
	}
	return 0;
}

/* Read n bytes at a flash-order offset through the CRC side channel. */
static int crc_read(uint32_t at, uint8_t *out, uint32_t n, const uint16_t *inv)
{
	for (uint32_t o = 0; o < n; o += 2) {
		uint32_t v;
		if (calc_retry(FLASH_CRC16, at + o, 2, &v)) return -1;
		uint16_t x = inv[v & 0xFFFF];
		out[o] = (uint8_t)(x >> 8);
		out[o + 1] = (uint8_t)x;
	}
	return 0;
}

/* Read-only: each physical bank's version and whether its trailer is valid.
 * A flash-order offset f maps to physical (f + 0xA0000) mod 1 MB, so the banks
 * (physical 0x00000 and 0x50000) sit at flash offsets 0x60000 and 0xB0000. */
static int banks(void)
{
	static uint16_t inv[65536];
	if (build_inverse(inv)) return -1;
	const struct { const char *name; uint32_t vat, tat; } bk[2] = {
		{"bank 0 (physical 00000)", 0x64000, 0xAFFF0},
		{"bank 1 (physical 50000)", 0xB4000, 0xFFFF0},
	};
	for (int i = 0; i < 2; i++) {
		uint8_t ver[4], tr[16];
		if (crc_read(bk[i].vat, ver, 4, inv) || crc_read(bk[i].tat, tr, 16, inv)) return -1;
		/* An erased bank is all 0xFF, and a 0xFF trailer passes CRC on its own,
		 * so also require a real version byte before calling it valid. */
		int valid = crc8_dvbs2(tr, 15) == tr[15] && ver[0] && ver[0] != 0xFF;
		printf("%s: version %u.%02u.%u   trailer %s\n",
		       bk[i].name, ver[0], ver[1], ver[2], valid ? "VALID (bootable)" : "invalid/blank");
	}
	return 0;
}

/* Read-only: confirm this is a supported VMM7100 before anyone flashes it. */
static int check(void)
{
	uint8_t id[16], board[2];
	if (!rd(0x500, id, 16)) hex("Adapter identity", id, 16);
	if (fetch(READ_MEMORY, 0x9000020E, board, 2)) {
		fprintf(stderr, "Couldn't read the board ID over remote control.\n");
		return -1;
	}
	int known = board[0] == 0x00 && board[1] == 0x20;
	printf("Board ID: %02x%02x %s\n", board[0], board[1],
	       known ? "(supported VMM7100 profile)" : "(UNKNOWN - these tools are not verified for it)");
	if (banks()) return -1;
	if (known)
		printf("\nSupported. Back up first:  ./cp15a backup original.fullrom\n"
		       "Then:  ./cp15a stage <firmware> && ./cp15a activate\n");
	else
		printf("\nThis adapter does NOT match the profile these tools were built and tested\n"
		       "for. Flashing it is untested and may brick it. Stopping here.\n");
	return known ? 0 : 1;
}

/* Read N bytes at a flash-order offset via the CRC side channel, one 4 KB block
 * at a time, used by backup. */
static int read_flash_block(uint8_t *out, uint32_t at, const uint16_t *inv)
{
	return crc_read(at, out, FBLOCK, inv);
}

/* ---- backup: rebuilds the whole flash from the adapter's own sums and CRCs --
 * Read-only. A 4 KB block summing to 0 holds only zeros. Otherwise each pair of
 * bytes is recovered from its CRC, and every block is checked against the
 * adapter's sum and CRC of the whole block. A block matching an earlier block
 * (the second firmware copy) is copied, then checked the same way. Saved in
 * physical order (the sum/CRC offsets are 0xA0000 ahead of physical). */
static int backup(const char *path)
{
	static uint8_t img[FLASH_SIZE], phys[FLASH_SIZE];
	static uint32_t bsum[FLASH_SIZE / FBLOCK], bcrc[FLASH_SIZE / FBLOCK];
	static uint16_t inv[65536];
	uint32_t v;
	unsigned nread = 0, ncopied = 0;
	FILE *f;

	if (!access(path, F_OK)) {
		fprintf(stderr, "%s already exists. Choose another name.\n", path);
		return -1;
	}
	if (build_inverse(inv)) return -1;
	/* The adapter must agree with this CRC on bytes whose value is known. */
	uint32_t b0, b1;
	if (calc_retry(FLASH_SUM, 0x60000, 1, &b0) || calc_retry(FLASH_SUM, 0x60001, 1, &b1) ||
	    calc_retry(FLASH_CRC16, 0x60000, 2, &v)) return -1;
	{
		uint8_t m[2] = {(uint8_t)b0, (uint8_t)b1};
		if ((v & 0xFFFF) != crc16(m, 2)) {
			printf("STOPPED: the adapter's CRC (%04x) isn't CRC-16/UMTS of %02x %02x (%04x).\n",
			       v & 0xFFFF, m[0], m[1], crc16(m, 2));
			return -1;
		}
	}
	for (uint32_t k = 0; k < FLASH_SIZE / FBLOCK; k++) {
		uint32_t at = k * FBLOCK, j;
		uint8_t *blk = img + at;
		if (calc_retry(FLASH_SUM, at, FBLOCK, &bsum[k])) return -1;
		if (bsum[k] == 0) continue;	/* only zeros */
		if (calc_retry(FLASH_CRC16, at, FBLOCK, &bcrc[k])) return -1;
		for (j = 0; j < k; j++)
			if (bsum[j] == bsum[k] && bcrc[j] == bcrc[k]) break;
		int ok = 0;
		for (int t = 0; t < 3 && !ok; t++) {
			if (j < k && t == 0) memcpy(blk, img + j * FBLOCK, FBLOCK);
			else if (read_flash_block(blk, at, inv)) return -1;
			uint32_t s = 0;
			for (uint32_t i = 0; i < FBLOCK; i++) s += blk[i];
			ok = s == bsum[k] && crc16(blk, FBLOCK) == (bcrc[k] & 0xFFFF);
		}
		if (!ok) {
			printf("\nSTOPPED: block %05x doesn't match the adapter's checks. Nothing saved.\n", at);
			return -1;
		}
		if (j < k) ncopied++; else nread++;
		printf("\r%05x  %u read, %u copied from an identical block", at, nread, ncopied);
		fflush(stdout);
	}
	printf("\n");
	for (uint32_t i = 0; i < FLASH_SIZE; i++) phys[(i + 0xA0000u) % FLASH_SIZE] = img[i];
	f = fopen(path, "wbx");
	if (!f) { perror(path); return -1; }
	if (fwrite(phys, 1, FLASH_SIZE, f) != FLASH_SIZE || fclose(f)) {
		perror(path);
		return -1;
	}
	printf("Saved %s. Bank 0 version at 04000: %u.%02u.%u\n",
	       path, phys[0x4000], phys[0x4001], phys[0x4002]);
	return 0;
}

/* Loads a firmware image into a single 0x50000 bank buffer. Accepts either a
 * bank-sized file or a 1 MB fullrom. For a fullrom it picks the bank with a
 * valid trailer, so restoring a backup uses whichever firmware was live when the
 * backup was made, not just physical bank 0. Sanity-checks it before any erase. */
static int load_bank(const char *path, uint8_t *buf)
{
	static uint8_t raw[FLASH_SIZE + 1];
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); return -1; }
	size_t n = fread(raw, 1, sizeof raw, f);
	fclose(f);
	if (n == BANK_SIZE) {
		memcpy(buf, raw, BANK_SIZE);
	} else if (n == FLASH_SIZE) {
		/* A valid bank needs both a good trailer CRC and a real version byte;
		 * an erased bank is all 0xFF, and a 0xFF trailer passes CRC on its own. */
		int v0 = crc8_dvbs2(raw + 0x4FFF0, 15) == raw[0x4FFFF] && raw[0x4000] && raw[0x4000] != 0xFF;
		int v1 = crc8_dvbs2(raw + BANK_SIZE + 0x4FFF0, 15) == raw[BANK_SIZE + 0x4FFFF]
		         && raw[BANK_SIZE + 0x4000] && raw[BANK_SIZE + 0x4000] != 0xFF;
		uint32_t pick;
		if (v0 && v1) {
			pick = 0;	/* both valid: physical bank 0 */
			if (memcmp(raw, raw + BANK_SIZE, BANK_SIZE))
				printf("Both banks are valid and differ; using bank 0.\n");
		} else if (v0) {
			pick = 0;
		} else if (v1) {
			pick = BANK_SIZE;
			printf("Bank 0 has no valid trailer; using bank 1.\n");
		} else {
			fprintf(stderr, "%s: neither bank has a valid trailer; not a usable firmware image.\n", path);
			return -1;
		}
		memcpy(buf, raw + pick, BANK_SIZE);
		printf("Using bank %u of the 1 MB image.\n", pick / BANK_SIZE);
	} else {
		fprintf(stderr, "%s is %zu bytes; expected a %u-byte bank or a 1 MB (0x100000) fullrom.\n",
			path, n, BANK_SIZE);
		return -1;
	}
	uint8_t maj = buf[0x4000];
	if (maj == 0 || maj == 0xFF) {
		fprintf(stderr, "%s: chosen bank has no version byte at 0x4000 (%02x); it is blank or not firmware.\n",
			path, maj);
		return -1;
	}
	const uint8_t *tr = buf + 0x4FFF0;
	if (crc8_dvbs2(tr, 15) != tr[15]) {
		fprintf(stderr, "%s: chosen bank has a bad trailer checksum; refusing.\n", path);
		return -1;
	}
	printf("Image: version %u.%02u.%u, trailer OK (%u KB bank)\n",
	       buf[0x4000], buf[0x4001], buf[0x4002], BANK_SIZE / 1024);
	return 0;
}

/* Erase scratch, write the bank image there, and verify it. Commits nothing. */
static int do_stage(const char *path)
{
	static uint8_t img[BANK_SIZE];
	if (load_bank(path, img)) return -1;

	flash_armed = 1;
	printf("Erasing scratch area (the two banks are NOT touched)...\n");
	uint8_t ff[2] = {0xFF, 0xFF};
	int r = command(FLASH_ERASE, 0, 2, ff);
	if (r) { fprintf(stderr, "erase failed (%d)\n", r); flash_armed = 0; return -1; }
	sleep(5);   /* let the erase settle */

	printf("Writing to scratch area...\n");
	for (uint32_t o = 0; o < BANK_SIZE; o += 32) {
		r = command(WRITE_TO_EEPROM, o, 32, img + o);
		if (r) { usleep(5000); r = command(WRITE_TO_EEPROM, o, 32, img + o); }
		if (r) { fprintf(stderr, "\nwrite at %05x failed (%d)\n", o, r); flash_armed = 0; return -1; }
		if (o % 0x8000 == 0) { printf("\r  %3u%%", o * 100 / BANK_SIZE); fflush(stdout); }
	}
	printf("\r  100%%\n");

	printf("Verifying staged image...\n");
	for (uint32_t o = 0; o < BANK_SIZE; o += 0x10000) {
		uint32_t s = 0, c = 0, fs = 0;
		if (calc_retry(FLASH_SUM, o, 0x10000, &s) || calc_retry(FLASH_CRC16, o, 0x10000, &c)) {
			flash_armed = 0; return -1;
		}
		for (uint32_t i = 0; i < 0x10000; i++) fs += img[o + i];
		uint16_t fc = crc16(img + o, 0x10000);
		if ((s & 0xFFFFFFFFu) != fs || (uint16_t)c != fc) {
			fprintf(stderr, "\nSTAGING MISMATCH at %05x: device sum %08x crc %04x, file sum %08x crc %04x\n",
				o, s, (uint16_t)c, fs, fc);
			fprintf(stderr, "Nothing is committed. Do NOT activate; re-run stage.\n");
			flash_armed = 0; return -1;
		}
	}
	flash_armed = 0;
	printf("Staged image verified byte-for-byte. Nothing is committed yet.\n");
	printf("To commit it to the inactive bank, run:  ./cp15a activate\n");
	return 0;
}

/* Commit: the firmware re-verifies both signatures in staging and copies to the
 * inactive bank, then flips the bank selection. The old bank's code survives
 * but its trailer is invalidated, so it is no longer an automatic fallback. */
static int do_activate(void)
{
	flash_armed = 1;
	printf("Activating: the firmware re-checks both signatures in the staged image,\n"
	       "then copies it to the inactive bank. Do not unplug. This can take a minute.\n");
	int r = command(ACTIVATE_FIRMWARE, 0, 0, NULL);
	flash_armed = 0;
	if (r == 0) {
		printf("Activate succeeded. Unplug the adapter and plug it back in, then run\n"
		       "  ./cp15a banks   to confirm the new version is in a VALID bank.\n");
		return 0;
	}
	const char *why =
		r == -1 ? "no reply in time (it may still have finished; check with ./cp15a banks)" :
		r == 1 ? "invalid" :
		r == 2 ? "unsupported" :
		r == 3 ? "activation failed (copy/verify error)" :
		r == 4 ? "remote control disabled" :
		r == 5 ? "config signature check failed (image not signed for this device)" :
		r == 6 ? "firmware signature check failed (image not signed for this device)" :
		r == 7 ? "rollback check failed (firmware version too old)" : "unknown";
	fprintf(stderr, "Activate returned %d: %s.\n", r, why);
	fprintf(stderr, "Your running bank is unchanged, so the adapter still boots. Check ./cp15a banks.\n");
	return -1;
}

int main(int argc, char **argv)
{
	const char *cmd = argc >= 2 ? argv[1] : "";
	int rc;

	if (argc == 2 && !strcmp(cmd, "check")) {
		if (open_rc()) return 1;
		rc = check();
		close_rc();
		return rc ? 1 : 0;
	}
	if (argc == 2 && !strcmp(cmd, "banks")) {
		if (open_rc()) return 1;
		rc = banks();
		close_rc();
		return rc ? 1 : 0;
	}
	if (argc == 3 && !strcmp(cmd, "backup")) {
		if (open_rc()) return 1;
		rc = backup(argv[2]);
		close_rc();
		return rc ? 1 : 0;
	}
	if (argc == 3 && !strcmp(cmd, "stage")) {
		if (open_rc()) return 1;
		rc = do_stage(argv[2]);
		close_rc();
		return rc ? 1 : 0;
	}
	if (argc == 2 && !strcmp(cmd, "activate")) {
		if (open_rc()) return 1;
		rc = do_activate();
		close_rc();
		return rc ? 1 : 0;
	}
	fprintf(stderr, "usage: cp15a check | banks | backup FILE | stage FILE | activate\n");
	return 1;
}
