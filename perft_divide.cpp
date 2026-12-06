// perft_divide.cpp — per-move subtree counts for debugging movegen.
#include "board.h"
#include "attacks.h"
#include "magic_classic.h"
#include "movegen.h"
#include "zobrist.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

static uint64_t perft(Board& b, MoveGenerator& g, int d) {
    if (d == 0) return 1ULL;
    std::vector<Move> ms = g.generateLegalMoves(b);
    uint64_t n = 0;
    for (auto& m : ms) {
        UndoInfo u = b.makeMove(m.from, m.to, m.promotion);
        n += perft(b, g, d - 1);
        b.unmakeMove(m.from, m.to, u);
    }
    return n;
}

int main(int argc, char** argv) {
    if (argc < 3) { std::printf("usage: perft_divide <fen> <depth>\n"); return 2; }
    initKnightAttacks(); initKingAttacks(); initPawnAttacks();
    initMagicBitboards(); initZobrist();
    std::string fen;
    for (int i = 1; i < argc - 1; ++i) fen += std::string(argv[i]) + " ";
    fen.pop_back();
    int d = std::atoi(argv[argc - 1]);
    Board b; b.loadFEN(fen);
    MoveGenerator g;
    std::vector<Move> ms = g.generateLegalMoves(b);
    uint64_t total = 0;
    for (auto& m : ms) {
        char s[8];
        s[0] = 'a' + m.from % 8; s[1] = '1' + m.from / 8;
        s[2] = 'a' + m.to % 8;   s[3] = '1' + m.to / 8;
        s[4] = 0;
        UndoInfo u = b.makeMove(m.from, m.to, m.promotion);
        uint64_t n = perft(b, g, d - 1);
        b.unmakeMove(m.from, m.to, u);
        std::printf("%s: %llu\n", s, (unsigned long long)n);
        total += n;
    }
    std::printf("total: %llu (%zu moves)\n", (unsigned long long)total, ms.size());
    return 0;
}
