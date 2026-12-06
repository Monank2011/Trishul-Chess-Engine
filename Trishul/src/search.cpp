#include "search.h"
#include "movegen.h"
#include "eval.h"
#include "attacks.h"
#include "see.h"
#include <climits>
#include <iostream>
#include "tt.h"
#include <algorithm>
#include <array>
#include "openingbook.h"
#include <chrono>
#include <thread>
#include <atomic>
#include <mutex>

const int MAX_QUIESCENCE_DEPTH = 32;

Move killerMoves[MAX_THREADS][MAX_PLY][2];
Move counterMoves[MAX_THREADS][64][64];

void initKillerMoves()
{
    // Legacy single-thread init
    for (int ply = 0; ply < MAX_PLY; ply++)
    {
        killerMoves[0][ply][0] =
            Move{-1, -1, NONE, NONE, NONE, FLAG_NONE};

        killerMoves[0][ply][1] =
            Move{-1, -1, NONE, NONE, NONE, FLAG_NONE};
    }
}

void initCounterMoves()
{
    Move empty{-1, -1, NONE, NONE, NONE, FLAG_NONE};

    for (int from = 0; from < 64; from++)
        for (int to = 0; to < 64; to++)
            counterMoves[0][from][to] = empty;
}

void initKillerMovesThreaded(int numThreads)
{
    for (int threadId = 0; threadId < numThreads; threadId++)
    {
        for (int ply = 0; ply < MAX_PLY; ply++)
        {
            killerMoves[threadId][ply][0] =
                Move{-1, -1, NONE, NONE, NONE, FLAG_NONE};

            killerMoves[threadId][ply][1] =
                Move{-1, -1, NONE, NONE, NONE, FLAG_NONE};
        }
    }
}

void initCounterMovesThreaded(int numThreads)
{
    Move empty{-1, -1, NONE, NONE, NONE, FLAG_NONE};

    for (int threadId = 0; threadId < numThreads; threadId++)
        for (int from = 0; from < 64; from++)
            for (int to = 0; to < 64; to++)
                counterMoves[threadId][from][to] = empty;
}


// [threadId][color][from][to]
int historyTable[MAX_THREADS][2][64][64];

// Capture history adds a learned ordering signal to SEE and MVV-LVA.
// Indexed by [thread][side][attacker type][victim type][target square].
static int captureHistory[MAX_THREADS][2][6][6][64];

void initHistoryTable()
{
    // Legacy single-thread init
    for (int color = 0; color < 2; color++) {
        for (int from = 0; from < 64; from++)
            for (int to = 0; to < 64; to++)
                historyTable[0][color][from][to] = 0;
        for (int attacker = PAWN; attacker <= KING; ++attacker)
            for (int victim = PAWN; victim <= KING; ++victim)
                for (int to = 0; to < 64; ++to)
                    captureHistory[0][color][attacker][victim][to] = 0;
    }
}

void initHistoryTableThreaded(int numThreads)
{
    for (int threadId = 0; threadId < numThreads; threadId++)
    {
        for (int color = 0; color < 2; color++) {
            for (int from = 0; from < 64; from++)
                for (int to = 0; to < 64; to++)
                    historyTable[threadId][color][from][to] = 0;
            for (int attacker = PAWN; attacker <= KING; ++attacker)
                for (int victim = PAWN; victim <= KING; ++victim)
                    for (int to = 0; to < 64; ++to)
                        captureHistory[threadId][color][attacker][victim][to] = 0;
        }
    }
}

// ------------------------------------------------------------
// Time control
// ------------------------------------------------------------

using Clock = std::chrono::steady_clock;

std::atomic<bool> stopSearch{false};

// The UCI thread may activate the clock while search workers are already
// pondering. Publish searchDeadline before setting this flag with release
// semantics; workers acquire it before reading the deadline.
std::atomic<bool> timeControlEnabled{false};
Clock::time_point searchDeadline;
Clock::time_point searchStartTime;
long long pendingPonderTimeLimitMs = -1;
std::atomic<bool> detailedInfoEnabled{false};
std::atomic<int> configuredMultiPV{1};
std::atomic<int> configuredInfoIntervalMs{100};
std::atomic<uint64_t> configuredNodeLimit{0};
std::atomic<long long> lastLiveInfoElapsedMs{-1};
static std::vector<Move> restrictedRootMoves;
static bool restrictRootMoves = false;

std::atomic<uint64_t> nodeCounter{0};
std::atomic<uint64_t> timeCheckCounter{0};
std::atomic<int> selectiveDepth[MAX_THREADS]{};

static void updateSelectiveDepth(int ply, int threadId)
{
    if (threadId < 0 || threadId >= MAX_THREADS)
        return;

    // Root child is searched with ply=0, so report it as selective depth 1.
    const int candidate = ply + 1;
    int current = selectiveDepth[threadId].load(std::memory_order_relaxed);
    while (current < candidate &&
           !selectiveDepth[threadId].compare_exchange_weak(
               current, candidate, std::memory_order_relaxed))
    {
    }
}


// Returns true if the search should stop right now.
// Cheap on almost every call - only actually queries the
// clock once every 2048 nodes. Safe to call from multiple
// threads: stopSearch/nodeCounter are atomic.
bool checkTime()
{
    // An explicit UCI stop must interrupt both timed searches and
    // `go infinite`. Check the shared stop flag before the time-control
    // early return; otherwise an unlimited search becomes un-stoppable
    // and option changes that join the worker can deadlock indefinitely.
    if (stopSearch.load(std::memory_order_relaxed))
        return true;

    const uint64_t nodeLimit = configuredNodeLimit.load(std::memory_order_relaxed);
    if (nodeLimit != 0 &&
        nodeCounter.load(std::memory_order_relaxed) >= nodeLimit)
    {
        stopSearch.store(true, std::memory_order_relaxed);
        return true;
    }

    if (!timeControlEnabled.load(std::memory_order_acquire))
        return false;

    // Poll the clock every 512 search checks. This keeps clock control
    // responsive while avoiding a clock query at every search node.
    const uint64_t n = timeCheckCounter.fetch_add(1, std::memory_order_relaxed);
    if ((n & 511ULL) == 0 && Clock::now() >= searchDeadline)
        stopSearch.store(true, std::memory_order_relaxed);

    return stopSearch.load(std::memory_order_relaxed);
}


// ------------------------------------------------------------
// Shared search-timing setup, called ONCE (not per-thread)
// before any search threads are spawned.
// ------------------------------------------------------------

void beginSearchTiming(long long timeLimitMs, bool pondering)
{
    stopSearch.store(false, std::memory_order_relaxed);
    nodeCounter.store(0, std::memory_order_relaxed);
    timeCheckCounter.store(0, std::memory_order_relaxed);
    for (auto& value : selectiveDepth)
        value.store(0, std::memory_order_relaxed);

    searchStartTime = Clock::now();
    lastLiveInfoElapsedMs.store(-1, std::memory_order_relaxed);
    pendingPonderTimeLimitMs = (pondering ? timeLimitMs : -1);
    timeControlEnabled.store(false, std::memory_order_relaxed);

    if (!pondering && timeLimitMs >= 0)
    {
        searchDeadline = searchStartTime + std::chrono::milliseconds(timeLimitMs);
        timeControlEnabled.store(true, std::memory_order_release);
    }
}

bool activatePonderTiming()
{
    if (pendingPonderTimeLimitMs < 0)
        return false;

    // Establish a fresh deadline from the instant ponderhit is received.
    // Pondering time must not consume the player's actual clock allocation.
    searchDeadline = Clock::now() +
                     std::chrono::milliseconds(pendingPonderTimeLimitMs);
    pendingPonderTimeLimitMs = -1;
    timeControlEnabled.store(true, std::memory_order_release);
    return true;
}

void setDetailedInfo(bool enabled)
{
    detailedInfoEnabled.store(enabled, std::memory_order_relaxed);
}

