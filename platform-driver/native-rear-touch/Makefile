# SPDX-License-Identifier: GPL-2.0-only
obj-m += titan2-rear-touch-dev.o
titan2-rear-touch-dev-y := titan2-rear-touch.o cst92-core.o

CC ?= cc
CFLAGS := -std=c11 -Wall -Wextra -Werror -pedantic -O1 -g -fsanitize=address,undefined

.PHONY: test
test:
	@build_tmp=$$(mktemp -d); trap 'rm -rf "$$build_tmp"' EXIT; \
	$(CC) $(CFLAGS) -I. cst92-core.c tests/test_cst92.c -o "$$build_tmp/test-cst92"; \
	"$$build_tmp/test-cst92"
