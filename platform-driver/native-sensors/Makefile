# SPDX-License-Identifier: GPL-2.0-only
CC ?= cc
CFLAGS := -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined

.PHONY: test
test:
	@build_tmp=$$(mktemp -d); trap 'rm -rf "$$build_tmp"' EXIT; \
	$(CC) $(CFLAGS) -I. test_scp_proto.c titan2-scp-proto.c -o "$$build_tmp/test-scp-proto"; \
	"$$build_tmp/test-scp-proto"