void setMultiPV(int count)
{
    if (count < 1) count = 1;
    if (count > 32) count = 32;
    configuredMultiPV.store(count, std::memory_order_relaxed);
}

void setInfoInterval(int intervalMs)
{
    if (intervalMs < 0) intervalMs = 0;
    if (intervalMs > 5000) intervalMs = 5000;
    configuredInfoIntervalMs.store(intervalMs, std::memory_order_relaxed);
}

void setNodeLimit(uint64_t limit)
{
    configuredNodeLimit.store(limit, std::memory_order_relaxed);
}

void setRootSearchMoves(const std::vector<Move>& moves, bool restricted)
{
    restrictedRootMoves = moves;
    restrictRootMoves = restricted;
}


void requestSearchStop()
{
    stopSearch.store(true, std::memory_order_relaxed);
}

// Node counter snapshot for the bench command (only meaningful while a
// search is running or right after it finished).
uint64_t nodesSearched()
{
    return nodeCounter.load(std::memory_order_relaxed);
}


// ------------------------------------------------------------
// Piece values
// ------------------------------------------------------------

// Signed history with gravity: successful quiet moves rise, failed quiet
// candidates fall, and every entry remains bounded. This avoids the old
// positive-only accumulation, which made mediocre moves permanently "hot".
static void updateHistoryScore(int& entry, int bonus) noexcept
{
    constexpr int kHistoryLimit = 16384;
    constexpr int kMaximumBonus = 2048;
    bonus = std::clamp(bonus, -kMaximumBonus, kMaximumBonus);
    const int magnitude = bonus < 0 ? -bonus : bonus;
    entry += bonus - (entry * magnitude) / kHistoryLimit;
    entry = std::clamp(entry, -kHistoryLimit, kHistoryLimit);
}

int getPieceValue(int pieceType)
{
    switch (pieceType)
    {
        case PAWN:   return 100;
        case KNIGHT: return 320;
        case BISHOP: return 330;
        case ROOK:   return 500;
        case QUEEN:  return 900;
        case KING:   return 10000;
        default:     return 0;
    }
}

// ------------------------------------------------------------
// Mate score helpers
// ------------------------------------------------------------
static const int SEARCH_MATE = 1000000;
static const int SEARCH_MATE_THRESHOLD = 900000;
// Safe infinite bound for alpha/beta windows. INT_MIN itself cannot be a
// negamax bound (-INT_MIN is UB when the child negates the window), and
// INT_MIN+1 still overflows once mixed with ordinary scores.
static const int INF_SCORE = SEARCH_MATE + MAX_PLY;

static int adjustMateScoreForTTStore(int score, int ply)
{
    if (score > SEARCH_MATE_THRESHOLD)
        return score + ply;

    if (score < -SEARCH_MATE_THRESHOLD)
        return score - ply;

    return score;
}


// ------------------------------------------------------------
// Move ordering
// ------------------------------------------------------------

int scoreMoveForOrdering(
    const Board& board,
    const Move& move,
    int color,
    int threadId = 0
)
{
    // Captures AND promotions go through SEE.
    // Quiet moves fall through to history.
    if (move.captured != NONE || move.promotion != NONE)
    {
        int seeValue = seeForOrdering(board, move);

        if (seeValue >= 0)
        {
            // Winning/equal captures are ordered primarily by SEE, then
            // MVV-LVA, with capture history resolving recurring exchanges.
            int learnedHistory = 0;
            if (move.captured >= PAWN && move.captured <= KING &&
                move.piece >= PAWN && move.piece <= KING &&
                threadId >= 0 && threadId < MAX_THREADS &&
                color >= 0 && color < 2) {
                learnedHistory = captureHistory[threadId][color]
                    [move.piece][move.captured][move.to] / 8;
            }
            return 1000000
                 + seeValue * 10
                 + getPieceValue(move.captured)
                 + learnedHistory;
        }
        else
        {
            // Keep every losing capture below the signed quiet-history range.
            return -1000000 + seeValue;
        }
    }

    return historyTable[threadId][color][move.from][move.to];
}


void orderMoves(
    const Board& board,
    std::vector<Move>& moves,
    int color,
    int threadId = 0
)
{
    struct ScoredMove
    {
        Move move;
        int score;
        size_t originalIndex;
    };

    std::vector<ScoredMove> scored;
    scored.reserve(moves.size());
    for (size_t i = 0; i < moves.size(); ++i)
    {
        scored.push_back(ScoredMove{
            moves[i], scoreMoveForOrdering(board, moves[i], color, threadId), i});
    }

    std::sort(scored.begin(), scored.end(),
        [](const ScoredMove& a, const ScoredMove& b)
        {
            if (a.score != b.score)
                return a.score > b.score;
            return a.originalIndex < b.originalIndex;
        });

    for (size_t i = 0; i < scored.size(); ++i)
        moves[i] = scored[i].move;
}


// ------------------------------------------------------------
// Quiescence Search
// ------------------------------------------------------------

static int evaluateQuiescenceBoard(const Board& board)
{
    return evaluateBoard(board);
}

int quiescence(
    Board& board,
    MoveGenerator& generator,
    int alpha,
    int beta,
    int ply,
    int qDepth,
    int threadId,
    bool inNullMoveTree
)
{
    updateSelectiveDepth(ply, threadId);
    nodeCounter.fetch_add(1, std::memory_order_relaxed);

    if (checkTime())
        return 0;

    bool inCheck = isSquareAttacked(
        board,
        __builtin_ctzll(
            board.isWhiteToMove()
                ? board.getWhiteKing()
                : board.getBlackKing()
        ),
        !board.isWhiteToMove()
    );

    std::vector<Move> moves;
    if (inCheck) {
        moves = generator.generateLegalMoves(board);
        if (moves.empty())
            return -SEARCH_MATE + ply;
    }

    // Checkmate takes precedence over a claimable 50-move/repetition draw.
    // We therefore establish that an in-check side has at least one legal
    // evasion before returning a draw score.
    if (board.getHalfmoveClock() >= 100 ||
        (!inNullMoveTree && board.isRepetition()))
        return 0;

    // The quiescence-depth cap must not stand pat while in check. Permit
    // check evasions beyond the nominal cap, bounded by the absolute ply cap.
    if (qDepth >= MAX_QUIESCENCE_DEPTH && !inCheck)
        return evaluateQuiescenceBoard(board);

    if (ply >= MAX_PLY - 1)
    {
        if (!inCheck)
            return evaluateQuiescenceBoard(board);

        int bestAtPlyLimit = -INF_SCORE;
        for (const Move& evasion : moves)
        {
            const UndoInfo undo = board.makeMove(
                evasion.from, evasion.to, evasion.promotion);
            const int score = -evaluateQuiescenceBoard(board);
            board.unmakeMove(evasion.from, evasion.to, undo);
            bestAtPlyLimit = std::max(bestAtPlyLimit, score);
        }
        return bestAtPlyLimit;
    }

    int standPat = 0;

    if (!inCheck)
    {
        standPat = evaluateQuiescenceBoard(board);

        if (standPat >= beta)
            return beta;

        if (standPat > alpha)
            alpha = standPat;

        // Pseudo-legal captures and promotions, filtered down before sorting.
        // The old legal-capture generator made and unmade every capture once
        // purely to validate it, and then the loop below made the same moves a
        // second time. Legality is now checked after the single makeMove in
        // the loop below.
        moves = generator.generateMoves(board);
        moves.erase(
            std::remove_if(
                moves.begin(),
                moves.end(),
                [](const Move& m)
                {
                    return (m.captured == NONE && m.promotion == NONE) ||
                           m.captured == KING ||
                           m.from < 0 || m.to < 0;
                }
            ),
            moves.end()
        );
    }

    orderMoves(board, moves, board.isWhiteToMove() ? 0 : 1, threadId);

    const int DELTA_MARGIN = 200;

    for (const Move& move : moves)
    {
        // Delta and SEE pruning must preserve checking captures. A sacrifice
        // can be tactically decisive even when its immediate exchange value
        // is negative, so establish check status only when a pruning rule
        // would otherwise discard the move.
        bool checkStatusKnown = false;
        bool givesCheck = false;
        const auto ensureCheckStatus = [&]()
        {
            if (checkStatusKnown)
                return;
            const UndoInfo probeUndo = board.makeMove(
                move.from, move.to, move.promotion);
            const uint64_t enemyKing = board.isWhiteToMove()
                ? board.getWhiteKing() : board.getBlackKing();
            givesCheck = enemyKing != 0 && isSquareAttacked(
                board, __builtin_ctzll(enemyKing), !board.isWhiteToMove());
            board.unmakeMove(move.from, move.to, probeUndo);
            checkStatusKnown = true;
        };

        if (!inCheck && move.captured != NONE)
        {
            int bestCase = standPat + getPieceValue(move.captured) + DELTA_MARGIN;
            if (move.promotion != NONE)
                bestCase += getPieceValue(QUEEN) - getPieceValue(PAWN);

            if (bestCase <= alpha)
            {
                ensureCheckStatus();
                if (!givesCheck)
                    continue;
            }
        }

        // SEE is a selective exchange estimate, not a proof of tactical
        // irrelevance. Preserve checks even when the static exchange is bad.
        if (!inCheck && move.promotion == NONE && move.captured != NONE &&
            !seeGE(board, move, 0))
        {
            ensureCheckStatus();
            if (!givesCheck)
                continue;
        }

        UndoInfo undo =
            board.makeMove(
                move.from,
                move.to,
                move.promotion
            );

        // Pseudo-legal filter: skip moves that leave our own king attacked.
        // After makeMove the side to move is the opponent, so the mover is
        // the other colour.
        {
            const bool moverWasWhite = !board.isWhiteToMove();
            const uint64_t moverKing = moverWasWhite
                ? board.getWhiteKing()
                : board.getBlackKing();

            if (moverKing == 0 ||
                isSquareAttacked(
                    board,
                    __builtin_ctzll(moverKing),
                    !moverWasWhite
                ))
            {
                board.unmakeMove(
                    move.from,
                    move.to,
                    undo
                );
                continue;
            }
        }

        int score =
            -quiescence(
                board,
                generator,
                -beta,
                -alpha,
                ply + 1,
                qDepth + 1,
                threadId,
                inNullMoveTree
            );

        board.unmakeMove(
            move.from,
            move.to,
            undo
        );

        if (score >= beta)
            return beta;

        if (score > alpha)
            alpha = score;
    }

    return alpha;
}


