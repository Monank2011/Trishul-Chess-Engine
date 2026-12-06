#include "attacks.h"
#include "board.h"
#include "magic_classic.h"
#include "movegen.h"
#include "see.h"
#include "zobrist.h"
#include "eval.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

// Expose the search's quiescence entry point to this focused regression test.
int quiescence(Board& board, MoveGenerator& generator, int alpha, int beta,
               int ply, int qDepth, int threadId, bool inNullMoveTree);
int negamax(Board& board, MoveGenerator& generator, int depth, int alpha,
            int beta, int ply, bool allowNullMove, int threadId,
            Move lastMove, bool inNullMoveTree, int extensionsRemaining);

namespace {
int checks = 0;
int failures = 0;

void expect(bool condition, const std::string& label) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << label << '\n';
    }
}

Move findMove(Board& board, const std::string& uci) {
    MoveGenerator generator;
    const auto moves = generator.generateLegalMoves(board);
    if (uci.size() < 4) return {-1, -1, NONE, NONE, NONE, FLAG_NONE};
    const auto square = [](char file, char rank) {
        return (rank - '1') * 8 + (file - 'a');
    };
    const int from = square(uci[0], uci[1]);
    const int to = square(uci[2], uci[3]);
    int promotion = NONE;
    if (uci.size() >= 5) {
        switch (uci[4]) {
            case 'n': promotion = KNIGHT; break;
            case 'b': promotion = BISHOP; break;
            case 'r': promotion = ROOK; break;
            case 'q': promotion = QUEEN; break;
        }
    }
    for (const Move& move : moves) {
        if (move.from == from && move.to == to && move.promotion == promotion)
            return move;
    }
    return {-1, -1, NONE, NONE, NONE, FLAG_NONE};
}

bool valid(const Move& move) { return move.from >= 0 && move.to >= 0; }
} // namespace

int main() {
    initKnightAttacks();
    initKingAttacks();
    initPawnAttacks();
    initMagicBitboards();
    initZobrist();

    // Qxb7 Rxb7: White wins a pawn and loses a queen, net -800 cp.
    Board queen_lost;
    queen_lost.loadFEN("1r5k/1p6/8/8/8/8/8/KQ6 w - - 0 1");
    Move qxb7 = findMove(queen_lost, "b1b7");
    expect(valid(qxb7), "queen capture on b7 is legal");
    if (valid(qxb7))
        expect(see(queen_lost, qxb7) == -800,
               "SEE values the captured queen, not the rook doing the recapture");

    // Bxd5 is safe: Kxd5 is illegal because the rook on d1 protects d5.
    Board defended_target;
    defended_target.loadFEN("8/8/4k3/3p4/2B5/8/8/K2R4 w - - 0 1");
    Move bxd5 = findMove(defended_target, "c4d5");
    expect(valid(bxd5), "bishop capture on d5 is legal");
    if (valid(bxd5))
        expect(see(defended_target, bxd5) == 100,
               "SEE rejects an illegal king recapture onto a rook-attacked square");

    // The black knight on e7 geometrically attacks d5, but it is pinned
    // to the king on e8 by the white rook on e1. After Bxd5, Nxd5 would
    // expose the black king and is therefore not a legal SEE recapture.
    Board pinned_recapturer;
    pinned_recapturer.loadFEN("4k3/4n3/8/3p4/2B5/8/8/K3R3 w - - 0 1");
    Move bxd5_pinned = findMove(pinned_recapturer, "c4d5");
    expect(valid(bxd5_pinned), "bishop capture with a pinned enemy recapturer is legal");
    if (valid(bxd5_pinned)) {
        expect(see(pinned_recapturer, bxd5_pinned) == 100,
               "exact SEE excludes a pinned knight that would expose its king to the rook");
        expect(seeGE(pinned_recapturer, bxd5_pinned, 0),
               "quiescence SEE threshold keeps the profitable capture");
        expect(seeForOrdering(pinned_recapturer, bxd5_pinned) < 0,
               "fast ordering SEE may rank a pinned recapture pessimistically but is not used for pruning");
    }

    // gxh8=Q captures a rook and promotes: 500 + (900 - 100) = 1300 cp.
    Board promotion;
    promotion.loadFEN("k6r/6P1/8/8/8/8/8/K7 w - - 0 1");
    Move gxh8q = findMove(promotion, "g7h8q");
    expect(valid(gxh8q), "capture promotion to queen on h8 is legal");
    if (valid(gxh8q))
        expect(see(promotion, gxh8q) == 1300,
               "SEE includes the full promotion gain on a capture promotion");

    // K+B+B vs K and K+B+N vs K are not dead-draw material configurations.
    Board bishops_mate;
    bishops_mate.loadFEN("7k/8/8/8/8/8/2BB4/K7 w - - 0 1");
    expect(evaluate(bishops_mate) > 100,
           "HCE does not zero K+B+B vs K as insufficient material");

    Board bishop_knight_mate;
    bishop_knight_mate.loadFEN("7k/8/8/8/8/8/2BN4/K7 w - - 0 1");
    expect(evaluate(bishop_knight_mate) > 100,
           "HCE does not zero K+B+N vs K as insufficient material");

    // Quiescence must recognise a claimable 50-move draw, but checkmate is
    // terminal and therefore takes precedence at the same halfmove boundary.
    MoveGenerator search_generator;
    Board fifty_move_draw;
    fifty_move_draw.loadFEN("7k/8/8/8/8/8/8/K5Q1 w - - 100 1");
    expect(quiescence(fifty_move_draw, search_generator, -1000000, 1000000,
                      0, 0, 0, false) == 0,
           "quiescence returns a 50-move draw at the leaf");

    Board checkmate_at_fifty;
    checkmate_at_fifty.loadFEN("7k/6Q1/5K2/8/8/8/8/8 b - - 100 1");
    expect(search_generator.generateLegalMoves(checkmate_at_fifty).empty(),
           "50-move boundary test position is checkmate");
    expect(quiescence(checkmate_at_fifty, search_generator, -1000000, 1000000,
                      0, 0, 0, false) < -900000,
           "quiescence checkmate takes precedence over the 50-move draw");
    expect(negamax(checkmate_at_fifty, search_generator, 2, -1000000, 1000000,
                   0, true, 0, Move{-1, -1, NONE, NONE, NONE, FLAG_NONE},
                   false, 1) < -900000,
           "main search checkmate takes precedence over the 50-move draw");
    expect(negamax(fifty_move_draw, search_generator, 2, -1000000, 1000000,
                   0, true, 0, Move{-1, -1, NONE, NONE, NONE, FLAG_NONE},
                   false, 1) == 0,
           "main search returns a claimable 50-move draw");

    std::cout << (failures == 0 ? "PASS" : "FAIL") << ": "
              << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
