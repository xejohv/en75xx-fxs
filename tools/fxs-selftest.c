// SPDX-License-Identifier: GPL-2.0-only
/*
 * fxs-selftest - exercise the en75xx-fxs0 ABI without any H.248 stack
 *
 *   ./fxs-selftest /dev/en75xx-fxs0 status
 *   ./fxs-selftest /dev/en75xx-fxs0 tone dial 2000
 *   ./fxs-selftest /dev/en75xx-fxs0 loop        # SLIC test loop, expect bit-exact
 *   ./fxs-selftest /dev/en75xx-fxs0 record out.raw 3000
 *   ./fxs-selftest /dev/en75xx-fxs0 play in.raw
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <sys/ioctl.h>

#include "../kmod/en75xx_fxs_uapi.h"

static const char *state_name(int s)
{
	static const char *n[] = { "disconnect", "standby", "active", "polrev", "ring" };
	return (s >= 0 && s < 5) ? n[s] : "?";
}

static int cmd_status(int fd)
{
	int hook = -1, state = FXS_ST_STANDBY;

	if (ioctl(fd, FXS_IOC_GET_HOOK, &hook) < 0)
		perror("FXS_IOC_GET_HOOK");
	printf("hook: %s\n", hook == 1 ? "off-hook" : hook == 0 ? "on-hook" : "unknown");
	printf("state: %s (driver-side, best effort)\n", state_name(state));
	return hook < 0 ? 1 : 0;
}

static int cmd_tone(int fd, const char *name, int ms)
{
	int mode;

	if (!strcmp(name, "dial"))          mode = FXS_TONE_DIAL;
	else if (!strcmp(name, "us"))       mode = FXS_TONE_US_DIAL;
	else if (!strcmp(name, "jp"))       mode = FXS_TONE_JP_DIAL;
	else if (!strcmp(name, "busy"))     mode = FXS_TONE_BUSY;
	else if (!strcmp(name, "ringback")) mode = FXS_TONE_RINGBACK;
	else if (!strcmp(name, "ced"))      mode = FXS_TONE_CED;
	else if (!strcmp(name, "1k"))       mode = FXS_TONE_1KHZ;
	else if (!strcmp(name, "off"))      mode = FXS_TONE_OFF;
	else { fprintf(stderr, "unknown tone\n"); return 2; }

	if (ioctl(fd, FXS_IOC_SET_STATE, &(int){ FXS_ST_ACTIVE }) < 0)
		perror("SET_STATE active");
	if (ioctl(fd, FXS_IOC_SET_TONE, &mode) < 0) {
		perror("FXS_IOC_SET_TONE");
		return 1;
	}
	usleep(ms * 1000);
	mode = FXS_TONE_OFF;
	ioctl(fd, FXS_IOC_SET_TONE, &mode);
	return 0;
}

static int cmd_loop(int fd, int ms)
{
	int on = 1, off = 0, rc = 0;
	uint8_t *buf;
	ssize_t n;
	int frames;

	if (ioctl(fd, FXS_IOC_SET_LOOPBACK, &on) < 0) {
		perror("FXS_IOC_SET_LOOPBACK on");
		return 1;
	}

	frames = 8000 * ms / 1000;
	buf = calloc(frames, 2);
	if (!buf)
		return 1;

	n = read(fd, buf, frames * 2);
	if (n < 0) {
		perror("read");
		rc = 1;
	} else {
		int16_t *s = (int16_t *)buf;
		long nonzero = 0, peak = 0;
		for (ssize_t i = 0; i < n / 2; i++) {
			if (s[i]) nonzero++;
			if (abs(s[i]) > peak) peak = abs(s[i]);
		}
		printf("loopback: %zd bytes, %ld nonzero samples, peak %ld\n", n, nonzero, peak);
		printf("%s\n", nonzero > 0 ? "PASS (audio path is live)" : "FAIL (all zero: AFE/SLIC path not running)");
	}

	free(buf);
	if (ioctl(fd, FXS_IOC_SET_LOOPBACK, &off) < 0)
		perror("FXS_IOC_SET_LOOPBACK off");
	return rc;
}

static int cmd_record(int fd, const char *path, int ms, int play)
{
	int frames = 8000 * ms / 1000;
	int16_t *buf = calloc(frames, 2);
	int f, rc = 0;
	ssize_t n;
	int mode = FXS_ST_ACTIVE;

	if (!buf)
		return 1;
	if (ioctl(fd, FXS_IOC_SET_STATE, &mode) < 0)
		perror("SET_STATE active");

	f = open(path, play ? O_RDONLY : O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (f < 0) { perror(path); free(buf); return 1; }

	if (play) {
		n = read(f, buf, frames * 2);
		if (n > 0 && write(fd, buf, (size_t)n) < 0)
			perror("write");
	} else {
		n = read(fd, buf, frames * 2);
		if (n > 0) {
			if (write(f, buf, (size_t)n) < 0)
				perror("write");
		} else {
			perror("read");
			rc = 1;
		}
	}
	close(f);
	free(buf);
	return rc;
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/en75xx-fxs0";
	const char *cmd = argc > 2 ? argv[2] : "status";
	int fd, rc = 0;

	fd = open(dev, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", dev, strerror(errno));
		return 1;
	}

	if (!strcmp(cmd, "status"))
		rc = cmd_status(fd);
	else if (!strcmp(cmd, "tone"))
		rc = cmd_tone(fd, argc > 3 ? argv[3] : "dial", argc > 4 ? atoi(argv[4]) : 2000);
	else if (!strcmp(cmd, "loop"))
		rc = cmd_loop(fd, argc > 3 ? atoi(argv[3]) : 1000);
	else if (!strcmp(cmd, "record"))
		rc = cmd_record(fd, argc > 3 ? argv[3] : "/tmp/fxs.raw",
				argc > 4 ? atoi(argv[4]) : 3000, 0);
	else if (!strcmp(cmd, "play"))
		rc = cmd_record(fd, argc > 3 ? argv[3] : "/tmp/fxs.raw", 0, 1);
	else {
		fprintf(stderr, "usage: %s [dev] status|tone <name> <ms>|loop [ms]|record <file> [ms]|play <file>\n", argv[0]);
		rc = 2;
	}

	close(fd);
	return rc;
}
