# Trishul HCE 0.23.1

## Strength

Estimated strength: **about 2065 Elo** (CCRL-style scale, pooled estimate).
Method: 192 games against Stockfish 16 at UCI_Elo levels 1320, 1600, 1900 and 2200
(24 color-swapped pairs per level), 0.1 s per move, single core, 1 thread,
Hash 64 MB, no opening book, 8-ply random openings. Overall score 0.802, zero crashes.
Per-level estimates: 1320 ~1990, 1600 ~1870, 1900 ~2090, 2200 ~2310.
Treat the figure as an estimate with roughly +/-100 Elo uncertainty; the per-level
estimates are not in agreement, and the 1320 level is saturated.

Self-play against the classic-magic 0.22.0 baseline (both HCE, same time control):
+77 Elo (95% CI +21 to +137) from 119 games. The match stopped early when its
background job died, so this is a partial result.

## Changes since 0.22.0

- HCE is the only evaluator. The THES library, the THES adapter, the THES evaluation
  modes and the `Evaluation` UCI option have been removed.
- `evaltrace` (THES feature dump) has been removed. `eval` still reports the HCE score.
- Attack generation uses classic magic bitboards only. The BMI2 PEXT backend has been
  removed, and so has the BMI2 entry in `buildinfo`. Node counts are identical to the
  PEXT build at depth 7 on the verification positions.
- Search: pseudo-legal move generation with king-safety filtering, internal iterative
  reduction, and stalemate detection after the move loop. About 25-40% less time to
  depth 8 on the test positions.
- Move Overhead default is 20 ms.

## Verification

- `make test`: UCI smoke, UCI QoL, UCI batch 2, perft and SEE regression all pass.
- Fixed-depth search checks against the PEXT build: identical node counts.

## Known limitations

- Stalemate positions are not recognised before reverse futility and razoring, so
  those pruning steps can run on them. This was not isolated by a dedicated test.
- Move Overhead was tested only with fixed movetime, not with real clocks.
