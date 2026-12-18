#!/bin/bash
set -euo pipefail
if [ "$#" -ne 2 ]; then
	printf 'usage: %s QMLTERMWIDGET_SOURCE_DIR PRIVATE_OUTPUT_DIR\n' "$0" >&2
	exit 2
fi
root=$(cd "$(dirname "$0")" && pwd)
source_dir=$(cd "$1" && pwd)
mkdir -p "$2"
output_dir=$(cd "$2" && pwd)
source_revision=2627fe03d4c41afa04128b91adbaba09ff3371ec
source_version=0.2+git20220109.6322802-3build2
package_version=${source_version}+titan2.1
if [ "$(git -C "$source_dir" rev-parse HEAD^0)" != "$source_revision" ] || [ -n "$(git -C "$source_dir" status --porcelain)" ]; then
	printf 'source must be an unmodified ubuntu/noble checkout at %s\n' "$source_revision" >&2
	exit 2
fi
image=${TITAN2_TERMINAL_BUILDER_IMAGE:-telefon-terminal-package-builder:0.2-r1}
docker build --platform linux/arm64 -t "$image" "$root"
source_archive=$(mktemp /tmp/titan2-qmltermwidget-source.XXXXXX)
trap 'rm -f "$source_archive"' EXIT
git -C "$source_dir" archive --format=tar --output="$source_archive" "$source_revision"
docker run --rm --network=none --platform linux/arm64 --user "$(id -u):$(id -g)" \
	-e HOME=/tmp -e TITAN2_SOURCE_VERSION="$source_version" -e TITAN2_PACKAGE_VERSION="$package_version" \
	-e SOURCE_DATE_EPOCH="$(git -C "$source_dir" log -1 --format=%ct)" \
	-v "$source_archive:/source.tar:ro" -v "$root/patches:/patches:ro" -v "$root/tests:/tests:ro" \
	-v "$output_dir:/out" "$image" \
	bash -c '
		set -e
		work=$(mktemp -d /tmp/titan2-terminal-build.XXXXXX)
		trap '\''rm -rf "$work"'\'' EXIT
		mkdir "$work/source"
		tar -xf /source.tar -C "$work/source"
		source_dir="$work/source"
		cp /patches/0006-Keep-ColorSchemeManager-Cpp-owned.patch "$source_dir/debian/patches/"
		printf "%s\n" 0006-Keep-ColorSchemeManager-Cpp-owned.patch >> "$source_dir/debian/patches/series"
		changelog_date=$(date -R -d "@$SOURCE_DATE_EPOCH")
		sed -i "1i qmltermwidget ($TITAN2_PACKAGE_VERSION) noble; urgency=medium\n\n  * Keep the process-wide ColorSchemeManager alive across QML engines.\n\n -- Titan 2 development <titan2@localhost>  $changelog_date\n" "$source_dir/debian/changelog"
		cd "$source_dir"
		test "$(dpkg-parsechangelog -S Version)" = "$TITAN2_PACKAGE_VERSION"
		dpkg-buildpackage -us -uc -b
		stage="$PWD/debian/tmp/usr/lib/aarch64-linux-gnu/qt5/qml"
		test -f "$stage/QMLTermWidget/libqmltermwidget.so"
		mkdir "$work/test"
		cd "$work/test"
		qmake /tests/singleton-test.pro
		make -j2
		QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software QML2_IMPORT_PATH="$stage" timeout 30 ./singleton-test
		printf "singleton-lifecycle: PASS (3 engines)\n"
		cp "$work"/*.deb /out/
		cp singleton-test /out/titan2-terminal-singleton-test
		for package in /out/*.deb; do
			dpkg-deb -f "$package" Package Version Architecture
			test "$(dpkg-deb -f "$package" Version)" = "$TITAN2_PACKAGE_VERSION"
		done
		sha256sum /out/*.deb /out/titan2-terminal-singleton-test
	'
