// ============================================================================
// perft_test.cpp — standalone movegen validation for the engine tree.
// ----------------------------------------------------------------------------
// usage: perft_test [maxDepth]
// Verifies perft counts for startpos + the classic tricky positions
// (en passant, castling through check, promotions, occupied rook squares).
// ============================================================================

#include "board.h"
#include "attacks.h"
#include "magic_classic.h"
#include "movegen.h"
#include "zobrist.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <vector>

static uint64_t perft(Board& board, MoveGenerator& gen, int depth) {
    if (depth == 0) return 1ULL;
    std::vector<Move> moves = gen.generateLegalMoves(board);
    uint64_t nodes = 0;
    for (const Move& m : moves) {
        UndoInfo u = board.makeMove(m.from, m.to, m.promotion);
        nodes += perft(board, gen, depth - 1);
        board.unmakeMove(m.from, m.to, u);
    }
    return nodes;
}

struct Case { const char* fen; int depth; uint64_t expect; };

static bool containsCastle(const std::vector<Move>& moves) {
    for (const Move& move : moves) {
        if ((move.flags & (FLAG_CASTLE_KINGSIDE | FLAG_CASTLE_QUEENSIDE)) != 0)
            return true;
    }
    return false;
}

static bool rejectsPhantomCastlingAndMalformedEnPassant() {
    MoveGenerator gen;

    // Castling rights in a FEN are not sufficient: king and rook must remain
    // on their original squares before a castle can even be pseudo-generated.
    Board displacedKing;
    displacedKing.loadFEN("4k3/8/8/8/8/8/8/3K3R w K - 0 1");
    if (containsCastle(gen.generateLegalMoves(displacedKing))) return false;

    Board missingRook;
    missingRook.loadFEN("4k3/8/8/8/8/8/8/4K3 w K - 0 1");
    if (containsCastle(gen.generateLegalMoves(missingRook))) return false;

    Board missingBlackRook;
    missingBlackRook.loadFEN("4k3/8/8/8/8/8/8/4K3 b k - 0 1");
    if (containsCastle(gen.generateLegalMoves(missingBlackRook))) return false;

    // A bogus en-passant target without the victim pawn must not emit a move.
    Board malformedEp;
    malformedEp.loadFEN("4k3/8/8/4P3/8/8/8/4K3 w - d6 0 1");
    for (const Move& move : gen.generateLegalMoves(malformedEp)) {
        if ((move.flags & FLAG_EN_PASSANT) != 0) return false;
    }

    // The board API itself must reject a phantom castle without mutating state.
    Board directCastle;
    directCastle.loadFEN("4k3/8/8/8/8/8/8/4K3 w K - 0 1");
    const uint64_t hashBefore = directCastle.getZobristHash();
    bool rejected = false;
    try {
        (void)directCastle.makeMove(4, 6);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    return rejected && directCastle.getZobristHash() == hashBefore &&
        directCastle.getWhiteKing() == (1ULL << 4) &&
        directCastle.getWhiteRooks() == 0;
}

static bool rejectsInvalidMoveInputs() {
    Board b;
    bool rejectedBadFrom = false;
    bool rejectedBadTo = false;
    bool rejectedEmptyOrigin = false;
    bool rejectedOpponentPiece = false;

    try { (void)b.makeMove(-1, 16); }
    catch (const std::out_of_range&) { rejectedBadFrom = true; }

    try { (void)b.makeMove(12, 64); }
    catch (const std::out_of_range&) { rejectedBadTo = true; }

    try { (void)b.makeMove(24, 16); }
    catch (const std::invalid_argument&) { rejectedEmptyOrigin = true; }

    try { (void)b.makeMove(52, 36); }
    catch (const std::invalid_argument&) { rejectedOpponentPiece = true; }

    return rejectedBadFrom && rejectedBadTo && rejectedEmptyOrigin && rejectedOpponentPiece;
}


int main(int argc, char** argv) {
    int maxDepth = 5;
    if (argc > 1) maxDepth = std::atoi(argv[1]);
    if (maxDepth < 1) maxDepth = 1;

    initKnightAttacks();
    initKingAttacks();
    initPawnAttacks();
    initMagicBitboards();
    initZobrist();

    // expected values for perft(n) from the start position
    static const uint64_t START_EXPECT[7] = { 1, 20, 400, 8902, 197281, 4865609, 119060324 };

    Board board;
    MoveGenerator gen;

    int failures = 0;

    if (rejectsInvalidMoveInputs())
        std::printf("Board::makeMove invalid-input guard = PASS\n");
    else {
        std::printf("Board::makeMove invalid-input guard = FAIL\n");
        ++failures;
    }

    if (rejectsPhantomCastlingAndMalformedEnPassant())
        std::printf("phantom castling / malformed en-passant guards = PASS\n");
    else {
        std::printf("phantom castling / malformed en-passant guards = FAIL\n");
        ++failures;
    }

    board.reset();
    for (int d = 1; d <= maxDepth && d <= 6; ++d) {
        uint64_t got = perft(board, gen, d);
        uint64_t want = START_EXPECT[d];
        std::printf("startpos perft(%d) = %10llu", d, (unsigned long long)got);
        if (got == want) std::printf("  OK\n");
        else { std::printf("  FAIL (want %llu)\n", (unsigned long long)want); ++failures; }
    }

    // Canonical suite from chessprogramming.org/Perft_Results
    static const Case CASES[] = {
        { "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq -", 4, 4085603 },
        { "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1",                  5, 674624 },
        { "r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1", 4, 422333 },
        { "rnbq1k1r/pp1Pbppp/2p5/8/2B5/8/PPP1NnPP/RNBQK2R w KQ - 1 8",  4, 2103487 },
        { "r4rk1/1pp1qppp/p1np1n2/2b1p1B1/2B1P1b1/P1NP1N2/1PP1QPPP/R4RK1 w - - 0 10", 4, 3894594 },
    };

    for (const Case& c : CASES) {
        if (c.depth > maxDepth) continue;
        Board b;
        b.loadFEN(c.fen);
        uint64_t got = perft(b, gen, c.depth);
        std::printf("fen perft(%d) = %10llu  %s\n", c.depth, (unsigned long long)got, c.fen);
        if (got != c.expect) { std::printf("  FAIL (want %llu)\n", (unsigned long long)c.expect); ++failures; }
    }

    std::printf("%s\n", failures ? "PERFT FAIL" : "PERFT PASS");
    return failures ? 1 : 0;
}
