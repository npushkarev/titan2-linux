# SPDX-License-Identifier: GPL-2.0-only
obj-m += titan2-mt6375-charger-dev.o
titan2-mt6375-charger-dev-y := titan2-mt6375-charger.o mt6375-chg-core.o

CC ?= cc
CFLAGS := -std=c11 -Wall -Wextra -Werror -pedantic -O1 -g -fsanitize=address,undefined

.PHONY: test
test:
	@build_tmp=$$(mktemp -d); trap 'rm -rf "$$build_tmp"' EXIT; \
	$(CC) $(CFLAGS) -I. mt6375-chg-core.c tests/test_mt6375_chg.c -o "$$build_tmp/test-mt6375-chg"; \
	"$$build_tmp/test-mt6375-chg"
