obj-m := titan2-ocp81375-torch-dev.o
titan2-ocp81375-torch-dev-y := titan2-ocp81375-torch.o ocp81375-core.o

CC ?= cc
CFLAGS_TEST := -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined

.PHONY: test clean

test:
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	$(CC) $(CFLAGS_TEST) -I. ocp81375-core.c tests/test_ocp81375.c -o "$$tmp/test-ocp81375" && \
	"$$tmp/test-ocp81375"

clean:
	rm -rf *.o *.ko *.mod* .*.cmd Module.symvers modules.order .tmp_versions
