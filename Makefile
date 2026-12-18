export ANSIBLE_CONFIG := $(CURDIR)/ansible/ansible.cfg
NATIVE_INVENTORY ?= $(HOME)/.config/titan2-native/inventory.json
ANSIBLE_ARGS ?=
CC ?= cc

.PHONY: validate audit syntax c-tests py-tests upstream-check
.PHONY: native-power native-rear native-apt-upgrade native-maintenance native-rtc
.PHONY: native-gpu native-audio native-pwm native-nfc native-bt-profiles native-sensors

validate: audit c-tests py-tests upstream-check syntax

audit:
	python3 -B tests/repo-audit.py

c-tests:
	$(MAKE) -C platform-driver/native-charger/kernel test
	$(MAKE) -C platform-driver/native-rtc test
	$(MAKE) -C platform-driver/native-sensors test
	$(MAKE) -C platform-driver/native-thermal/kernel test
	$(MAKE) -C platform-driver/native-torch test
	$(MAKE) -C platform-driver/native-nfc/kernel test
	$(MAKE) -C platform-driver/native-rear-touch test
	@tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		platform-driver/native-keyboard-dev/trackpad/module/rmi-core.c \
		platform-driver/native-keyboard-dev/trackpad/tests/test_rmi_core.c \
		-o "$$tmp/test-rmi-core" && "$$tmp/test-rmi-core" && \
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		-Iplatform-driver/native-keyboard-dev/trackpad/module \
		platform-driver/native-keyboard-dev/trackpad/module/swipe-core.c \
		platform-driver/native-keyboard-dev/trackpad/tests/test_swipe_core.c \
		-o "$$tmp/test-swipe-core" && "$$tmp/test-swipe-core" && \
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		-Iplatform-driver/native-eint -Iplatform-driver/native-eint/tests \
		platform-driver/native-eint/tests/test_eint_map.c \
		-o "$$tmp/test-eint-map" && "$$tmp/test-eint-map" && \
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		-Iplatform-driver/native-audio/kernel/amp \
		platform-driver/native-audio/kernel/amp/t2_fs19_fw.c \
		platform-driver/native-audio/kernel/amp/tests/test_fw.c \
		-o "$$tmp/test-fs19-fw" && "$$tmp/test-fs19-fw" && \
	mkdir -p "$$tmp/thermal-work" && \
	$(CC) -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		platform-driver/native-thermal/titan2-thermald.c -lpthread \
		-o "$$tmp/titan2-thermald" && \
	$(CC) -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
		platform-driver/native-thermal/test-thermald.c \
		-o "$$tmp/test-thermald" && \
	"$$tmp/test-thermald" "$$tmp/titan2-thermald" "$$tmp/thermal-work"

py-tests:
	python3 -B -m unittest discover -s ansible/roles/titan2_native_power/tests -p 'test_*.py' -q
	python3 -B -m unittest discover -s ansible/roles/titan2_native_pwm/tests -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-audio/owner -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-boot-menu/tests -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-charger -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-connectivity/kernel/tests -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-connectivity/owner -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-keyboard-dev/keyboard -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-modem/owner -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-modem/phone -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-nfc/owner -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-pwm/owner -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-rear-display -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-screen-tool -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-terminal/tests -p 'test_*.py' -q
	python3 -B -m unittest discover -s platform-driver/native-typec -p 'test_*.py' -q

upstream-check:
	./upstream/verify-upstream.sh

syntax:
	ansible-inventory -i ansible/inventory/example.yml --list > /dev/null
	@for pb in ansible/playbooks/native-*.yml; do \
		ansible-playbook -i ansible/inventory/example.yml "$$pb" --syntax-check || exit 1; \
	done

native-power native-rear native-maintenance native-rtc native-gpu native-audio native-pwm native-nfc native-bt-profiles native-sensors:
	ansible-playbook -i $(NATIVE_INVENTORY) ansible/playbooks/$@.yml $(ANSIBLE_ARGS)

native-apt-upgrade:
	ansible-playbook -i $(NATIVE_INVENTORY) ansible/playbooks/native-apt.yml -e native_apt_upgrade=true -e native_apt_cleanup=true $(ANSIBLE_ARGS)
