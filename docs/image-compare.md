# Image A/B compare

`scripts/compare-images` statically compares two finished firmware builds before you flash hardware. It does **not** boot either image or emulate the R5S.

## Run

```sh
. scripts/env
python3 scripts/compare-images \
  --baseline out/parallel-debug \
  --candidate out/parallel-production \
  --output out/compare-parallel-debug-vs-production \
  --verify-images
```

Optional flags:

| Flag | Meaning |
|---|---|
| `--label TEXT` | Free-text note stored in the report |
| `--run-host-tests` | Run `scripts/test-router-integrated` and the Python unittest suite on the **working tree** |
| `--bench` | Run `scripts/benchmark-router-host` (host CPU only, not wire rate) |
| `--full-capdl` | Include full CapDL object lists in JSON |
| `--image-name NAME` | Image filename inside build dirs (default `r5s-rtl8125-lan-repair.img`) |
| `--no-verify-images` | Skip `scripts/verify-image` |

You can also pass `--baseline-image` / `--candidate-image` instead of build directories.

## Output

| File | Purpose |
|---|---|
| `comparison-report.md` | Human summary: identity, `R5S_*` option diffs, changed PD ELFs, layout/CapDL counts |
| `comparison-report.json` | Full machine-readable diff (manifest deep diff, microkit/device-line delta) |
| `SHA256SUMS` | Hashes of the two images and the generated reports |

## What it compares

- **Identity** — image SHA-256 and size
- **Performance options** — `optimization_options` (`R5S_*`), schedule, offload requests, ZC/DMA pool fields, profile
- **PD / protocol** — per-`*.elf` size and hash; `system.system` line delta
- **Driver / DMA / layout** — `layout-report.json` loader regions, userspace GPIO, CapDL object counts and name-set delta; `microkit-report.txt` device/frame-related line delta
- **Static validation** — `scripts/verify-image` on each image (default on)

## Claim limits

The report is labeled **static/host compare only — not board-tested, not simulated R5S**.

- Host tests (`--run-host-tests`) run against the **current working tree**, not against the two `.img` blobs.
- Throughput and link behavior still need the board (`scripts/benchmark-router-board`).
- Same image hash means `identical_images: true`; option/PD sections should be empty.
