# BeautifulRust on this tree

Sources copied from [morganlinton/BeautifulRust](https://github.com/morganlinton/BeautifulRust) (MIT):

- `skills/rust-best-practices|rust-review|rust-port` → `.agents/skills/`
- `lints/clippy.toml`, `lints/lints.toml` → this directory
- Workspace `clippy.toml` at the repo root adapts the rules for **no_std seL4 PDs**

## Scope

| In scope | Out of scope |
|---|---|
| `pds/`, `drivers/`, `router-core/`, `scripts/` (Python N/A) | `vendor/sel4`, `vendor/rust-sel4`, Microkit SDK, generated `out/work/**` |

## Adaptations vs stock BeautifulRust

1. **`as_conversions` / cast lints** stay available in `lints.toml` but are not `-D warnings` on DMA/register code. Descriptor packing and MMIO need `as`.
2. **`missing_docs`** is not enforced on PD binaries; `router-core` is the library we can document.
3. **`undocumented_unsafe_blocks`** is the primary rule we apply on first-party `unsafe`: every block gets `// SAFETY:` with the invariant.
4. **No `unwrap` on the datapath** without `expect(reason)`; tests may unwrap (`allow-unwrap-in-tests`).

## Handback checklist (PD crates)

```sh
# Host tests
python3 -m unittest discover -s tests -p 'test_*.py'
# Datapath unit tests
rustup run nightly-2026-08-21 rustc --test --edition 2024 \
  pds/gmac_dma_corrected/src/zc.rs -o /tmp/zc_test && /tmp/zc_test
cc -std=c11 -Wall -Wextra -Werror tests/r5s_zc_cache_test.c -o /tmp/zc-cache && /tmp/zc-cache
```

## Skills

`.agents/skills/rust-best-practices/` is the writing skill (ownership, errors, unsafe).
`.agents/skills/rust-review/` for review reports.
`.agents/skills/rust-port/` when porting C drivers.

Do not “fix” seL4 Microkit channel/cap APIs into abstract traits in the hot path; treat `sel4_microkit::Channel::notify` and DMA helpers as FFI with `SAFETY` notes instead.
