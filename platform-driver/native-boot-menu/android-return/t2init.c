// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2: first program of the Android slot's generic ramdisk.
 *
 * Starts the real Android init unchanged as PID 1.  A detached child waits for
 * the misc partition to appear and makes slot A the active slot again, so the
 * next power-on returns to the boot menu that lives in slot A.  The current
 * Android boot is not affected: LK already chose this slot.
 *
 * The child touches only bytes 0x800..0x81f of misc (slot suffix, the two
 * slot_info entries and the CRC), and only when the block validates.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

#define SYS "/.t2sys"
#define NODE "/.t2misc"
#define BASE 0x800
#define LEN 0x20

static uint32_t crc32_of(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}

/* Returns 1 and the new block when a change is needed, 0 when already right, -1 when not trusted. */
int t2_plan(const uint8_t *in, uint8_t *out)
{
    uint32_t stored = (uint32_t)in[0x1c] | (uint32_t)in[0x1d] << 8 |
                      (uint32_t)in[0x1e] << 16 | (uint32_t)in[0x1f] << 24;
    if (in[0] != '_' || (in[1] != 'a' && in[1] != 'b') || in[2] || in[3])
        return -1;
    if (memcmp(in + 4, "BCAB", 4) != 0 || in[8] != 1 || (in[9] & 7) != 2)
        return -1;
    if (crc32_of(in, 0x1c) != stored)
        return -1;
    memcpy(out, in, LEN);
    out[1] = 'a';
    out[0x0c] = 0xff;                           /* A: priority 15, 7 tries, successful */
    out[0x0e] = (uint8_t)((in[0x0e] & 0x80) | 0x7e); /* B: priority 14, 7 tries, keep its success bit */
    uint32_t crc = crc32_of(out, 0x1c);
    out[0x1c] = (uint8_t)crc; out[0x1d] = (uint8_t)(crc >> 8);
    out[0x1e] = (uint8_t)(crc >> 16); out[0x1f] = (uint8_t)(crc >> 24);
    return memcmp(in, out, LEN) != 0;
}

#ifndef T2_TEST
static int find_misc(unsigned *major_out, unsigned *minor_out)
{
    DIR *dir = opendir(SYS "/class/block");
    struct dirent *e;
    int found = 0;

    if (!dir)
        return 0;
    while ((e = readdir(dir)) != NULL) {
        char path[320], text[1024];
        unsigned ma = 0, mi = 0;
        int fd, got;
        ssize_t n;

        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), SYS "/class/block/%s/uevent", e->d_name);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        n = read(fd, text, sizeof(text) - 1);
        close(fd);
        if (n <= 0)
            continue;
        text[n] = 0;
        if (!strstr(text, "PARTNAME=misc\n") || !strstr(text, "PARTN=1\n"))
            continue;
        got = 0;
        for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
            if (sscanf(line, "MAJOR=%u", &ma) == 1) got |= 1;
            if (sscanf(line, "MINOR=%u", &mi) == 1) got |= 2;
        }
        if (got == 3) {
            *major_out = ma; *minor_out = mi;
            found++;
        }
    }
    closedir(dir);
    return found == 1;
}

static void child(void)
{
    unsigned ma = 0, mi = 0;
    uint8_t in[LEN], out[LEN];
    int fd, i, ok = 0;

    setsid();
    mkdir(SYS, 0700);
    if (mount("sysfs", SYS, "sysfs", 0, NULL) != 0)
        return;
    for (i = 0; i < 3000 && !ok; i++) {         /* up to 60 s */
        ok = find_misc(&ma, &mi);
        if (!ok)
            usleep(20000);
    }
    umount2(SYS, MNT_DETACH);
    rmdir(SYS);
    if (!ok)
        return;
    unlink(NODE);
    if (mknod(NODE, S_IFBLK | 0600, makedev(ma, mi)) != 0)
        return;
    fd = open(NODE, O_RDWR | O_CLOEXEC);
    unlink(NODE);
    if (fd < 0)
        return;
    if (pread(fd, in, LEN, BASE) == LEN && t2_plan(in, out) == 1 &&
        pwrite(fd, out, LEN, BASE) == LEN) {
        fsync(fd);
    }
    close(fd);
}

int main(int argc, char **argv)
{
    pid_t pid = fork();
    (void)argc;
    if (pid == 0) {
        child();
        _exit(0);
    }
    execv("/init.real", argv);
    _exit(127);
}
#else
int main(void)
{
    /* The three states seen on this phone: A active, B active by slot_boot.py, B after Android marked it. */
    static const uint8_t suffix_b[4] = {'_', 'b', 0, 0};
    uint8_t in[LEN] = {'_', 'a', 0, 0, 'B', 'C', 'A', 'B', 1, 2, 0, 0, 0xff, 0x7f, 0x00, 0x00}, out[LEN], again[LEN];
    uint32_t c;
    int fails = 0;
#define SEAL(b) do { c = crc32_of(b, 0x1c); b[0x1c] = c; b[0x1d] = c >> 8; b[0x1e] = c >> 16; b[0x1f] = c >> 24; } while (0)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d\n", __LINE__); fails++; } } while (0)
    memcpy(in, suffix_b, 4); in[0x0c] = 0xfe; in[0x0d] = 0x7f; in[0x0e] = 0x7f; in[0x0f] = 0x00; SEAL(in);
    CHECK(t2_plan(in, out) == 1);
    CHECK(out[1] == 'a' && out[0x0c] == 0xff && out[0x0d] == 0x7f && out[0x0e] == 0x7e && out[0x0f] == 0x00);
    CHECK(crc32_of(out, 0x1c) == ((uint32_t)out[0x1c] | (uint32_t)out[0x1d] << 8 | (uint32_t)out[0x1e] << 16 | (uint32_t)out[0x1f] << 24));
    CHECK(t2_plan(out, again) == 0);                       /* idempotent */
    in[0x0e] = 0xff; SEAL(in);                             /* B marked successful by Android */
    CHECK(t2_plan(in, out) == 1 && out[0x0e] == 0xfe && out[1] == 'a');
    in[0x10] ^= 1;                                         /* bad CRC */
    CHECK(t2_plan(in, out) == -1);
    in[0x10] ^= 1; in[4] = 'X'; SEAL(in);
    CHECK(t2_plan(in, out) == -1);
    in[4] = 'B'; in[1] = 'c'; SEAL(in);
    CHECK(t2_plan(in, out) == -1);
    CHECK(crc32_of((const uint8_t *)"123456789", 9) == 0xcbf43926u);
    puts(fails ? "TESTS FAILED" : "ALL T2INIT TESTS PASSED");
    return fails != 0;
}
#endif
