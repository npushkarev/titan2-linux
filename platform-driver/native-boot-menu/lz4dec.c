// SPDX-License-Identifier: GPL-2.0-only
// Bounded LZ4 frame decoder for the Android boot-menu payloads.
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <lz4.h>
#include <lz4frame.h>

#define MAX_INPUT (128u * 1024u * 1024u)
#define MAX_OUTPUT (128u * 1024u * 1024u)

static int full_read(int fd, unsigned char *buffer, size_t size, uint64_t offset)
{
    size_t done = 0;
    while (done < size) {
        ssize_t got = pread(fd, buffer + done, size - done, (off_t)(offset + done));
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            return -1;
        done += (size_t)got;
    }
    return 0;
}

static int full_write(int fd, const unsigned char *buffer, size_t size)
{
    size_t done = 0;
    while (done < size) {
        ssize_t put = write(fd, buffer + done, size - done);
        if (put < 0 && errno == EINTR)
            continue;
        if (put <= 0)
            return -1;
        done += (size_t)put;
    }
    return 0;
}

int main(int argc, char **argv)
{
    unsigned char *input = NULL, *output = NULL;
    int in_fd = -1, out_fd = -1, result = 1;
    LZ4F_dctx *context = NULL;
    uint64_t offset, input_size;
    size_t in_pos = 4, out_pos = 0;

    if (argc != 5) {
        fprintf(stderr, "usage: lz4dec INPUT OUTPUT OFFSET SIZE\n");
        return 2;
    }
    offset = strtoull(argv[3], NULL, 0);
    input_size = strtoull(argv[4], NULL, 0);
    if (input_size == 0 || input_size > MAX_INPUT) {
        fprintf(stderr, "invalid input size\n");
        return 2;
    }
    input = malloc(input_size);
    output = malloc(MAX_OUTPUT);
    if (!input || !output) {
        fprintf(stderr, "allocation failed\n");
        goto out;
    }
    in_fd = open(argv[1], O_RDONLY | O_CLOEXEC);
    if (in_fd < 0 || full_read(in_fd, input, input_size, offset) < 0) {
        perror("read input");
        goto out;
    }
    if (input_size < 8) {
        fprintf(stderr, "truncated LZ4 stream\n");
        goto out;
    }
    if (memcmp(input, "\x02\x21\x4c\x18", 4) == 0) {
        while (in_pos < input_size) {
            uint32_t block_size;
            int decoded;
            if (input_size - in_pos >= 4 &&
                memcmp(input + in_pos, "\x02\x21\x4c\x18", 4) == 0) {
                in_pos += 4; /* concatenated vendor ramdisk streams */
                continue;
            }
            if (input_size - in_pos < 4) {
                fprintf(stderr, "truncated legacy block header\n");
                goto out;
            }
            block_size = (uint32_t)input[in_pos] |
                         ((uint32_t)input[in_pos + 1] << 8) |
                         ((uint32_t)input[in_pos + 2] << 16) |
                         ((uint32_t)input[in_pos + 3] << 24);
            in_pos += 4;
            if (block_size == 0) {
                if (input_size - in_pos >= 4 &&
                    memcmp(input + in_pos, "\x02\x21\x4c\x18", 4) == 0) {
                    in_pos += 4;
                    continue;
                }
                while (in_pos < input_size) {
                    if (input[in_pos] != 0) {
                        fprintf(stderr, "nonzero data after legacy terminator\n");
                        goto out;
                    }
                    ++in_pos;
                }
                break;
            }
            if (block_size > input_size - in_pos) {
                fprintf(stderr, "invalid legacy block size\n");
                goto out;
            }
            decoded = LZ4_decompress_safe((const char *)input + in_pos,
                                          (char *)output + out_pos,
                                          (int)block_size, (int)(MAX_OUTPUT - out_pos));
            if (decoded < 0) {
                fprintf(stderr, "LZ4_decompress_safe failed\n");
                goto out;
            }
            in_pos += block_size;
            out_pos += (size_t)decoded;
            if (out_pos == MAX_OUTPUT && in_pos < input_size) {
                fprintf(stderr, "decompressed payload exceeds limit\n");
                goto out;
            }
        }
    } else {
        size_t last = 1;
        in_pos = 0;
        if (LZ4F_isError(LZ4F_createDecompressionContext(&context, LZ4F_VERSION))) {
            fprintf(stderr, "decompression context failed\n");
            goto out;
        }
        while (in_pos < input_size && last != 0) {
            size_t source = input_size - in_pos;
            size_t target = MAX_OUTPUT - out_pos;
            last = LZ4F_decompress(context, output + out_pos, &target,
                                   input + in_pos, &source, NULL);
            if (LZ4F_isError(last) || (source == 0 && target == 0)) {
                fprintf(stderr, "LZ4F_decompress failed: %s\n", LZ4F_getErrorName(last));
                goto out;
            }
            in_pos += source;
            out_pos += target;
            if (out_pos == MAX_OUTPUT && last != 0) {
                fprintf(stderr, "decompressed payload exceeds limit\n");
                goto out;
            }
        }
        if (last != 0 || in_pos != input_size) {
            fprintf(stderr, "incomplete LZ4 frame\n");
            goto out;
        }
    }
    if (out_pos == 0) {
        fprintf(stderr, "empty LZ4 payload\n");
        goto out;
    }
    out_fd = open(argv[2], O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out_fd < 0 || full_write(out_fd, output, out_pos) < 0 || fsync(out_fd) < 0) {
        perror("write output");
        goto out;
    }
    result = 0;
out:
    if (out_fd >= 0)
        close(out_fd);
    if (in_fd >= 0)
        close(in_fd);
    if (context)
        LZ4F_freeDecompressionContext(context);
    free(output);
    free(input);
    return result;
}