// ------------------------------------------------------------
// Negamax
// ------------------------------------------------------------

int negamax(
    Board& board,
    MoveGenerator& generator,
    int depth,
    int alpha,
    int beta,
    int ply,
    bool allowNullMove,
    int threadId = 0,
    Move lastMove = {-1, -1, NONE, NONE, NONE, FLAG_NONE},
    bool inNullMoveTree = false,
    int extensionsRemaining = 1
)
{
    updateSelectiveDepth(ply, threadId);
    if (depth > 0)
        nodeCounter.fetch_add(1, std::memory_order_relaxed);

    // --------------------------------------------------------
    // Time check
    // --------------------------------------------------------

    if (checkTime())
        return 0;

    if (ply >= MAX_PLY - 1)
        return quiescence(board, generator, alpha, beta, ply, 0, threadId,
                          inNullMoveTree);

    // --------------------------------------------------------
    // Leaf node
    // --------------------------------------------------------

    if (depth == 0)
        return quiescence(
            board,
            generator,
            alpha,
            beta,
            ply,
            0,
            threadId,
            inNullMoveTree
        );


    // --------------------------------------------------------
    // Check detection
    // --------------------------------------------------------

    bool inCheck = isSquareAttacked(
        board,
        __builtin_ctzll(
            board.isWhiteToMove()
                ? board.getWhiteKing()
                : board.getBlackKing()
        ),
        !board.isWhiteToMove()
    );

    // In-check positions are generated before the TT probe so a forced
    // single legal evasion can receive a selective extension and checkmate
    // cannot be hidden by an old transposition bound. We deliberately avoid
    // extending checks with multiple evasions: that policy expanded the tree
    // too aggressively in fixed-depth tests.
    std::vector<Move> moves;
    if (inCheck) {
        moves = generator.generateLegalMoves(board);
        if (moves.empty())
            return -SEARCH_MATE + ply;
        if (moves.size() == 1 && extensionsRemaining > 0) {
            ++depth;
            --extensionsRemaining;
        }
    }

    // A legal mate is terminal even when the halfmove clock or repetition
    // condition is also present. Only return a draw after ruling out mate.
    if (board.getHalfmoveClock() >= 100 ||
        (!inNullMoveTree && board.isRepetition()))
        return 0;

    // Principal-variation nodes have a genuine window wider than a null
    // window. Static pruning is kept out of these nodes because they define
    // the best line rather than merely testing a cutoff candidate.
    const bool pvNode = (beta - alpha) > 1;

    // --------------------------------------------------------
    // Transposition Table (probe early)
    // --------------------------------------------------------
    // Probing here lets us reuse the stored static eval
    // (avoids a full evaluate() call) and lets us bail
    // out before doing razoring / null-move work on a
    // node we already understand.

    uint64_t hash = board.getZobristHash();

    int ttScore = 0;
    Move ttMove{-1, -1, NONE, NONE, NONE, FLAG_NONE};
    int ttStaticEval = INT_MIN;

    if (ttProbe(
        hash,
        depth,
        alpha,
        beta,
        ply,
        ttScore,
        ttMove,
        ttStaticEval))
    {
        // A TT cutoff is only sound when this node is not itself drawn by
        // the 50-move rule / repetition. The draw checks above normally
        // catch those first, but a TT entry written at a different path
        // length can still produce a cutoff here that hides a draw.
        // The halfmove clock is not part of the Zobrist key. A cached score
        // from a low-clock path can therefore be wrong near the 50-move
        // boundary. Keep TT move/static-eval reuse, but refuse score cutoffs
        // once the current path has reached the final ten reversible plies.
        if (board.getHalfmoveClock() < 90 && !board.isRepetition())
            return ttScore;
    }

    // --------------------------------------------------------
    // Internal iterative reduction
    // --------------------------------------------------------
    // Without a TT move, ordering at this node relies on killers/history only
    // and will be poor. Searching one or two plies shallower first fills the
    // TT below this node cheaply, so a later visit orders well at full depth.
    if (!inCheck &&
        depth >= 4 && ttMove.from == -1)
    {
        depth -= pvNode ? 1 : 2;
        if (depth < 1)
            depth = 1;
    }

    // Pseudo-legal generation when not in check. Every move is made exactly
    // once below and skipped there if it leaves our king attacked. The old
    // legal-move pre-pass made and unmade every move once just to validate it,
    // and then the move loop made the same moves a second time - roughly half
    // of all makeMove calls were pure overhead. Stalemates now surface after
    // the move loop, when no legal move was found (the same terminal
    // blindness already accepted by the quiescence stand pat at leaves).
    if (!inCheck)
        moves = generator.generateMoves(board);

    // --------------------------------------------------------
    // Static evaluation
    // --------------------------------------------------------
    // Reuse the TT value if we have one, otherwise compute
    // it. ttStaticEval is INT_MIN only when there was no
    // matching TT entry at all.

    int staticEval = (ttStaticEval != INT_MIN)
        ? ttStaticEval
        : evaluateBoard(board);

    // Static pruning and null-move assumptions are least reliable in
    // minor-piece endings, where zugzwang and king triangulation are common.
    // Keep those heuristics for positions containing a rook or queen.
    const uint64_t sideMajorMaterial = board.isWhiteToMove()
        ? (board.getWhiteRooks() | board.getWhiteQueens())
        : (board.getBlackRooks() | board.getBlackQueens());

// --------------------------------------------------------
// Razoring
// --------------------------------------------------------
//
// At shallow depths, if the static evaluation is far
// below alpha, the position is unlikely to improve enough
// through a normal search.
//
// We therefore jump directly to quiescence. If even the
// tactical position cannot reach alpha, there is no need
// to search the full move tree.
//
// Conservative first implementation:
//   - depth <= 2
//   - never when in check
//   - static evaluation must be substantially below alpha
//

    // --------------------------------------------------------
    // Reverse Futility Pruning (static null move)
    // --------------------------------------------------------
    // If our static eval is far above beta, we're confident
    // the opponent can't drag us back down - just return
    // the eval as a fail-high.
    //
    // Guards:
    //   - depth <= 6      beyond this, tactics dominate
    //   - not in check    every reply matters
    //   - not PvNode      we don't know pv here, so no
    //                     additional restriction
    //
    // Margin scales linearly with depth so we're more
    // conservative at deeper searches (where tactics are
    // more likely to swing the eval).
    //
    if (!pvNode && !inCheck && sideMajorMaterial != 0 && depth <= 6)
    {
        int rfpMargin = 80 * depth;

        const int margin_excess = staticEval - rfpMargin - beta;
        if (margin_excess >= 0)
        {
            return staticEval;
        }
    }


if (!pvNode && !inCheck &&
    sideMajorMaterial != 0 &&
    depth <= 2)
{
    int razorMargin =
        250 + 150 * depth;

    const int margin_deficit = alpha - (staticEval + razorMargin);
    if (margin_deficit >= 0)
    {
        int razorScore =
            quiescence(
                board,
                generator,
                alpha,          // same position and same side-to-move:
                beta,           // retain this node's alpha-beta orientation
                ply,            // verdict must not depend on that window
                0,
                threadId,
                inNullMoveTree
            );

        if (razorScore <= alpha)
            return razorScore;
    }
}

    // --------------------------------------------------------
    // Null Move Pruning with verification
    // --------------------------------------------------------

    if (!pvNode &&
        allowNullMove &&
        depth >= 3 &&
        !inCheck &&
        sideMajorMaterial != 0 &&
        staticEval >= beta)
    {
        int reduction = 2 + depth / 4;

        board.makeNullMove();

        int nullScore =
            -negamax(
                board,
                generator,
                depth - 1 - reduction,
                -beta,
                -beta + 1,
                ply + 1,
                false,
                threadId,
                lastMove,
                true,
                extensionsRemaining
            );

        board.unmakeNullMove();

        if (nullScore >= beta)
        {
            // ------------------------------------------------
            // Verification search
            // ------------------------------------------------
            // A null-move cutoff can be wrong in zugzwang
            // positions (endgame, blockade, etc). At high
            // enough depth, do a shallow real search from
            // the SAME position (no null move allowed) and
            // only trust the cutoff if the verification also
            // fails high.
            //
            // The verification uses allowNullMove = false,
            // so it can't recursively trigger null-move
            // pruning and loop forever.
            //
            if (depth >= 12)
            {
                int verifyDepth = depth / 3;

                if (verifyDepth < 1)
                    verifyDepth = 1;

                int verifyScore =
                    negamax(
                        board,
                        generator,
                        verifyDepth,
                        beta - 1,
                        beta,
                        ply,
                        false,
                        threadId,
                        lastMove,
                        inNullMoveTree,
                        extensionsRemaining
                    );

                if (verifyScore >= beta)
                    return beta;

                // Verification failed - fall through and
                // search this node normally.
            }
            else
            {
                return beta;
            }
        }
    }

    // --------------------------------------------------------
    // Move ordering
    // --------------------------------------------------------

    orderMoves(board, moves, board.isWhiteToMove() ? 0 : 1, threadId);


    // Killer moves
    if (ply < MAX_PLY)
    {
        for (int i = 1; i >= 0; i--)
        {
            if (killerMoves[threadId][ply][i].from == -1)
                continue;

            for (size_t j = 0; j < moves.size(); j++)
            {
                if (
                    moves[j].from ==
                        killerMoves[threadId][ply][i].from &&

                    moves[j].to ==
                        killerMoves[threadId][ply][i].to &&

                    moves[j].promotion ==
                        killerMoves[threadId][ply][i].promotion
                )
                {
                    std::swap(moves[0], moves[j]);
                    break;
                }
            }
        }
    }

    // Counter-move heuristic
    if (lastMove.from != -1)
    {
        Move counter =
            counterMoves[threadId][lastMove.from][lastMove.to];

        if (counter.from != -1)
        {
            for (size_t j = 0; j < moves.size(); j++)
            {
                if (
                    moves[j].from == counter.from &&
                    moves[j].to == counter.to &&
                    moves[j].promotion == counter.promotion
                )
                {
                    std::swap(moves[0], moves[j]);
                    break;
                }
            }
        }
    }


    // TT move
    if (ttMove.from != -1)
    {
        for (size_t i = 0; i < moves.size(); i++)
        {
            if (
                moves[i].from == ttMove.from &&
                moves[i].to == ttMove.to &&
                moves[i].promotion == ttMove.promotion
            )
            {
                std::swap(moves[0], moves[i]);
                break;
            }
        }
    }


    // --------------------------------------------------------
    // Search moves
    // --------------------------------------------------------

    int bestScore = INT_MIN;

    // Pseudo-legal move lists may contain moves that leave the king in check;
    // bestMoveAtThisNode only becomes valid once a legal move has actually
    // been searched. Count searched (legal) moves so the pruning heuristics
    // below keep their "never prune the first move" guarantee even when early
    // candidates turn out to be illegal.
    Move bestMoveAtThisNode{-1, -1, NONE, NONE, NONE, FLAG_NONE};
    size_t madeMoves = 0;

    int originalAlpha = alpha;
    const uint64_t movingSidePawns = board.isWhiteToMove()
        ? board.getWhitePawns() : board.getBlackPawns();

    // At most 218 legal moves exist in orthodox chess. Store only compact
    // from/to squares on the stack so cutoff maluses need no heap allocation.
    std::array<uint8_t, 256> triedQuietFrom;
    std::array<uint8_t, 256> triedQuietTo;
    size_t triedQuietCount = 0;
    std::array<uint8_t, 256> triedCaptureFrom;
    std::array<uint8_t, 256> triedCaptureTo;
    std::array<uint8_t, 256> triedCapturePiece;
    std::array<uint8_t, 256> triedCaptureVictim;
    size_t triedCaptureCount = 0;

    for (size_t moveIndex = 0;
         moveIndex < moves.size();
         moveIndex++)
    {
        const Move& move = moves[moveIndex];

        // Colour-to-move index used by the history table.
        // Constant across the loop, but cheap enough to
        // compute here - the compiler will hoist it.
        int moveColor = board.isWhiteToMove() ? 0 : 1;

        int moveHistory =
            historyTable[threadId][moveColor][move.from][move.to];

        // A move's history is considered "hot" if it has
        // already caused beta cutoffs many times at this
        // color. Hot moves are protected from every
        // pruning heuristic below. Tunable: raise to
        // prune more, lower to protect more.
        const int HISTORY_PRUNE_GATE = 2000;

        bool isHistoryHot = (moveHistory >= HISTORY_PRUNE_GATE);


        // ----------------------------------------------------
        // Determine whether this move is quiet
        // ----------------------------------------------------

        bool isQuiet =
            move.captured == NONE &&
            move.promotion == NONE &&
            move.flags == FLAG_NONE;
        const bool isPawnMove =
            (movingSidePawns & (uint64_t{1} << move.from)) != 0;

        // The check-extension budget is carried down this move. Recapture
        // extensions were tested but removed: they expanded the search tree
        // too aggressively in the fixed-depth suite without a proven Elo gain.
        const int childDepth = depth - 1;
        const int childExtensionsRemaining = extensionsRemaining;

        // ----------------------------------------------------
        // Determine whether this is a killer move
        // ----------------------------------------------------

        bool isKiller = false;

        if (ply < MAX_PLY)
        {
            bool killer0 =
                killerMoves[threadId][ply][0].from == move.from &&
                killerMoves[threadId][ply][0].to == move.to &&
                killerMoves[threadId][ply][0].promotion == move.promotion;

            bool killer1 =
                killerMoves[threadId][ply][1].from == move.from &&
                killerMoves[threadId][ply][1].to == move.to &&
                killerMoves[threadId][ply][1].promotion == move.promotion;

            isKiller = killer0 || killer1;
        }


        // ----------------------------------------------------
        // Futility Pruning
        // ----------------------------------------------------
        //
        // Only prune later quiet moves at shallow depths.
        //
        // The first move is never pruned because it is the
        // principal candidate produced by move ordering.
        //
        // Killer moves are protected because they have already
        // proven useful as tactical quiet moves.
        //
        // Checking moves are also protected. Since a quiet move
        // can still give check, we make the move temporarily,
        // test the opponent king, and immediately unmake it
        // when the move is futile.
        //
        // This is intentionally conservative:
        //
        //   staticEval + margin <= alpha
        //
        // means even giving this move a reasonable positional
        // improvement is unlikely to raise the score above
        // alpha.
        //

        const bool futilityCandidate =
            !pvNode &&
            depth <= 3 &&
            madeMoves > 0 &&
            isQuiet &&
            !isPawnMove &&
            !isKiller &&
            !isHistoryHot &&
            !inCheck &&
            sideMajorMaterial != 0;

        const bool lateMovePruneCandidate =
            !pvNode &&
            !inCheck &&
            depth <= 4 &&
            isQuiet &&
            !isPawnMove &&
            !isKiller &&
            !isHistoryHot &&
            sideMajorMaterial != 0 &&
            madeMoves >= static_cast<size_t>(4 + 2 * depth);

        bool precheckedGivesCheck = false;
        bool checkStatusKnown = false;
        const int futilityMargin = 100 + 120 * depth;
        const int futilityMarginDeficit =
            alpha - (staticEval + futilityMargin);
        bool futilityScoreAllowsPrune =
            futilityCandidate && futilityMarginDeficit >= 0;

        if (futilityScoreAllowsPrune || lateMovePruneCandidate)
        {
            const UndoInfo probeUndo = board.makeMove(
                move.from, move.to, move.promotion);
            precheckedGivesCheck = isSquareAttacked(
                board,
                __builtin_ctzll(board.isWhiteToMove()
                    ? board.getWhiteKing() : board.getBlackKing()),
                !board.isWhiteToMove());
            board.unmakeMove(move.from, move.to, probeUndo);
            checkStatusKnown = true;
        }

        if (futilityScoreAllowsPrune && !precheckedGivesCheck)
            continue;

        // Do not prune quiet checks or pawn advances. Both are important
        // tactical/strategic resources, particularly in pawn endings.
        if (lateMovePruneCandidate && !precheckedGivesCheck)
            continue;

        // ----------------------------------------------------
        // Make move
        // ----------------------------------------------------

        UndoInfo undo =
            board.makeMove(
                move.from,
                move.to,
                move.promotion
            );

        // Pseudo-legal filter: skip moves that leave our own king attacked.
        // Castling needs no extra care here - the generator only emits
        // castling whose full king path is unattacked. After makeMove the
        // side to move is the opponent, so the mover is the other colour.
        {
            const bool moverWasWhite = !board.isWhiteToMove();
            const uint64_t moverKing = moverWasWhite
                ? board.getWhiteKing()
                : board.getBlackKing();

            if (moverKing == 0 ||
                isSquareAttacked(
                    board,
                    __builtin_ctzll(moverKing),
                    !moverWasWhite
                ))
            {
                board.unmakeMove(
                    move.from,
                    move.to,
                    undo
                );
                continue;
            }

            ++madeMoves;
        }

        const bool givesCheck = checkStatusKnown
            ? precheckedGivesCheck
            : isSquareAttacked(
                board,
                __builtin_ctzll(board.isWhiteToMove()
                    ? board.getWhiteKing() : board.getBlackKing()),
                !board.isWhiteToMove());

        int score;


        // ----------------------------------------------------
        // PVS + Late Move Reduction
        // ----------------------------------------------------
        //
        // Move 0 gets a full-width search.
        //
        // Later moves are first searched with a null window.
        // Quiet late moves can receive LMR.
        //
        // If the reduced search beats alpha, it is verified
        // at full depth.
        //
        // If the scout search beats alpha but does not reach
        // beta, a full PVS re-search obtains the exact score.
        //

        if (moveIndex == 0)
        {
            // --------------------------------------------
            // First move - full window, full depth
            // --------------------------------------------

            score =
                -negamax(
                    board,
                    generator,
                    childDepth,
                    -beta,
                    -alpha,
                    ply + 1,
                    true,
                    threadId,
                    move,
                    inNullMoveTree,
                    childExtensionsRemaining
                );
        }
        else
        {
            // --------------------------------------------
            // Late Move Reduction
            // --------------------------------------------

            bool doLMR =
                depth >= 3 &&
                madeMoves >= 3 &&
                isQuiet &&
                !isPawnMove &&
                !givesCheck &&
                !isKiller &&
                !isHistoryHot &&
                (!pvNode || (depth >= 5 && moveIndex >= 5));

            int reduction = 0;

            if (doLMR)
            {
                reduction = 1;

                // Larger reductions are reserved for clearly late moves at
                // non-PV nodes. Avoid the old unconditional 2/3-ply drops,
                // which could erase useful quiet resources before they were
                // searched at their nominal depth.
                if (!pvNode && depth >= 7 && moveIndex >= 8 && moveHistory <= 0)
                    reduction = 2;

                if (!pvNode && depth >= 11 && moveIndex >= 12 && moveHistory <= -2000)
                    reduction = 3;
            }

            int searchDepth =
                childDepth - reduction;

            if (searchDepth < 0)
                searchDepth = 0;


            // --------------------------------------------
            // Scout search
            // --------------------------------------------

            score =
                -negamax(
                    board,
                    generator,
                    searchDepth,
                    -alpha - 1,
                    -alpha,
                    ply + 1,
                    true,
                    threadId,
                    move,
                    inNullMoveTree,
                    childExtensionsRemaining
                );


            // --------------------------------------------
            // Reduced move did not fail low (score > alpha):
            // re-verify at full depth with the SAME null window,
            // never the full window (that would defeat PVS).
            // --------------------------------------------

            if (reduction > 0 && score > alpha)
            {
                score =
                    -negamax(
                        board,
                        generator,
                        childDepth,
                        -alpha - 1,
                        -alpha,
                        ply + 1,
                        true,
                        threadId,
                        move,
                        inNullMoveTree,
                        childExtensionsRemaining
                    );
            }


            // --------------------------------------------
            // Scout search beat alpha:
            // full PVS re-search.
            // --------------------------------------------

            if (score > alpha && score < beta)
            {
                score =
                    -negamax(
                        board,
                        generator,
                        childDepth,
                        -beta,
                        -alpha,
                        ply + 1,
                        true,
                        threadId,
                        move,
                        inNullMoveTree,
                        childExtensionsRemaining
                    );
            }
        }


        // ----------------------------------------------------
        // Unmake move
        // ----------------------------------------------------

        board.unmakeMove(
            move.from,
            move.to,
            undo
        );

        if (isQuiet && triedQuietCount < triedQuietFrom.size())
        {
            triedQuietFrom[triedQuietCount] = static_cast<uint8_t>(move.from);
            triedQuietTo[triedQuietCount] = static_cast<uint8_t>(move.to);
            ++triedQuietCount;
        }
        else if (move.captured != NONE && triedCaptureCount < triedCaptureFrom.size() &&
                 move.piece >= PAWN && move.piece <= KING &&
                 move.captured >= PAWN && move.captured <= KING)
        {
            triedCaptureFrom[triedCaptureCount] = static_cast<uint8_t>(move.from);
            triedCaptureTo[triedCaptureCount] = static_cast<uint8_t>(move.to);
            triedCapturePiece[triedCaptureCount] = static_cast<uint8_t>(move.piece);
            triedCaptureVictim[triedCaptureCount] = static_cast<uint8_t>(move.captured);
            ++triedCaptureCount;
        }


        // ----------------------------------------------------
        // Best score / move
        // ----------------------------------------------------

        if (score > bestScore)
        {
            bestScore = score;
            bestMoveAtThisNode = move;
        }


        // ----------------------------------------------------
        // Alpha update
        // ----------------------------------------------------

        if (score > alpha)
            alpha = score;


        // ----------------------------------------------------
        // Beta cutoff
        // ----------------------------------------------------

        if (alpha >= beta)
        {
            const int captureHistoryBonus = std::min(2048, depth * depth * 32);
            for (size_t tried = 0; tried < triedCaptureCount; ++tried)
            {
                const int triedFrom = triedCaptureFrom[tried];
                const int triedTo = triedCaptureTo[tried];
                const int triedPiece = triedCapturePiece[tried];
                const int triedVictim = triedCaptureVictim[tried];
                if (triedFrom == move.from && triedTo == move.to &&
                    move.captured != NONE)
                    continue;
                updateHistoryScore(
                    captureHistory[threadId][moveColor][triedPiece][triedVictim][triedTo],
                    -(captureHistoryBonus / 2));
            }
            if (move.captured != NONE && move.piece >= PAWN && move.piece <= KING &&
                move.captured >= PAWN && move.captured <= KING)
            {
                updateHistoryScore(
                    captureHistory[threadId][moveColor][move.piece][move.captured][move.to],
                    captureHistoryBonus);
            }

            // When a tactical move cuts off, previously searched quiets still
            // receive a modest malus. For a quiet cutoff, the winning move is
            // excluded from that malus and receives the positive update below.
            if (!isQuiet)
            {
                const int historyMalus = -std::min(1024, depth * depth * 16);
                for (size_t tried = 0; tried < triedQuietCount; ++tried)
                {
                    const int triedFrom = triedQuietFrom[tried];
                    const int triedTo = triedQuietTo[tried];
                    updateHistoryScore(
                        historyTable[threadId][moveColor][triedFrom][triedTo],
                        historyMalus);
                }
            }

            // Quiet move that caused a beta cutoff becomes a killer, counter
            // move, and a strongly rewarded history candidate.
            if (
                move.captured == NONE &&
                move.promotion == NONE &&
                move.flags == FLAG_NONE
            )
            {
                if (ply < MAX_PLY)
                {
                    if (
                        !(killerMoves[threadId][ply][0].from == move.from &&
                          killerMoves[threadId][ply][0].to == move.to &&
                          killerMoves[threadId][ply][0].promotion == move.promotion)
                    )
                    {
                        killerMoves[threadId][ply][1] =
                            killerMoves[threadId][ply][0];

                        killerMoves[threadId][ply][0] =
                            move;
                    }
                }

                // Reward the quiet move that caused the cutoff and penalize
                // the earlier quiet candidates that failed to do so.
                const int historyBonus = std::min(2048, depth * depth * 32);
                for (size_t tried = 0; tried < triedQuietCount; ++tried)
                {
                    const int triedFrom = triedQuietFrom[tried];
                    const int triedTo = triedQuietTo[tried];
                    if (triedFrom == move.from && triedTo == move.to)
                        continue;
                    updateHistoryScore(
                        historyTable[threadId][moveColor][triedFrom][triedTo],
                        -(historyBonus / 2));
                }
                updateHistoryScore(
                    historyTable[threadId][moveColor][move.from][move.to],
                    historyBonus);

                // Counter-move update: this quiet move just
                // refuted the opponent's lastMove.
                if (lastMove.from != -1)
                {
                    counterMoves[threadId][lastMove.from][lastMove.to]
                        = move;
                }
            }

            break;
        }
    }

    // --------------------------------------------------------
    // Stalemate detection
    // --------------------------------------------------------
    // No legal move was actually searched. In check this cannot happen
    // (legal evasions were generated up front and the first one is always
    // searched); outside check it means every pseudo-legal move left our
    // king attacked: stalemate, score 0. Excluded-move (singular) searches
    // skip moves by design, so they fall through with their ordinary bound.
    if (madeMoves == 0 && !inCheck)
        return 0;

    // --------------------------------------------------------
    // TT bound type
    // --------------------------------------------------------

    int flag;

    if (bestScore <= originalAlpha)
    {
        flag = TT_UPPERBOUND;
    }
    else if (bestScore >= beta)
    {
        flag = TT_LOWERBOUND;
    }
    else
    {
        flag = TT_EXACT;
    }


    // --------------------------------------------------------
    // Store in TT
    // --------------------------------------------------------

    if (!stopSearch.load(std::memory_order_relaxed))
    {
        int ttScoreToStore =
            adjustMateScoreForTTStore(bestScore, ply);

        ttStore(
            hash,
            depth,
            ttScoreToStore,
            flag,
            bestMoveAtThisNode,
            staticEval
        );
    }


    return bestScore;
}


