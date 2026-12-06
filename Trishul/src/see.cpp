#include "see.h"
#include "attacks.h"
#include "magic_classic.h"

#include <algorithm>
#include <array>
#include <cstdint>

// Defined in search.cpp.
extern int getPieceValue(int pieceType);

namespace {

struct ExchangeState {
    // [side: 0 white / 1 black][piece: PAWN..KING]
    std::array<std::array<uint64_t, 6>, 2> pieces{};
    uint64_t occupancy{0};
};

static int sideIndex(bool white) noexcept { return white ? 0 : 1; }

static uint64_t& pieceBoard(ExchangeState& state, bool white, int pieceType) {
    return state.pieces[static_cast<size_t>(sideIndex(white))]
                       [static_cast<size_t>(pieceType)];
}

static uint64_t pieceBoard(const ExchangeState& state, bool white, int pieceType) {
    return state.pieces[static_cast<size_t>(sideIndex(white))]
                       [static_cast<size_t>(pieceType)];
}

static ExchangeState makeState(const Board& board) {
    ExchangeState state{};
    state.pieces[0] = {board.getWhitePawns(), board.getWhiteKnights(),
                       board.getWhiteBishops(), board.getWhiteRooks(),
                       board.getWhiteQueens(), board.getWhiteKing()};
    state.pieces[1] = {board.getBlackPawns(), board.getBlackKnights(),
                       board.getBlackBishops(), board.getBlackRooks(),
                       board.getBlackQueens(), board.getBlackKing()};
    state.occupancy = board.getAllPieces();
    return state;
}

static int pieceTypeAt(const ExchangeState& state, bool white, int square) noexcept {
    const uint64_t bit = uint64_t{1} << square;
    for (int type = PAWN; type <= KING; ++type) {
        if ((pieceBoard(state, white, type) & bit) != 0)
            return type;
    }
    return NONE;
}

static bool removePieceAt(ExchangeState& state, bool white, int square,
                          int expectedType = NONE) noexcept {
    if (square < 0 || square >= 64) return false;
    const uint64_t bit = uint64_t{1} << square;
    const int actualType = pieceTypeAt(state, white, square);
    if (actualType == NONE || (expectedType != NONE && actualType != expectedType))
        return false;
    pieceBoard(state, white, actualType) &= ~bit;
    state.occupancy &= ~bit;
    return true;
}

static bool addPieceAt(ExchangeState& state, bool white, int square,
                       int pieceType) noexcept {
    if (square < 0 || square >= 64 || pieceType < PAWN || pieceType > KING)
        return false;
    const uint64_t bit = uint64_t{1} << square;
    if ((state.occupancy & bit) != 0) return false;
    pieceBoard(state, white, pieceType) |= bit;
    state.occupancy |= bit;
    return true;
}

static uint64_t attackersTo(const ExchangeState& state, int square,
                            bool byWhite) noexcept {
    const uint64_t pawns = pieceBoard(state, byWhite, PAWN);
    const uint64_t pawnSources = byWhite ? blackPawnAttacks[square]
                                         : whitePawnAttacks[square];
    const uint64_t knights = pieceBoard(state, byWhite, KNIGHT);
    const uint64_t bishopsQueens = pieceBoard(state, byWhite, BISHOP) |
                                   pieceBoard(state, byWhite, QUEEN);
    const uint64_t rooksQueens = pieceBoard(state, byWhite, ROOK) |
                                 pieceBoard(state, byWhite, QUEEN);
    const uint64_t king = pieceBoard(state, byWhite, KING);

    return (pawns & pawnSources) |
           (knights & knightAttacks[square]) |
           (bishopsQueens & getBishopAttacks(square, state.occupancy)) |
           (rooksQueens & getRookAttacks(square, state.occupancy)) |
           (king & kingAttacks[square]);
}

static bool squareAttacked(const ExchangeState& state, int square,
                           bool byWhite) noexcept {
    return attackersTo(state, square, byWhite) != 0;
}

static bool kingSafeAfterCapture(const ExchangeState& state,
                                 bool movingSideWhite) noexcept {
    const uint64_t king = pieceBoard(state, movingSideWhite, KING);
    if (king == 0 || (king & (king - 1)) != 0) return false;
    const int kingSquare = __builtin_ctzll(king);
    return !squareAttacked(state, kingSquare, !movingSideWhite);
}

static bool simulateRecapture(const ExchangeState& current, bool sideWhite,
                              int from, int target, int attackerType,
                              ExchangeState& next, int& resultingType,
                              int& promotionGain) noexcept {
    next = current;
    const bool promotes = attackerType == PAWN &&
        ((sideWhite && target / 8 == 7) || (!sideWhite && target / 8 == 0));
    resultingType = promotes ? QUEEN : attackerType;
    promotionGain = promotes ? getPieceValue(QUEEN) - getPieceValue(PAWN) : 0;

    if (!removePieceAt(next, sideWhite, from, attackerType)) return false;
    if (!removePieceAt(next, !sideWhite, target)) return false;
    if (!addPieceAt(next, sideWhite, target, resultingType)) return false;

    // Unlike the old SEE, every candidate recapture is checked against the
    // fully updated virtual board. This rejects pinned attackers and any
    // recapture that leaves its own king in check, while still revealing x-rays.
    return kingSafeAfterCapture(next, sideWhite);
}

} // namespace

