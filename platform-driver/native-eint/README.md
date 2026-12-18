# MediaTek sparse EINT map hardening

This directory contains a reviewable patch for the pinned Linux source at
`platform-driver/.cache/native-case-sensitive/src` (commit
`12f2e9f040d0049f3f5ce5a7e53bf5ef27b46422`). It does not alter that checkout
or operate on a phone.

`driver.patch` expands keyed EINT pin tables into a dense `ap_num` IRQ map,
validates the whole map before EINT MMIO initialization, leaves unmapped
hardware IRQ holes absent from the IRQ domain, and rejects lookups/debounce
requests for those holes. It also bounds the chained handler's final partial
bank word before reading the per-line map and acknowledges unsupported bits.
Explicit table counts are supplied for both sparse tables in this source
revision: MT6878 (137 entries / 216 hwirqs) and MT8196 (293 table slots / 230 mapped hwirqs; the remaining slots use the source sentinel `EINT_INVALID_BASE`). Legacy
implicit maps and dense tables keep their existing layout.

The two fixture headers were extracted from the pinned source's corresponding
`MTK_EINT_PIN` tables. The host test compiles the exact helper header added by
the patch and exercises both SoC maps, IRQ holes, invalid/duplicate maps,
partial banks, and the legacy dense fallback. Run:

```sh
platform-driver/native-eint/tests/run.sh
```

The script uses C11, `-Wall -Wextra -Werror`, AddressSanitizer, and
UndefinedBehaviorSanitizer. `git apply --check driver.patch` was also run
against the pinned source. Kernel/ARM compilation and on-device behavior remain
separate validation gates.
