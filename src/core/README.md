# `src/core` — Causal Engine, Accelerate DSP, Glitch Oracles, and Evidence Composer

`src/core` implements the pure Tier 1 C11 static library (`libscry_core.a`) for `scry`. Every module runs strictly on CPU offscreen buffers with zero WindowServer, AppKit, CoreText, or FontServer dependencies so Tier 1 checks execute deterministically in headless and Nix environments.

## 1. Module Ownership

| File | Public Header | Responsibilities |
| --- | --- | --- |
| `src/core/causal_store.c` | `include/scry/core_causal.h` | Bounded ring-buffer store for `ScryEvent` and `ScryFinding`, action-scoped queries, causal parent-chain traversal, critical-path timing spans, and `why` report generation with explicit eviction truncation flags. |
| `src/core/fidelity.c` | `include/scry/core_causal.h` | Stage/capability name tables, defect-to-capability requirements, default `ScryFidelityLedger` construction, consistency and verification checks, receipt stamp and verdict table formatting, and cross-stage (`layout` vs `glass`) divergence comparison. |
| `src/core/stats_ddmin.c` | `include/scry/core_stats.h` | Theil-Sen robust slope and Mann-Kendall trend analysis, resource-leak finding synthesis, and 3-valued (`PASS` / `FAIL` / `UNRESOLVED`) `ddmin` delta-debugging witness minimizer. |
| `src/core/temporal_dsp.c` | `include/scry/core_temporal.h` | 3-frame flash/impulse detector, 2D FFT phase correlation subpixel optical flow (`Accelerate` `vDSP`), presentation trajectory kinematics and dropped-vsync analysis, frame-change energy $E(t)$ with RLE deduplication, and application-vs-presentation timeline gap separation. |
| `src/core/spatial_dsp.c` | `include/scry/core_spatial.h` | sRGB-to-OKLab conversion and $\Delta E$, 1D Edge Spread Function (ESF) sharpness, morphological ink segmentation and projection profiles, unlabeled visible ink detection, perceptual diff (OKLab $\Delta E$ + local SSIM), eroded-core WCAG 2.1 / APCA contrast, and 3x3 LMS color-vision deficiency (CVD) simulation + color-only signal checks. |
| `src/core/design_lint.c` | `include/scry/core_spatial.h` | Geometry and design-craft lint (sibling overlap, ancestor clip, truncation, alignment-rail near-misses, spacing-grid rhythm, destructive-action proximity, typography/radius cardinality) and 5-point hit-target boundary probing. |
| `src/core/evidence_composer.c` | `include/scry/core_evidence.h` | Offscreen CPU PNG read/write (`CoreGraphics` + `ImageIO`), built-in deterministic 5x7 ASCII bitmap pixel font, and 1:1 native-pixel compositors: RLE filmstrips (`xN` badges), 4x/8x loupe crops with optional grid and source-coordinate ruler, 3-up OKLab $\Delta E$ diff sheets, and multi-axis matrix sheets. |

## 2. Coordinate, Scale, Color, and Memory Contracts

### Coordinates and Scale
- **Frame-local pixel origin:** All pixel-space inputs and regions (`ScryFrameView`, `roi_px`, `container_px`, `crop_px`, `semantic_boxes_px`, `worst_region_px`) use top-left `(0, 0)` origin with `+x` right and `+y` down.
- **Point-to-pixel conversion:** `backing_scale` MUST be finite and strictly positive (`backing_scale > 0`). Conversion between frame pixels and UI points uses `pt = px / backing_scale` (`px = pt * backing_scale`). `ScryUiNode.frame_pt` and `ScryFinding.region_pt` are expressed in points; `scry_image_buffer_as_view` falls back to `1.0` if passed a non-positive or non-finite scale.
- **No silent downsampling:** Every evidence composer preserves exact 1:1 native source pixels, or exact integer nearest-neighbor `scale`x magnification (`1 <= scale <= 32`) in `scry_evidence_compose_loupe`.

