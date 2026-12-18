# Security and Hardware Safety Policy

This repository provides native Linux 7.2 kernel drivers, dual-boot tools, and Ansible automation for the **Unihertz Titan 2** (`MediaTek MT6878`). Because low-level kernel and partition operations can damage radio calibration or expose device identifiers, the rules below are enforced by policy and CI.

## Non-negotiable hardware boundaries

- **Modem NVRAM protection:** Nothing in this repository writes to modem NVRAM partitions (`nvdata`, `nvcfg`, `protect1`, `protect2`, `persist`). The native Linux boot loader marks all non-Linux partitions read-only (`RO=1`).
- **Android data isolation:** Native Linux never mounts stock Android's `userdata` partition.
- **No sensitive identity or radio data in Git or reports:** Never submit IMEI, IMSI, ICCID, EID, NVRAM dumps, phone numbers, SMS contents, SSH private keys, API tokens, VPN profiles, or passwords in issues, pull requests, logs, or commits.
- **Device identity guard:** Ansible playbooks and out-of-tree drivers verify the Unihertz Titan 2 device-tree serial prefix (`TITAN2*`, with optional exact pinning via `TITAN2_DEVICE_SERIAL` / `expected_serial=...`) before touching hardware.
- **Firmware flashing is separate:** No ordinary Ansible playbook flashes partitions or unlocks the bootloader. Any `boot_a` update requires a complete readback backup first (`ansible/playbooks/native-readback-boot-partitions.yml`), comparing the exact candidate image, and keeping the previous working image locally in `platform-driver/.cache`.

## Automated repository guard

Every commit and CI run executes [`tests/repo-audit.py`](tests/repo-audit.py) (via `make validate`), which enforces:

1. Zero committed binaries (`.so`, `.ko`, `.img`), private keys, or credential artifacts.
2. Content scanning for private keys, API tokens, local paths, and personal device identifiers.
3. Valid Python and shell syntax across all tracked scripts.
4. Zero broken relative Markdown links across repository documentation.

## Reporting a vulnerability

If you discover a security issue or hardware-safety regression (for example, an unguarded PMIF/SPMI register write, partition-isolation bug, or accidental secret exposure):

- **Do not** open a public issue containing device identifiers, NVRAM data, or credentials.
- Report it privately via GitHub Security Advisories with minimal reproduction steps and affected file paths.
- Clearly distinguish whether the issue was observed via static inspection, host unit/sanitizer tests, or live Titan 2 hardware.
