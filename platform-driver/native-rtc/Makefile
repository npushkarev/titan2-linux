# SPDX-License-Identifier: GPL-2.0-only
obj-m += titan2-mt6685-rtc-dev.o
titan2-mt6685-rtc-dev-y := titan2-mt6685-rtc.o titan2-rtc-core.o

CC ?= cc
CFLAGS := -std=c11 -Wall -Wextra -Werror -pedantic -O1 -g -fsanitize=address,undefined

.PHONY: test
test:
	@build_tmp=$$(mktemp -d); trap 'rm -rf "$$build_tmp"' EXIT; \
	$(CC) $(CFLAGS) -I. titan2-rtc-core.c tests/test_rtc_core.c -o "$$build_tmp/test-rtc"; \
	"$$build_tmp/test-rtc"