### Pixel Layout and Alpha
- **Byte order:** `ScryFrameView.rgba` and `ScryImageBuffer.rgba` use tightly-packed 4-byte RGBA8888 pixels in memory order `[R, G, B, A]` (`kCGBitmapByteOrder32Big`), with row stride `stride_bytes >= width * 4`. Stride padding bytes beyond `width * 4` are ignored and never modified.
- **Alpha semantics:** Pixel buffers use straight (unpremultiplied) RGBA. `scry_evidence_write_png` encodes directly with `kCGImageAlphaLast | kCGBitmapByteOrder32Big` in sRGB (`kCGColorSpaceSRGB`, fallback `CGColorSpaceCreateDeviceRGB`) so opaque and semi-transparent pixels serialize without premultiplication loss. `scry_evidence_read_png` copies exact straight sRGB RGBA bytes when available and un-premultiplies `0 < a < 255` when decoding through `CGBitmapContextCreate`.

### Buffer Ownership and Lifetime
- **`ScryFrameView`:** Strictly borrowed read-only view. Callers retain ownership of `rgba` for the duration of the call; `src/core` never retains pointers to `rgba` after returning.
- **`ScryImageBuffer`:** Owned heap buffer allocated with checked overflow via `scry_image_buffer_alloc` (zero-initialized, bounded against integer overflow) and released with `scry_image_buffer_free`. All four composers optionally transfer ownership into `*out_image` when non-`NULL` and clean up all temporary allocations on both success and failure paths.
- **`ScryFloatMap` and `ScryFloatMapView`:** `ScryFloatMap` is caller-owned writable storage with explicit `width`, `height`, `stride_floats >= width`, and `capacity_floats >= height * stride_floats`. `ScryFloatMapView` is a non-owning read-only view validated for non-`NULL` `data`, matching dimensions, and `stride_floats >= width` before indexing.

## 3. Mathematical Invariants and Oracle Specifications

### Causal Graph and Fidelity
- **Eviction honesty:** Ring buffers overwrite oldest entries when capacity is exceeded and monotonically track evicted counts. Per-action eviction sets are strictly bounded in memory; if a long session overflows the bounded set, queries conservatively report `*_truncated_by_eviction = true` until `scry_causal_store_clear` rather than allocating unboundedly or falsely claiming complete history.
- **Fidelity invariant:** A `ScryFidelityLedger` is consistent only when `verified_mask & unverified_mask == 0`, `backing_scale` is finite and positive, and `nominal_hz > 0`. `SCRY_DEFECT_DROPPED_VSYNC` requires display-level composited capture (`SCRY_CAP_CA_COMMITS | SCRY_CAP_COMPOSITED_GLASS`) so virtual-time `stage=layout` never certifies vsync delivery. Cross-stage comparison (`scry_fidelity_compare_stages`) compares findings one-to-one (preserving multiplicity and `(code, target_id, ivar_name, source_loc)` identity) strictly over `overlap_verified_mask`, returning `SCRY_STAGE_COMPARE_INCOMPARABLE` when no shared capability exists.

### Temporal and Motion Oracles
- **3-Frame Flash / Impulse Detector:** For each tile across `(prev, curr, next)`, computes $\min(\|F_t - F_{t-1}\|, \|F_t - F_{t+1}\|)$ in normalized luma to expose single-frame blanks, strobes, and `A -> B -> A` snap-backs. A per-tile minimum alone also fires on a monotonic ramp (black, gray, white), so a tile only counts when the impulse is corroborated: either the middle frame departs in the same direction from both neighbours (signed rise and fall agree and the smaller one reaches the threshold), or the endpoints recur, meaning $\|F_{t+1} - F_{t-1}\| \le 0.5 \cdot$ impulse. `detected`, `affected_tiles`, the worst tile and the finding use corroborated tiles only; `max_impulse` and `mean_impulse` stay raw so callers can see how close a rejected ramp came.
- **2D FFT Phase Correlation:** Uses `Accelerate` `vDSP` 2D FFTs to compute the normalized cross-power spectrum between `frame_a` and `frame_b`, locating the correlation peak with subpixel interpolation. Sign convention: `(dx_px, dy_px)` reports the displacement of content in `frame_b` relative to `frame_a` (positive `dx_px` = rightward shift, positive `dy_px` = downward shift).
- **Kinematics and Dropped Vsyncs:** Computes velocity $v_t$, acceleration $a_t$, and jerk $j_t$ from presentation trajectory samples against `display_time_ns`. Flags dropped vsyncs when $\Delta t > \text{drop\_period\_multiplier} / \text{nominal\_hz}$ (default $1.5\times$ nominal period), animation teleports exceeding `teleport_px`, jerk spikes exceeding `max_jerk_px_per_s3`, and optional velocity sign reversals.
- **Frame-Change Energy $E(t)$ and RLE:** Measures per-pair normalized pixel change energy, click-to-first-pixel latency from `action_trigger_ns`, semantic quiescence after `quiescence_min_frames` below threshold, uncommanded idle churn, and contiguous duplicate-frame `ScryRleRun` spans for filmstrip `xN` encoding.
- **Timeline Separation Gap Proof Rule:** Compares application transient interval `[app_start_ns, app_end_ns]` against observed `presentation_times_ns`. `optical_proof_valid` is `true` only when at least one presentation frame was captured inside the transient; if the transient falls strictly inside a capture gap (`capture_before_ns < app_start_ns` and `app_end_ns < capture_after_ns` with zero frames inside), `transient_hidden_in_gap` is set and optical proof is explicitly withheld.