// ------------------------------------------------------------
// Iterative Deepening / Find Best Move
// ------------------------------------------------------------

// ------------------------------------------------------------
// PV extraction and reporting
// ------------------------------------------------------------

static std::string pvSquareToString(int square)
{
    char file = 'a' + (square % 8);
    char rank = '1' + (square / 8);

    std::string s;
    s += file;
    s += rank;
    return s;
}

static std::string pvMoveToString(const Move& m)
{
    std::string s = pvSquareToString(m.from) + pvSquareToString(m.to);

    switch (m.promotion)
    {
        case QUEEN:  s += "q"; break;
        case ROOK:   s += "r"; break;
        case BISHOP: s += "b"; break;
        case KNIGHT: s += "n"; break;
        default: break;
    }

    return s;
}


// Walks the TT from the given position, following each node's
// recorded best move, to reconstruct the line the search
// actually trusts - not just the root move, but the sequence
// that justifies its score. Board is taken by value so this
// never disturbs the caller's real position. Every move is
// re-validated against the actual legal move list before being
// trusted - a TT entry could in principle belong to a different
// position that happens to share a hash (astronomically rare,
// but cheap to guard against here).
static std::vector<Move> extractPV(
    Board board,
    MoveGenerator& generator,
    int maxLength
)
{
    std::vector<Move> pv;

    for (int i = 0; i < maxLength && i < 64; i++)
    {
        uint64_t hash = board.getZobristHash();

        Move candidate = ttGetBestMove(hash);

        if (candidate.from == -1)
            break;

        std::vector<Move> legalMoves =
            generator.generateLegalMoves(board);

        bool found = false;
        Move actualMove;

        for (const Move& m : legalMoves)
        {
            if (
                m.from == candidate.from &&
                m.to == candidate.to &&
                m.promotion == candidate.promotion
            )
            {
                actualMove = m;
                found = true;
                break;
            }
        }

        if (!found)
            break;

        pv.push_back(actualMove);

        board.makeMove(
            actualMove.from,
            actualMove.to,
            actualMove.promotion
        );
    }

    return pv;
}

