#!/bin/bash
# The stock configuration files the modem reads from its R: drive, packed for the Ansible role. They come
# from the phone's own vendor partition and hold no identity data, but they are the vendor's, so not in Git.
#   vendor-files.sh VENDOR_IMAGE OUTPUT_DIR
# VENDOR_IMAGE is the vendor_a partition, which super-partition.py copies out of super on the phone.
set -eu
IMAGE=${TITAN2_MODEM_TOOLS_IMAGE:-ubuntu:24.04}
SOURCE=$(cd "$(dirname "$1")" && pwd)
NAME=$(basename "$1")
mkdir -p "$2"
OUT=$(cd "$2" && pwd)
docker run --rm -v "$SOURCE:/in:ro" -v "$OUT:/out" "$IMAGE" bash -c '
	set -e
	apt-get update -qq >/dev/null
	apt-get install -y -qq --no-install-recommends erofs-utils >/dev/null
	mkdir /tmp/x
	fsck.erofs --extract=/tmp/x/vendor "/in/'"$NAME"'" >/dev/null
	cd /tmp/x/vendor/etc/md
	tar --sort=name --owner=0 --group=0 --numeric-owner --mtime=@0 -cf - . | gzip -n > /out/vendor-etc-md.tar.gz
'
shasum -a 256 "$OUT/vendor-etc-md.tar.gz"