### Spatial, Perceptual, and Design-Craft Oracles
- **1D ESF Sharpness:** Projects ROI luma perpendicular to the target edge, measures 10%–90% edge rise width, edge center, subpixel alignment offset, and Line Spread Function (LSF) FWHM to flag blurry half-pixel hairlines and wrong `rasterizationScale`.
- **Morphological Ink and Projection Profiles:** Segments non-background ink pixels against `bg_delta_threshold`, computes tight ink bounding box and boundary-margin clipping (`clipped_top/bottom/left/right`), optical centering offset inside `container_px`, and connected unlabeled ink regions outside `semantic_boxes_px`.
- **OKLab $\Delta E$ and Local SSIM:** Converts sRGB to OKLab (`scry_srgb_to_oklab`) and computes Euclidean $\Delta E$ (`scry_oklab_delta_e`) with mean, max, and $p_{95}$ summaries alongside windowed local SSIM.
- **Eroded-Core WCAG 2.1 / APCA Contrast:** Erodes segmented foreground ink by `erosion_radius_px` (default 1 px) to discard antialiased edge fringe pixels, samples background from an exterior ring of width `bg_ring_width_px`, and evaluates both WCAG 2.1 contrast ratio and APCA $L^c$.
- **3x3 LMS CVD Simulation and Color-Only Signal:** Transforms linearized sRGB into LMS space, applies Vienot/Brettel/achromatopsia deficiency matrices (`Deuteranopia`, `Protanopia`, `Tritanopia`, `Achromatopsia`), converts back to sRGB, and compares perceptual $\Delta E$ against luminance/edge structural difference to flag `SCRY_DEFECT_COLOR_ONLY_SIGNAL`.
- **Design-Craft Lint exemptions:** A near-miss on one rail is not drift when the pair already shares the centre line (within 1 pt) or the opposite rail, because centred icon-and-label rows legitimately differ at the leading edge. Hairlines (2 pt or thinner in either axis) are separators, not rhythm items, so they are skipped as both ends of a spacing gap; the rows on either side are compared directly. `SIBLING_OVERLAP` blames the later-painted sibling (higher index), the one covering the other, and names the covered sibling as the related node.
- **Design-Craft Lint:** Evaluates sibling overlap area, ancestor containment clipping, text truncation flags, sibling alignment-rail near-misses (`[alignment_near_miss_min_pt, alignment_near_miss_max_pt]`), spacing-grid rhythm deviations, destructive-to-primary proximity, distinct font-size / corner-radius counts, and deterministic 5-point hit-target probes (center + 4 inset corners).

### Statistics and Delta Debugging
- **Theil-Sen + Mann-Kendall:** Computes the median pairwise slope across all $i < j$ sample pairs (Theil-Sen), intercept, Mann-Kendall statistic $S$, tie-corrected variance $\text{Var}(S)$, continuity-corrected $Z$, and two-sided $p$-value to flag statistically significant monotonic resource leaks (`SCRY_DEFECT_RESOURCE_LEAK`) robust to isolated outliers.
- **3-Valued `ddmin`:** Shrinks failing index sequences under predicates returning `SCRY_DDMIN_PASS`, `SCRY_DDMIN_FAIL`, or `SCRY_DDMIN_UNRESOLVED`, treating `UNRESOLVED` subsets conservatively without discarding potentially needed elements, and certifying 1-minimality in `ScryDdminStats`.