static void reportCurrentMoveInfo(
    const Move& move,
    int depth,
    size_t moveNumber,
    size_t totalMoves,
    int threadId
)
{
    if (threadId != 0 || !detailedInfoEnabled.load(std::memory_order_relaxed))
        return;

    const long long elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - searchStartTime).count();
    const int interval = configuredInfoIntervalMs.load(std::memory_order_relaxed);
    long long previous = lastLiveInfoElapsedMs.load(std::memory_order_relaxed);

    while (true)
    {
        if (previous >= 0 && interval > 0 && elapsed - previous < interval)
            return;
        if (lastLiveInfoElapsedMs.compare_exchange_weak(
                previous, elapsed, std::memory_order_relaxed))
            break;
    }

    const uint64_t nodes = nodesSearched();
    const long long nps = elapsed > 0
        ? static_cast<long long>((nodes * 1000ULL) / static_cast<uint64_t>(elapsed))
        : 0LL;
    const int seldepth = selectiveDepth[0].load(std::memory_order_relaxed);

    std::cout << "info depth " << depth
              << " seldepth " << seldepth
              << " currmove " << pvMoveToString(move)
              << " currmovenumber " << moveNumber
              << " nodes " << nodes
              << " nps " << nps
              << " time " << elapsed
              << " hashfull " << ttHashfull()
              << " string rootmoves " << totalMoves
              << std::endl;
}

