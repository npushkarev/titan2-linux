# Terminal QML singleton lifetime

The Ubuntu Noble `qml-module-termwidget` package returns a `Q_GLOBAL_STATIC`
`ColorSchemeManager` from its QML singleton provider. Without an ownership rule,
`QQmlEngine` deletes that static object. Its static destructor runs again at
process exit and frees the loaded color schemes a second time. The terminal can
then die with `munmap_chunk(): invalid pointer` or `pure virtual method called`
when its shell exits.

The patch sets `QQmlEngine::CppOwnership` on that existing process-wide manager.
It does not disable or replace the user's color scheme, suppress XKB diagnostics,
or change the terminal's input handling.

## Build and install

Use the exact unpatched Ubuntu Noble packaging branch. Keep the checkout,
packages, test binary and memory logs outside Git:

```sh
source_dir=platform-driver/.cache/native-terminal/qmltermwidget
output_dir=platform-driver/.cache/native-terminal/package
mkdir -p "$(dirname "$source_dir")"
git clone --depth 1 --branch ubuntu/noble \
    https://git.launchpad.net/ubuntu/+source/qmltermwidget "$source_dir"
test "$(git -C "$source_dir" rev-parse HEAD)" = \
    2627fe03d4c41afa04128b91adbaba09ff3371ec
platform-driver/native-terminal/build-package.sh "$source_dir" "$output_dir"

export ANSIBLE_CONFIG=$PWD/ansible/ansible.cfg
ansible-playbook -i ~/.config/titan2-native/inventory.json \
    ansible/playbooks/native-terminal.yml \
    -e native_terminal_package_dir="$PWD/$output_dir"
```

The build uses an ARM64 Ubuntu Noble container with the distro build
dependencies. It creates `0.2+git20220109.6322802-3build2+titan2.1` packages and
runs a test that creates three QML engines in succession against the packaged
library. The installer checks the phone's identity and package metadata, refuses
to replace a different base version, installs the two packages, runs the same
lifecycle test on the phone and checks `dpkg --audit`. The installer also
reinstalls the reviewed local version when necessary and compares the installed
library's SHA-256 with the library inside that `.deb`, so a same-version rebuild
cannot silently leave a different artifact in place. Temporary installation
files are removed. A terminal already running keeps its old library until it is
closed normally and started again.

`TITAN2_TERMINAL_BUILDER_IMAGE` can override the builder image name. The source
checkout must remain unmodified: the patch and its Debian series entry are added
to a temporary copy inside the build container.

## Evidence and diagnostics

`tests/singleton-test.cpp` is the repeatable lifecycle regression test. Before
the patch, a full isolated terminal under `memcheck` reported an invalid free of
the static manager in `QQmlEngine::~QQmlEngine()`, followed by reads and writes
in its second destruction. With the patched library loaded explicitly from an
isolated import directory, a Titan Key input-device `exit` ended the full terminal
with status 0 and no `Invalid read`, `Invalid write` or `Invalid free`. Qt and
Mesa still emit unrelated uninitialized-value warnings under `memcheck`; those
are not claimed fixed here.

`native-screen-tool.yml` accepts `native_screen_debug_launcher_override` to run
the terminal directly under Valgrind or another diagnostic launcher instead of
GDB. Use an isolated `native_screen_debug_home`, not the owner's home directory.
Keep logs private: they can contain process paths and other runtime metadata.
The screen tool does not record raw key events or add terminal-input logging. Its diagnostic
screenshots may show terminal contents, and full journals can contain sensitive runtime data;
all captures and result directories stay root-only and outside Git. Its `type` command
uses an 80 ms key hold because the earlier 10 ms synthetic presses lost events;
this is not a measurement of physical keyboard latency. Digits and printed
symbols use the Titan 2 `RALT` combinations; unsupported characters are rejected
instead of being silently dropped. `Tab` is `Ctrl+I`, because the matrix has no
`KEY_TAB`. Tabs are switched by touch where the matrix has no PageUp/PageDown.
The normal diagnostic launch uses the user service manager, `APP_ID` and the
journal. The stress set wakes and unlocks the user session, verifies that the
keyboard is not inhibited, and restores the normal inactivity timeouts on exit.

The on-device `../native-screen-tool/terminal-test.sh` set additionally checks long
commands, punctuation, shell completion, terminal tabs, 100000 lines of output,
96 key-to-frame samples and a normal shell exit. Its private results contain only
status codes, hashes, timings, a graphics timeline and screenshots, not a log of
terminal input. Screenshots may show terminal contents; keep the entire result
directory root-only and outside Git. `native-screen-tool.yml` installs a persistent, size-capped
journal and rotates it before integrity verification. See
`../NATIVE-DEVELOPMENT.md` for the exact invocation and journal recovery guard.
