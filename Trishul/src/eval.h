#ifndef EVAL_H
#define EVAL_H

#include "board.h"

// HCE evaluation in centipawns from the side-to-move perspective.
int evaluate(const Board& board);

// Search-facing static evaluation, always from the side-to-move perspective.
int evaluateBoard(const Board& board);

#endif
