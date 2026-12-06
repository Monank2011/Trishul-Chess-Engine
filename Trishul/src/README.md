# Trishul (HCE)

Trishul is a native C++20 chess engine with a classic hand-crafted evaluation (HCE).
This package contains the HCE engine only.

## Components

- Bitboard board representation and legal move generation.
- Classic magic bitboards for sliding-piece attacks (`magic_classic.cpp`).
- Opening book, move ordering, quiescence search and static exchange evaluation.
- Negamax alpha-beta search with transposition table, null-move pruning, razoring,
  futility pruning, late-move pruning and reductions, PVS and iterative deepening.
- Multi-threaded search, UCI time controls, pondering and MultiPV.

## Build

From this directory:

    make GUI=1 -j2            # UCI engine binary (trishul)
    make -j2                  # console frontend build

Or use the top-level `build.sh`. Use `ARCHFLAGS=-march=x86-64` for a portable build.

## Test

    make test                 # UCI smoke tests, perft, SEE regression

Or use the top-level `test.sh`.

## UCI options

See `UCI_OPTIONS.md`.