// Reconstruct the engine's predicted reply to the supplied root best move.
// This is used for UCI's optional `bestmove ... ponder ...` field so a GUI can
// start a `go ponder` search before the engine's next clocked turn.
Move findPonderMove(Board rootPosition, const Move& bestMove)
{
    Move invalid{-1, -1, NONE, NONE, NONE, FLAG_NONE};
    if (bestMove.from < 0 || bestMove.to < 0)
        return invalid;

    rootPosition.makeMove(bestMove.from, bestMove.to, bestMove.promotion);
    MoveGenerator generator;
    std::vector<Move> continuation = extractPV(rootPosition, generator, 1);
    return continuation.empty() ? invalid : continuation.front();
}


// ------------------------------------------------------------
// Single-thread root search.
//
// Takes Board BY VALUE - each thread must have its own
// independent copy to make/unmake moves on, since Board is
// mutated heavily during search. All threads share the TT
// (lockless, XOR-verified) plus killerMoves/historyTable,
// which are indexed by threadId so each thread has its own
// slice and there's no data race on those either.
//
// Time control (stopSearch/searchDeadline) is shared/global -
// set up ONCE by the caller via beginSearchTiming() before any
// threads are spawned, not per-thread here.
// ------------------------------------------------------------

Move searchRootThread(
    Board board,
    int maxDepth,
    int threadId
)
{
    MoveGenerator generator;

    // --------------------------------------------------------
    // Best move tracking
    // --------------------------------------------------------

    Move bestMoveOverall{-1, -1, NONE, NONE, NONE, FLAG_NONE};
    Move previousBestMove;
    previousBestMove.from = -1;
    previousBestMove.to = -1;
    previousBestMove.promotion = NONE;

    int previousScore = 0;

    // --------------------------------------------------------
    // Aspiration window tuning
    // --------------------------------------------------------

    const int ASPIRATION_DELTA = 25;
    const int ASPIRATION_MAX   = 1000;

    // --------------------------------------------------------
    // Iterative Deepening
    // --------------------------------------------------------

    for (int depth = 1;
         depth <= maxDepth;
         depth++)
    {
        std::vector<Move> rootMoves =
            generator.generateLegalMoves(board);

        if (restrictRootMoves)
        {
            rootMoves.erase(
                std::remove_if(rootMoves.begin(), rootMoves.end(),
                    [](const Move& candidate)
                    {
                        return std::none_of(
                            restrictedRootMoves.begin(), restrictedRootMoves.end(),
                            [&candidate](const Move& allowed)
                            {
                                return candidate.from == allowed.from &&
                                       candidate.to == allowed.to &&
                                       candidate.promotion == allowed.promotion;
                            });
                    }),
                rootMoves.end());
        }

        if (rootMoves.empty())
            break;

        // A tiny node/time limit can interrupt the very first iteration.
        // Preserve a legal fallback so UCI never answers bestmove 0000 when
        // the position itself has legal moves.
        if (bestMoveOverall.from == -1)
            bestMoveOverall = rootMoves.front();

        orderMoves(
            board,
            rootMoves,
            board.isWhiteToMove() ? 0 : 1,
            threadId
        );

        // ----------------------------------------------------
        // Principal variation move from previous iteration
        // ----------------------------------------------------

        if (previousBestMove.from != -1)
        {
            for (size_t i = 0;
                 i < rootMoves.size();
                 i++)
            {
                if (
                    rootMoves[i].from ==
                        previousBestMove.from &&

                    rootMoves[i].to ==
                        previousBestMove.to &&

                    rootMoves[i].promotion ==
                        previousBestMove.promotion
                )
                {
                    std::swap(rootMoves[0], rootMoves[i]);
                    break;
                }
            }
        }

        const int rootMultiPV = (threadId == 0)
            ? configuredMultiPV.load(std::memory_order_relaxed)
            : 1;

        // MultiPV searches every allowed root move with a full window, ranks
        // the resulting root scores, and emits the top N independent PVs.
        // Only thread 0 performs the extra ranking work; helper threads retain
        // the normal single-PV search and contribute TT work as usual.
        if (rootMultiPV > 1)
        {
            struct RootCandidate
            {
                Move move;
                int score;
                std::vector<Move> pv;
            };

            std::vector<RootCandidate> ranked;
            ranked.reserve(rootMoves.size());
            bool multiPVAborted = false;

            for (size_t moveIndex = 0; moveIndex < rootMoves.size(); ++moveIndex)
            {
                if (checkTime())
                {
                    multiPVAborted = true;
                    break;
                }

                const Move move = rootMoves[moveIndex];
                reportCurrentMoveInfo(move, depth, moveIndex + 1,
                                      rootMoves.size(), threadId);

                UndoInfo undo = board.makeMove(move.from, move.to, move.promotion);
                const int score = -negamax(
                    board, generator, depth - 1,
                    -INF_SCORE, INF_SCORE, 0, true, threadId);
                board.unmakeMove(move.from, move.to, undo);

                if (checkTime())
                {
                    multiPVAborted = true;
                    break;
                }

                RootCandidate candidate{move, score, {move}};
                Board pvBoard = board;
                pvBoard.makeMove(move.from, move.to, move.promotion);
                std::vector<Move> continuation = extractPV(
                    pvBoard, generator, depth - 1);
                candidate.pv.insert(candidate.pv.end(),
                                    continuation.begin(), continuation.end());
                ranked.push_back(std::move(candidate));
            }

            if (multiPVAborted || ranked.empty())
                break;

            std::sort(ranked.begin(), ranked.end(),
                [](const RootCandidate& a, const RootCandidate& b)
                {
                    return a.score > b.score;
                });

            bestMoveOverall = ranked.front().move;
            previousBestMove = bestMoveOverall;
            previousScore = ranked.front().score;
            const size_t linesToPrint = std::min(
                ranked.size(), static_cast<size_t>(rootMultiPV));
            for (size_t pvIndex = 0; pvIndex < linesToPrint; ++pvIndex)
            {
                const RootCandidate& candidate = ranked[pvIndex];
                std::cout << "info depth " << depth
                          << " multipv " << (pvIndex + 1);

                if (detailedInfoEnabled.load(std::memory_order_relaxed))
                    std::cout << " seldepth "
                              << selectiveDepth[threadId].load(std::memory_order_relaxed);

                if (candidate.score > SEARCH_MATE_THRESHOLD)
                    std::cout << " score mate "
                              << ((SEARCH_MATE - candidate.score + 2) / 2);
                else if (candidate.score < -SEARCH_MATE_THRESHOLD)
                    std::cout << " score mate -"
                              << ((SEARCH_MATE + candidate.score + 2) / 2);
                else
                    std::cout << " score cp " << candidate.score;

                if (detailedInfoEnabled.load(std::memory_order_relaxed))
                {
                    const uint64_t nodes = nodesSearched();
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        Clock::now() - searchStartTime).count();
                    const long long nps = elapsed > 0
                        ? static_cast<long long>((nodes * 1000ULL) /
                            static_cast<uint64_t>(elapsed)) : 0LL;
                    std::cout << " nodes " << nodes
                              << " nps " << nps
                              << " time " << elapsed
                              << " hashfull " << ttHashfull();
                }

                std::cout << " pv";
                for (const Move& pvMove : candidate.pv)
                    std::cout << " " << pvMoveToString(pvMove);
                std::cout << std::endl;
            }

            if (timeControlEnabled.load(std::memory_order_acquire) &&
                Clock::now() >= searchDeadline)
                break;

            continue;
        }

        Move bestMoveThisDepth = rootMoves[0];
        int  bestScore = INT_MIN;
        bool iterationAborted = false;

        // ----------------------------------------------------
        // Aspiration window setup
        // ----------------------------------------------------
        //
        // Depth 1 uses the full window (nothing to aspire to
        // yet). Later depths start at previousScore ± delta,
        // and widen by doubling delta when the search fails
        // low or high.

        int delta = ASPIRATION_DELTA;
        int alpha, beta;

        if (depth <= 1)
        {
            alpha = -INF_SCORE;
            beta  = INF_SCORE;
        }
        else
        {
            alpha = std::max(previousScore - delta, -INF_SCORE);
            beta  = std::min(previousScore + delta, INF_SCORE);
        }

        // ----------------------------------------------------
        // Search this depth, re-searching on aspiration fail
        // ----------------------------------------------------

        while (true)
        {
            bestScore = INT_MIN;
            bestMoveThisDepth = rootMoves[0];
            iterationAborted = false;

            int searchAlpha = alpha;

            for (size_t moveIndex = 0;
                 moveIndex < rootMoves.size();
                 moveIndex++)
            {
                if (checkTime())
                {
                    iterationAborted = true;
                    break;
                }

                const Move& move = rootMoves[moveIndex];
                reportCurrentMoveInfo(move, depth, moveIndex + 1,
                                      rootMoves.size(), threadId);

                UndoInfo undo =
                    board.makeMove(
                        move.from,
                        move.to,
                        move.promotion
                    );

                int score;

                if (moveIndex == 0)
                {
                    score =
                        -negamax(
                            board,
                            generator,
                            depth - 1,
                            -beta,
                            -searchAlpha,
                            0,
                            true,
                            threadId
                        );
                }
                else
                {
                    score =
                        -negamax(
                            board,
                            generator,
                            depth - 1,
                            -searchAlpha - 1,
                            -searchAlpha,
                            0,
                            true,
                            threadId
                        );

                    if (score > searchAlpha && score < beta)
                    {
                        score =
                            -negamax(
                                board,
                                generator,
                                depth - 1,
                                -beta,
                                -searchAlpha,
                                0,
                                true,
                                threadId
                            );
                    }
                }

                board.unmakeMove(
                    move.from,
                    move.to,
                    undo
                );

                if (score > bestScore)
                {
                    bestScore = score;
                    bestMoveThisDepth = move;
                }

                if (bestScore > searchAlpha)
                    searchAlpha = bestScore;

                if (checkTime())
                {
                    iterationAborted = true;
                    break;
                }
            }

            if (iterationAborted)
                break;

            // ------------------------------------------------
            // Aspiration fail low: widen and retry
            // ------------------------------------------------

            if (bestScore <= alpha)
            {
                delta *= 2;

                alpha = std::max(bestScore - delta, -INF_SCORE);
                beta  = std::min(bestScore + delta, INF_SCORE);

                if (delta >= ASPIRATION_MAX)
                {
                    alpha = -INF_SCORE;
                    beta  = INF_SCORE;
                }
                continue;
            }

            // ------------------------------------------------
            // Aspiration fail high: widen and retry
            // ------------------------------------------------

            if (bestScore >= beta)
            {
                delta *= 2;

                alpha = std::max(bestScore - delta, -INF_SCORE);
                beta  = std::min(bestScore + delta, INF_SCORE);

                if (delta >= ASPIRATION_MAX)
                {
                    alpha = -INF_SCORE;
                    beta  = INF_SCORE;
                }
                continue;
            }

            // Search succeeded within window - done with this depth
            break;
        }

        // ----------------------------------------------------
        // Discard incomplete iteration
        // ----------------------------------------------------

        if (iterationAborted)
            break;

        // ----------------------------------------------------
        // Save iteration result
        // ----------------------------------------------------

        bestMoveOverall = bestMoveThisDepth;

        previousBestMove = bestMoveThisDepth;
        previousScore = bestScore;

        if (threadId == 0)
        {
            std::vector<Move> pv;

            // We already know the first PV move from this completed iteration.
            pv.push_back(bestMoveThisDepth);

            // Now follow the TT from the position AFTER the best root move.
            Board pvBoard = board;

            pvBoard.makeMove(
                bestMoveThisDepth.from,
                bestMoveThisDepth.to,
                bestMoveThisDepth.promotion
            );

            std::vector<Move> rest =
                extractPV(pvBoard, generator, depth - 1);

            pv.insert(
                pv.end(),
                rest.begin(),
                rest.end()
            );

            std::cout << "info depth " << depth;

            if (detailedInfoEnabled.load(std::memory_order_relaxed))
            {
                const int seldepth = selectiveDepth[threadId].load(std::memory_order_relaxed);
                std::cout << " seldepth " << seldepth;
            }

            if (bestScore > SEARCH_MATE_THRESHOLD)
            {
                std::cout
                    << " score mate "
                    << ((SEARCH_MATE - bestScore + 2) / 2);
            }
            else if (bestScore < -SEARCH_MATE_THRESHOLD)
            {
                std::cout
                    << " score mate -"
                    << ((SEARCH_MATE + bestScore + 2) / 2);
            }
            else
            {
                std::cout << " score cp " << bestScore;
            }

            if (detailedInfoEnabled.load(std::memory_order_relaxed))
            {
                const uint64_t nodes = nodesSearched();
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now() - searchStartTime).count();
                const long long nps = elapsed > 0
                    ? static_cast<long long>((nodes * 1000ULL) / static_cast<uint64_t>(elapsed))
                    : 0LL;

                std::cout << " nodes " << nodes
                          << " nps " << nps
                          << " time " << elapsed
                          << " hashfull " << ttHashfull();
            }

            std::cout << " pv";

            if (pv.empty())
            {
                std::cout << " " << pvMoveToString(bestMoveThisDepth);
            }
            else
            {
                for (const Move& m : pv)
                {
                    std::cout << " " << pvMoveToString(m);
                }
            }

            // UCI clients need each completed iteration immediately, especially
            // while pondering (there may be no bestmove to flush stdio yet).
            std::cout << std::endl;
        }

        // ----------------------------------------------------
        // Soft time check
        // ----------------------------------------------------

        if (timeControlEnabled.load(std::memory_order_acquire) &&
            Clock::now() >= searchDeadline)
        {
            break;
        }
    }

    if (bestMoveOverall.from == -1)
        return Move{-1, -1, NONE, NONE, NONE, FLAG_NONE};

    return bestMoveOverall;
}


// ------------------------------------------------------------
// findBestMove - single-threaded convenience wrapper.
//
// This is what main.cpp / simple callers use. It does exactly
// what the engine did before multithreading existed: one
// thread (threadId 0), no ThreadPool involved. For actual
// multi-threaded search, use ThreadPool directly (see
// threads.h) - it calls searchRootThread() itself across
// several threads.
// ------------------------------------------------------------

Move findBestMove(
    Board& board,
    int maxDepth,
    long long timeLimitMs
)
{
    beginSearchTiming(timeLimitMs);

    initKillerMoves();
    initHistoryTable();
    initCounterMoves();


    // --------------------------------------------------------
    // Opening Book
    // --------------------------------------------------------

    Move bookMove = getBookMove(board);

    if (bookMove.from != -1)
    { 
        return bookMove;
    }


        return searchRootThread(board, maxDepth, 0);
    }