namespace {

static uint64_t fastPieceBitboard(const Board& board, bool white, int pieceType) {
    switch (pieceType) {
        case PAWN:   return white ? board.getWhitePawns()   : board.getBlackPawns();
        case KNIGHT: return white ? board.getWhiteKnights() : board.getBlackKnights();
        case BISHOP: return white ? board.getWhiteBishops() : board.getBlackBishops();
        case ROOK:   return white ? board.getWhiteRooks()   : board.getBlackRooks();
        case QUEEN:  return white ? board.getWhiteQueens()  : board.getBlackQueens();
        case KING:   return white ? board.getWhiteKing()    : board.getBlackKing();
        default:     return 0ULL;
    }
}

static uint64_t fastAttackersTo(const Board& board, int square,
                                uint64_t occupancy, bool byWhite) {
    const uint64_t pawns = byWhite ? board.getWhitePawns() : board.getBlackPawns();
    const uint64_t pawnSources = byWhite ? blackPawnAttacks[square]
                                         : whitePawnAttacks[square];
    const uint64_t knights = byWhite ? board.getWhiteKnights() : board.getBlackKnights();
    const uint64_t bishopsQueens = byWhite
        ? (board.getWhiteBishops() | board.getWhiteQueens())
        : (board.getBlackBishops() | board.getBlackQueens());
    const uint64_t rooksQueens = byWhite
        ? (board.getWhiteRooks() | board.getWhiteQueens())
        : (board.getBlackRooks() | board.getBlackQueens());
    const uint64_t king = byWhite ? board.getWhiteKing() : board.getBlackKing();

    return (pawns & pawnSources & occupancy) |
           (knights & knightAttacks[square] & occupancy) |
           (bishopsQueens & getBishopAttacks(square, occupancy) & occupancy) |
           (rooksQueens & getRookAttacks(square, occupancy) & occupancy) |
           (king & kingAttacks[square] & occupancy);
}

} // namespace

int seeForOrdering(const Board& board, const Move& move) {
    if (move.from < 0 || move.from >= 64 || move.to < 0 || move.to >= 64 ||
        move.from == move.to || move.piece < PAWN || move.piece > KING ||
        move.flags == FLAG_CASTLE_KINGSIDE ||
        move.flags == FLAG_CASTLE_QUEENSIDE)
        return 0;

    int swapList[32] = {};
    int depth = 0;
    swapList[0] = move.captured == NONE ? 0 : getPieceValue(move.captured);
    if (move.promotion != NONE)
        swapList[0] += getPieceValue(move.promotion) - getPieceValue(PAWN);

    uint64_t occupancy = board.getAllPieces();
    occupancy &= ~(uint64_t{1} << move.from);
    if (move.flags == FLAG_EN_PASSANT) {
        const int capturedPawnSquare = board.isWhiteToMove()
            ? move.to - 8 : move.to + 8;
        if (capturedPawnSquare < 0 || capturedPawnSquare >= 64)
            return 0;
        occupancy &= ~(uint64_t{1} << capturedPawnSquare);
    }
    occupancy |= uint64_t{1} << move.to;

    int occupantValue = getPieceValue(
        move.promotion != NONE ? move.promotion : move.piece);
    bool sideToMoveWhite = !board.isWhiteToMove();

    while (depth < 30) {
        const uint64_t attackers = fastAttackersTo(
            board, move.to, occupancy, sideToMoveWhite);
        if (attackers == 0)
            break;

        int attackerSquare = -1;
        int attackerType = NONE;
        for (int type = PAWN; type <= KING && attackerSquare < 0; ++type) {
            uint64_t candidates = attackers &
                fastPieceBitboard(board, sideToMoveWhite, type);
            while (candidates != 0) {
                const int square = __builtin_ctzll(candidates);
                candidates &= candidates - 1;
                if (type == KING) {
                    const uint64_t afterKingMove = occupancy &
                        ~(uint64_t{1} << square);
                    if (fastAttackersTo(board, move.to, afterKingMove,
                                        !sideToMoveWhite) != 0)
                        continue;
                }
                attackerSquare = square;
                attackerType = type;
                break;
            }
        }
        if (attackerSquare < 0)
            break;

        const bool promotes = attackerType == PAWN &&
            ((sideToMoveWhite && move.to / 8 == 7) ||
             (!sideToMoveWhite && move.to / 8 == 0));
        const int promotionGain = promotes
            ? getPieceValue(QUEEN) - getPieceValue(PAWN) : 0;
        ++depth;
        swapList[depth] = occupantValue - swapList[depth - 1] + promotionGain;
        occupantValue = promotes ? getPieceValue(QUEEN)
                                 : getPieceValue(attackerType);
        occupancy &= ~(uint64_t{1} << attackerSquare);
        if (attackerType == KING)
            break;
        sideToMoveWhite = !sideToMoveWhite;
    }

    while (depth > 0) {
        swapList[depth - 1] = -std::max(-swapList[depth - 1], swapList[depth]);
        --depth;
    }
    return swapList[0];
}