### Evidence Compositors
- **Deterministic headless rendering:** Uses an embedded 5x7 ASCII pixel font (printable ASCII `0x20..0x7E`) drawn directly into RGBA memory. Zero CoreText or system font calls.
- **RLE Filmstrip:** 20 px top header per tile with label (`F0`, `F1`, ... fallback) and high-contrast top-right `xN` badge pill whenever `repeat_count > 1`, expanding narrow tile column widths when needed so the full badge renders unclipped while keeping 100% of native frame pixels below the header untouched.
- **Loupe Crop:** Nearest-neighbor `scale`x (`1..32`) magnification with clamped integer source bounds, adaptive-contrast 1 px pixel boundary grid (`scale >= 4`), and optional top/left source-coordinate pixel rulers.
- **3-Up Diff:** Side-by-side `BEFORE` | `AFTER` | `OKLAB DE` panels separated by 1 px dividers, mapping normalized `clamp(de / max_delta_e_scale, 0, 1)` (default `0.25`) through a perceptual Inferno colormap; computes per-pixel OKLab $\Delta E$ directly when `delta_e_map == NULL`.
- **Matrix Sheet:** Uniform `cell_w = max(tile.width)`, `cell_h = max(tile.height)` grid with optional column-header bar and row-label gutter, blitting every tile at 1:1 native pixels top-left aligned inside its cell.

## 4. Public Header Inventory

- `include/scry/contracts.h` — Frozen shared C11 enums, defect codes, fidelity ledger, event/finding/frame-view structs.
- `include/scry/core.h` — Umbrella header including all five domain headers below.
  - **Git staging note:** Global ignore rules frequently match `core.*` (core dump patterns). Always stage `include/scry/core.h` explicitly with `git add -f include/scry/core.h` if modified or newly created.
- `include/scry/core_causal.h` — Causal store, timing spans, `why` reports, fidelity ledger, and cross-stage comparison.
- `include/scry/core_temporal.h` — Temporal DSP and timeline separation APIs.
- `include/scry/core_spatial.h` — Spatial DSP, perceptual diff, contrast, CVD, and design-craft lint APIs.
- `include/scry/core_stats.h` — Theil-Sen/Mann-Kendall trend detection and 3-valued `ddmin`.
- `include/scry/core_evidence.h` — Image buffer lifecycle, PNG I/O, and all four evidence composers.

## 5. Building and Running Tier 1 Tests

`src/core/Makefile` enforces Apple SDK `>= 15.0` via `SDKROOT_FOR_BUILD` (automatically populated in the Nix `devShell`) and links only against CPU-safe system frameworks (`Accelerate`, `CoreGraphics`, `ImageIO`, `CoreFoundation`, `-lm`) with zero WindowServer dependency.

```sh
make -C src/core lib
make -C src/core test
make -C src/core test-verbose
make -C src/core clean
```

Build outputs stay under `.work/build/core/` (`libscry_core.a` and `scry_core_tests`).

To verify the zero-comment invariant on core sources and tests:

```sh
python3 -I checks/no-comments/check_no_comments.py --root "$PWD" src/core/*.c tests/core/*.c
```

## 6. Wave 2 and Wave 3 Integration Notes

- **Daemon and CLI linking (`scryd` / `scry`):** Link `.work/build/core/libscry_core.a` (or the unified Nix package output) with `-framework Accelerate -framework CoreGraphics -framework ImageIO -framework CoreFoundation -lm` and include `include/scry/core.h`.
- **Justfile and Nix flake checks (Wave 2):** Add a `just test-core` recipe wrapping `make -C src/core test` (forwarding `--verbose` to `test-verbose`) and wire a pure Tier 1 `checks.<system>.core-tests` derivation in `flake.nix` using `apple-sdk_15` so `just check` builds and executes `scry_core_tests` without WindowServer access.
- **Cross-slice contracts:** `src/probe/` (Slice 2) emits `ScryEvent` and `ScryFrameView` records matching `include/scry/contracts.h`; `src/daemon/` (Slice 3) feeds them into `ScryCausalStore`, runs the temporal/spatial/stats oracles, and calls `scry_evidence_compose_*` to materialize artifacts referenced by `ScryFinding.evidence_path`.
