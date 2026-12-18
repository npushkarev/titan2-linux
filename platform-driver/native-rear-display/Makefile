# SPDX-License-Identifier: GPL-2.0-only
obj-m += titan2-rear-kms.o

.PHONY: test
test:
	python3 -B -m unittest discover -s . -p 'test_*.py' -v
