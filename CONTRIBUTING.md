# Contributing

Thank you for your interest in contributing to **Unihertz Titan 2 Native Linux 7.2**.

## Repository rules

1. **Never commit private or proprietary files:**
   Local inventory (`~/.config/titan2-native/`), firmware backups, recovery images, vendor blobs, and build caches live in `platform-driver/.cache/` and stay outside Git (see [`.gitignore`](.gitignore)).
2. **Never write to modem NVRAM or Android `userdata`:**
   See [`SECURITY.md`](SECURITY.md) for hardware safety boundaries.
3. **Kernel coding style:**
   All kernel driver C files must pass Linux 7.2 `scripts/checkpatch.pl -f --no-tree --strict` with `0 errors, 0 warnings, 0 checks` and compile with `KCFLAGS=-Werror`.
4. **Match the running kernel ABI (`R91` / `R89`):**
   Out-of-tree kernel modules must be built with `ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-` against the phone kernel's exact configuration via [`ansible/bin/titan2-native-build`](ansible/bin/titan2-native-build) (see [`platform-driver/LINUX-HOST.md`](platform-driver/LINUX-HOST.md)).
5. **Put repeatable phone changes in Ansible:**
   Hardware deployment, configuration, and service updates belong in `ansible/roles/titan2_native_*` and `ansible/playbooks/native-*.yml`.

## Local validation before opening a pull request

Run the full validation suite:

```sh
make validate
```

This runs:
- `make audit` — [`tests/repo-audit.py`](tests/repo-audit.py) (secrets, binaries, links, Python/shell syntax)
- `make c-tests` — all C driver core & `titan2-thermald` tests with `-Wall -Wextra -Werror -fsanitize=address,undefined`
- `make py-tests` — all Python driver, daemon, boot-menu, and Ansible role unit tests
- `make upstream-check` — [`upstream/verify-upstream.sh`](upstream/verify-upstream.sh) across all 9 mainline patch series
- `make syntax` — `ansible-playbook --syntax-check` across all native playbooks

## Reporting test scope in pull requests

Always report the following three verification layers separately in your PR description:

1. **Local validation** (`make validate`, `checkpatch.pl --strict`, R91 `.ko` cross-compile).
2. **CI status** (GitHub Actions [`.github/workflows/validate.yml`](.github/workflows/validate.yml)).
3. **Live hardware acceptance** (measured telemetry on a real Titan 2 vs physical display/touch/audio observation by a human — both panels run in command mode, so framebuffer dumps do not prove visible picture output).

## License

All contributions are accepted under **GPL-2.0-only** (see [`LICENSE`](LICENSE)). Add an `SPDX-License-Identifier: GPL-2.0-only` header to all new source files.
