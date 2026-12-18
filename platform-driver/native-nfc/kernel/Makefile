obj-m := titan2-st21nfc-dev.o
titan2-st21nfc-dev-y := titan2-st21nfc.o st21nfc-core.o

CC ?= cc
CFLAGS_TEST := -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined

.PHONY: test clean

test:
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	$(CC) $(CFLAGS_TEST) -I. st21nfc-core.c tests/test_st21nfc.c -o "$$tmp/test-st21nfc" && \
	"$$tmp/test-st21nfc"

clean:
	rm -rf *.o *.ko *.mod* .*.cmd Module.symvers modules.order .tmp_versions
