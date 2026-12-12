# Ryu (vendored)

Shortest round-trip double-to-string conversion by Ulf Adams, *"Ryū: fast
float-to-string conversion"*, PLDI 2018. Used by `Util/DoubleFmt.h` for the
digits of every double-valued SCPI reply (#1375).

- Upstream: https://github.com/ulfjack/ryu
- Commit: `4c0618b0e44f7ef027ebae05d2cc7812048f7c8f` (2026-02-10)
- Licence: upstream is dual-licensed, Apache-2.0 **or** Boost Software License
  1.0, at the user's option. This repository uses it under the **Boost Software
  License 1.0** (`LICENSE-Boost`, copied from upstream), which asks only that
  the licence text accompany source distributions.
- Modified: **no**. The six files below are byte-for-byte upstream. Build
  settings live in `Util/DoubleFmtRyu.c`, the only unit that compiles them:
  `RYU_OPTIMIZE_SIZE` (small tables; `d2s_full_table.h` is deliberately not
  vendored) and `NDEBUG`.

| file | sha256 |
|---|---|
| `ryu/d2s.c` | `d24323c7eb77d63f1e52c415212b50060b776f0883525d907d04954fcd48cf64` |
| `ryu/ryu.h` | `b7feab0ba1df5e9ef3d602f386592ad152491405e49b408fb21c0e0e9e6bfb16` |
| `ryu/common.h` | `0bbd71d26da6193e678d0776cf418f43f287c73d6fd6725353df0aadf70f2a19` |
| `ryu/digit_table.h` | `8b782573abc0b8554d74163ae6c02f0beb5c30d1e63eaebdb0ddf2c98d817e01` |
| `ryu/d2s_intrinsics.h` | `1d05702f2edacce428223d4b43dd3095c1bd1f3ad30128ce1761d84356dddc7d` |
| `ryu/d2s_small_table.h` | `54fec51f1c5eed786a8ce6de881b81582dd71f0812dcd4324b37396617bb0fa9` |
| `LICENSE-Boost` | `c9bff75738922193e67fa726fa225535870d2aa1059f91452c411736284ad566` |

To upgrade: replace the six files from the new commit, update the commit and
hashes above, and run `make run` in `tests/host` (see the Ryu row of the
vendored list in `docs/BUILD_AND_TOOLCHAIN.md`).
