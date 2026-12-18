obj-m := titan2-thermal-dev.o
titan2-thermal-dev-y := titan2-thermal.o lvts-core.o

CC ?= cc
CFLAGS_TEST := -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined

.PHONY: test clean

test:
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	$(CC) $(CFLAGS_TEST) -I. lvts-core.c tests/test_lvts_core.c -o "$$tmp/test-lvts-core" && \
	"$$tmp/test-lvts-core"

clean:
	rm -rf *.o *.ko *.mod* .*.cmd Module.symvers modules.order .tmp_versions
