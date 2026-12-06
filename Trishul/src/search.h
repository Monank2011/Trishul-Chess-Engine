#ifndef SEARCH_H
#define SEARCH_H

#include "board.h"
#include "move.h"
#include "threads.h"
#include <cstdint>
#include <vector>

constexpr int MAX_PLY = 128;

// Single-threaded convenience wrapper (used by main.cpp / simple callers).
Move findBestMove(Board& board, int depth, long long timeLimitMs = -1);
// Return the TT continuation after a completed root best move, if one exists.
Move findPonderMove(Board rootPosition, const Move& bestMove);

// Per-thread search worker - used by ThreadPool for real multithreaded
// search. Board is taken by value on purpose (see search.cpp).
Move searchRootThread(Board board, int maxDepth, int threadId);

// Shared time-control setup/control, called by ThreadPool once before
// spawning threads (not per-thread).
void beginSearchTiming(long long timeLimitMs, bool pondering = false);
void requestSearchStop();
// Convert an active ponder search into a clock-managed search.
bool activatePonderTiming();

// Optional extended UCI search diagnostics.
void setDetailedInfo(bool enabled);
void setMultiPV(int count);
void setInfoInterval(int intervalMs);
void setNodeLimit(uint64_t limit);
void setRootSearchMoves(const std::vector<Move>& moves, bool restricted);

// Node counter snapshot (bench command).
uint64_t nodesSearched();

void initKillerMoves();
void initHistoryTable();

// Thread-aware killer moves and history tables
void initKillerMovesThreaded(int numThreads);
void initHistoryTableThreaded(int numThreads);

extern Move killerMoves[MAX_THREADS][MAX_PLY][2];
extern int historyTable[MAX_THREADS][2][64][64];

// counterMoves[threadId][from][to] = the move that most
// recently refuted the opponent move (from, to) at this
// thread's search. Indexed by the OPPONENT's move, so at a
// node we look up by the move that brought us here.
extern Move counterMoves[MAX_THREADS][64][64];

void initCounterMoves();
void initCounterMovesThreaded(int numThreads);

#endif