int see(const Board& board, const Move& move) {
    if (move.from < 0 || move.from >= 64 || move.to < 0 || move.to >= 64 ||
        move.from == move.to || move.piece < PAWN || move.piece > KING ||
        move.flags == FLAG_CASTLE_KINGSIDE ||
        move.flags == FLAG_CASTLE_QUEENSIDE)
        return 0;

    const bool initialSideWhite = board.isWhiteToMove();
    ExchangeState state = makeState(board);
    const uint64_t fromBit = uint64_t{1} << move.from;
    if ((pieceBoard(state, initialSideWhite, move.piece) & fromBit) == 0)
        return 0;

    int swapList[32] = {};
    int depth = 0;

    int initialCapturedType = NONE;
    if (move.flags == FLAG_EN_PASSANT) {
        if (move.piece != PAWN || move.captured != PAWN) return 0;
        const int capturedPawnSquare = initialSideWhite ? move.to - 8 : move.to + 8;
        if (!removePieceAt(state, !initialSideWhite, capturedPawnSquare, PAWN))
            return 0;
        initialCapturedType = PAWN;
    } else {
        initialCapturedType = pieceTypeAt(state, !initialSideWhite, move.to);
        if (initialCapturedType != NONE) {
            if (initialCapturedType == KING) return 0;
            if (!removePieceAt(state, !initialSideWhite, move.to, initialCapturedType))
                return 0;
        }
    }

    if (move.captured != NONE && initialCapturedType != move.captured)
        return 0;

    if (!removePieceAt(state, initialSideWhite, move.from, move.piece))
        return 0;

    int occupantType = move.promotion != NONE ? move.promotion : move.piece;
    if (move.promotion != NONE &&
        (move.piece != PAWN || move.promotion < KNIGHT || move.promotion > QUEEN))
        return 0;
    if (!addPieceAt(state, initialSideWhite, move.to, occupantType))
        return 0;

    swapList[0] = initialCapturedType == NONE ? 0 : getPieceValue(initialCapturedType);
    if (move.promotion != NONE)
        swapList[0] += getPieceValue(move.promotion) - getPieceValue(PAWN);

    int occupantValue = getPieceValue(occupantType);
    bool sideToMoveWhite = !initialSideWhite;

    while (depth < 30) {
        const uint64_t attackers = attackersTo(state, move.to, sideToMoveWhite);
        if (attackers == 0) break;

        int selectedFrom = -1;
        int selectedType = NONE;
        int selectedResultType = NONE;
        int selectedPromotionGain = 0;
        ExchangeState selectedState{};

        // Choose the least valuable LEGAL attacker. A pinned knight, for
        // example, is not a recapturer merely because it attacks the target
        // geometrically. The virtual board is small (12 bitboards), and this
        // legality check is only performed for candidates on the exchange ray.
        for (int pieceType = PAWN; pieceType <= KING && selectedFrom < 0; ++pieceType) {
            uint64_t candidates = attackers & pieceBoard(state, sideToMoveWhite, pieceType);
            while (candidates != 0) {
                const int square = __builtin_ctzll(candidates);
                candidates &= candidates - 1;

                ExchangeState candidateState{};
                int resultingType = NONE;
                int promotionGain = 0;
                if (!simulateRecapture(state, sideToMoveWhite, square, move.to,
                                       pieceType, candidateState, resultingType,
                                       promotionGain))
                    continue;

                selectedFrom = square;
                selectedType = pieceType;
                selectedResultType = resultingType;
                selectedPromotionGain = promotionGain;
                selectedState = candidateState;
                break;
            }
        }

        if (selectedFrom < 0) break;

        ++depth;
        swapList[depth] = occupantValue - swapList[depth - 1] +
                          selectedPromotionGain;
        occupantValue = getPieceValue(selectedResultType);
        state = selectedState;

        // A legal king capture ends the exchange: the king now occupies the
        // target, and any later capture there would capture the king.
        if (selectedType == KING) break;
        sideToMoveWhite = !sideToMoveWhite;
    }

    while (depth > 0) {
        swapList[depth - 1] = -std::max(-swapList[depth - 1], swapList[depth]);
        --depth;
    }

    return swapList[0];
}

bool seeGE(const Board& board, const Move& move, int threshold) {
    return see(board, move) >= threshold;
}
