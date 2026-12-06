#include "uci.h"
#include "board.h"
#include "movegen.h"
#include "search.h"
#include "move.h"
#include "threads.h"
#include "tt.h"
#include "openingbook.h"
#include "eval.h"

#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <thread>
#include <memory>
#include <atomic>
#include <chrono>
#include <iomanip>
#include <fstream>
#include <mutex>
#include <cstdint>
#include <limits>
#include <algorithm>
#include <bit>

// ------------------------------------------------------------
// UCI state
// ------------------------------------------------------------
static Board board;
static MoveGenerator generator;

static int numThreads = 1;

// Book-only mode:
// true  = engine uses opening book only, search skipped
// false = normal search
static bool useOpeningBook = true;
static bool detailedInfo = false;
static bool ponderEnabled = true;
static bool activePonderSearch = false;
static int multiPV = 1;
static int moveOverheadMs = 20;
static int infoIntervalMs = 100;
static std::atomic<bool> debugLogEnabled{false};
static std::string diagnosticLogPath = "trishul_uci.log";
static std::ofstream diagnosticLog;
static std::mutex diagnosticLogMutex;

static std::unique_ptr<ThreadPool> pool;
static std::thread searchResultThread;
static std::atomic<bool> searching{false};

// ------------------------------------------------------------
// Helpers
// ------------------------------------------------------------
static bool parseBool(const std::string& value)
{
    return value == "true" || value == "1" || value == "on";
}

static std::string squareToString(int square)
{
    int file = square % 8;
    int rank = square / 8;

    std::string s;
    s += static_cast<char>('a' + file);
    s += static_cast<char>('1' + rank);

    return s;
}

static std::string uciMoveToString(const Move& move)
{
    if (move.from < 0 || move.to < 0)
        return "0000";

    std::string s =
        squareToString(move.from) +
        squareToString(move.to);

    if (move.promotion != NONE)
    {
        switch (move.promotion)
        {
            case QUEEN:
                s += "q";
                break;

            case ROOK:
                s += "r";
                break;

            case BISHOP:
                s += "b";
                break;

            case KNIGHT:
                s += "n";
                break;

            default:
                break;
        }
    }

    return s;
}

static Move parseMoveString(
    Board& board,
    MoveGenerator& generator,
    const std::string& moveStr
)
{
    Move invalid{-1, -1, NONE, NONE, NONE, FLAG_NONE};

    if (moveStr.length() < 4)
        return invalid;

    int file1 = moveStr[0] - 'a';
    int rank1 = moveStr[1] - '1';
    int file2 = moveStr[2] - 'a';
    int rank2 = moveStr[3] - '1';

    if (file1 < 0 || file1 > 7 || rank1 < 0 || rank1 > 7)
        return invalid;

    if (file2 < 0 || file2 > 7 || rank2 < 0 || rank2 > 7)
        return invalid;

    int from = rank1 * 8 + file1;
    int to = rank2 * 8 + file2;

    int promotion = NONE;

    if (moveStr.length() == 5)
    {
        switch (moveStr[4])
        {
            case 'q':
                promotion = QUEEN;
                break;

            case 'r':
                promotion = ROOK;
                break;

            case 'b':
                promotion = BISHOP;
                break;

            case 'n':
                promotion = KNIGHT;
                break;

            default:
                return invalid;
        }
    }

    std::vector<Move> legalMoves =
        generator.generateLegalMoves(board);

    for (const Move& m : legalMoves)
    {
        if (
            m.from == from &&
            m.to == to &&
            m.promotion == promotion
        )
        {
            return m;
        }
    }

    return invalid;
}

// ------------------------------------------------------------
// Diagnostics and build identification
// ------------------------------------------------------------
static void writeDiagnosticLog(const std::string& message)
{
    std::lock_guard<std::mutex> lock(diagnosticLogMutex);
    if (debugLogEnabled.load(std::memory_order_relaxed) && diagnosticLog.is_open())
    {
        diagnosticLog << message << std::endl;
        diagnosticLog.flush();
    }
}

static bool openDiagnosticLog()
{
    std::lock_guard<std::mutex> lock(diagnosticLogMutex);
    if (diagnosticLog.is_open())
        diagnosticLog.close();
    diagnosticLog.clear();
    diagnosticLog.open(diagnosticLogPath, std::ios::out | std::ios::app);
    if (!diagnosticLog.is_open())
        return false;
    diagnosticLog << "--- Trishul diagnostic session ---" << std::endl;
    diagnosticLog.flush();
    return true;
}

static std::string compilerDescription()
{
#if defined(__clang__)
    return std::string("Clang ") + __clang_version__;
#elif defined(__GNUC__)
    return std::string("GCC ") + __VERSION__;
#elif defined(_MSC_VER)
    return std::string("MSVC ") + std::to_string(_MSC_VER);
#else
    return "unknown compiler";
#endif
}

static std::string architectureDescription()
{
#if defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#else
    return "unknown";
#endif
}

static std::string optimizationDescription()
{
    std::string features;
#if defined(__AVX512F__)
    features += "AVX512F ";
#endif
#if defined(__AVX2__)
    features += "AVX2 ";
#endif
#if defined(__FMA__)
    features += "FMA ";
#endif
#if defined(__POPCNT__)
    features += "POPCNT ";
#endif
    if (features.empty())
        features = "generic";
    return features;
}

static void printBuildInfo()
{
    std::cout << "info string build compiler=\"" << compilerDescription()
              << "\" architecture=" << architectureDescription()
              << " features=\"" << optimizationDescription()
              << "\" evaluator=HCE"
              << " built=\"" << __DATE__ << " " << __TIME__ << "\""
              << std::endl;
}

// ------------------------------------------------------------
// Search control
// ------------------------------------------------------------
static void stopCurrentSearch()
{
    writeDiagnosticLog("EVENT stopCurrentSearch");
    requestSearchStop();

    if (searchResultThread.joinable())
        searchResultThread.join();

    pool.reset();
    activePonderSearch = false;
    searching.store(false);
}

static void startSearchAsync(
    const Board& searchBoard,
    int depth,
    long long timeLimitMs,
    bool pondering,
    bool bypassBook
)
{
    activePonderSearch = pondering;
    searching.store(true);
    writeDiagnosticLog("EVENT search_start depth=" + std::to_string(depth) +
                       " time_limit_ms=" + std::to_string(timeLimitMs) +
                       " ponder=" + (pondering ? "true" : "false") +
                       " threads=" + std::to_string(numThreads) +
                       " multipv=" + std::to_string(multiPV));

    Board localBoard = searchBoard;

    pool = std::make_unique<ThreadPool>(numThreads);
    pool->startSearch(localBoard, depth, timeLimitMs, pondering, bypassBook);

    ThreadPool* rawPool = pool.get();

    Board rootPosition = localBoard;
    searchResultThread = std::thread(
        [rawPool, rootPosition]() mutable
        {
            Move best = rawPool->getBestMove();
            Move ponder = findPonderMove(rootPosition, best);

            writeDiagnosticLog("EVENT search_result bestmove=" +
                uciMoveToString(best) +
                (ponder.from != -1 ? " ponder=" + uciMoveToString(ponder) : ""));
            std::cout << "bestmove " << uciMoveToString(best);
            if (ponder.from != -1)
                std::cout << " ponder " << uciMoveToString(ponder);
            std::cout << std::endl;

            searching.store(false);
        }
    );
}

// ------------------------------------------------------------
// Main UCI loop
// ------------------------------------------------------------
void uciLoop()
{
    std::string line;

    while (std::getline(std::cin, line))
    {
        std::istringstream iss(line);
        std::string token;

        if (!(iss >> token))
            continue;

        writeDiagnosticLog("IN " + line);

        // ----------------------------------------------------
        // uci
        // ----------------------------------------------------
        if (token == "uci")
        {
            std::cout << "id name Trishul\n";
            std::cout << "id author Monank Gohil\n";
            printBuildInfo();

            std::cout
                << "option name Hash type spin default 64 min 1 max 4096\n";

            std::cout
                << "option name Threads type spin default 1 min 1 max 256\n";

            std::cout
                << "option name UseBook type check default true\n";

            std::cout
                << "option name BookFile type string default OpeningBook.txt\n";

            std::cout
                << "option name Clear Hash type button\n";

            std::cout
                << "option name DetailedInfo type check default false\n";

            std::cout
                << "option name Ponder type check default true\n";
            std::cout
                << "option name MultiPV type spin default 1 min 1 max 32\n";
            std::cout
                << "option name Move Overhead type spin default 20 min 0 max 5000\n";
            std::cout
                << "option name InfoInterval type spin default 100 min 0 max 5000\n";
            std::cout
                << "option name DebugLog type check default false\n";
            std::cout
                << "option name LogFile type string default trishul_uci.log\n";

            std::cout << "uciok" << std::endl;
        }

        // ----------------------------------------------------
        // isready
        // ----------------------------------------------------
        else if (token == "isready")
        {
            std::cout << "readyok" << std::endl;
        }

        // ----------------------------------------------------
        // ucinewgame
        // ----------------------------------------------------
        else if (token == "ucinewgame")
        {
            stopCurrentSearch();
            board.reset();
            ttClear();
        }

        // ----------------------------------------------------
        // setoption
        // ----------------------------------------------------
        else if (token == "setoption")
        {
            std::vector<std::string> tokens;
            std::string t;

            while (iss >> t)
                tokens.push_back(t);

            std::string name;
            std::string value;

            bool inName = false;
            bool inValue = false;

            for (const std::string& part : tokens)
            {
                if (part == "name")
                {
                    inName = true;
                    inValue = false;
                    continue;
                }

                if (part == "value")
                {
                    inName = false;
                    inValue = true;
                    continue;
                }

                if (inName)
                {
                    if (!name.empty())
                        name += " ";

                    name += part;
                }
                else if (inValue)
                {
                    if (!value.empty())
                        value += " ";

                    value += part;
                }
            }

            if (name == "Threads")
            {
                int requested = numThreads;
                try
                {
                    requested = std::stoi(value);
                }
                catch (...)
                {
                    std::cout << "info string Threads unchanged: invalid value '"
                              << value << "'" << std::endl;
                    continue;
                }

                if (requested < 1) requested = 1;
                if (requested > MAX_THREADS) requested = MAX_THREADS;

                stopCurrentSearch();
                numThreads = requested;
                std::cout << "info string Threads applied: " << numThreads
                          << " (takes effect on the next search)" << std::endl;
            }
            else if (name == "Hash")
            {
                int hashMB = 64;
                try
                {
                    hashMB = std::stoi(value);
                }
                catch (...)
                {
                    std::cout << "info string Hash unchanged: invalid value '"
                              << value << "'" << std::endl;
                    continue;
                }

                if (hashMB < 1) hashMB = 1;
                if (hashMB > 4096) hashMB = 4096;

                stopCurrentSearch();
                ttInit(hashMB);
                std::cout << "info string Hash applied: " << hashMB << " MB"
                          << std::endl;
            }
            else if (name == "UseBook")
            {
                const bool requested = parseBool(value);
                stopCurrentSearch();
                useOpeningBook = requested;
                setOpeningBookEnabled(useOpeningBook);
                std::cout << "info string UseBook applied: "
                          << (useOpeningBook ? "true" : "false") << std::endl;
            }
            else if (name == "BookFile")
            {
                stopCurrentSearch();
                if (value.empty() || value == "<empty>")
                {
                    setBookFile("");
                    std::cout << "info string BookFile applied: built-in repertoire"
                              << std::endl;
                }
                else if (!setBookFile(value))
                {
                    std::cout
                        << "info string BookFile not applied: failed to load '"
                        << value << "' (previous book retained)" << std::endl;
                }
                else
                {
                    std::cout << "info string BookFile applied: " << value
                              << std::endl;
                }
            }
            else if (name == "DetailedInfo")
            {
                stopCurrentSearch();
                detailedInfo = parseBool(value);
                setDetailedInfo(detailedInfo);
                std::cout << "info string DetailedInfo applied: "
                          << (detailedInfo ? "true (seldepth, nodes, nps, time, hashfull)"
                                           : "false")
                          << std::endl;
            }
            else if (name == "Ponder")
            {
                stopCurrentSearch();
                ponderEnabled = parseBool(value);
                std::cout << "info string Ponder applied: "
                          << (ponderEnabled ? "true" : "false") << std::endl;
            }
            else if (name == "MultiPV")
            {
                int requested = multiPV;
                try { requested = std::stoi(value); }
                catch (...) {
                    std::cout << "info string MultiPV unchanged: invalid value '"
                              << value << "'" << std::endl;
                    continue;
                }
                requested = std::max(1, std::min(32, requested));
                stopCurrentSearch();
                multiPV = requested;
                setMultiPV(multiPV);
                ttClear();
                std::cout << "info string MultiPV applied: " << multiPV
                          << " (top candidate lines)" << std::endl;
            }
            else if (name == "Move Overhead")
            {
                int requested = moveOverheadMs;
                try { requested = std::stoi(value); }
                catch (...) {
                    std::cout << "info string Move Overhead unchanged: invalid value '"
                              << value << "'" << std::endl;
                    continue;
                }
                requested = std::max(0, std::min(5000, requested));
                moveOverheadMs = requested;
                std::cout << "info string Move Overhead applied: "
                          << moveOverheadMs << " ms (next search)" << std::endl;
            }
            else if (name == "InfoInterval")
            {
                int requested = infoIntervalMs;
                try { requested = std::stoi(value); }
                catch (...) {
                    std::cout << "info string InfoInterval unchanged: invalid value '"
                              << value << "'" << std::endl;
                    continue;
                }
                requested = std::max(0, std::min(5000, requested));
                infoIntervalMs = requested;
                setInfoInterval(infoIntervalMs);
                std::cout << "info string InfoInterval applied: "
                          << infoIntervalMs << " ms" << std::endl;
            }
            else if (name == "DebugLog")
            {
                const bool requested = parseBool(value);
                if (requested)
                {
                    debugLogEnabled.store(true, std::memory_order_relaxed);
                    if (!openDiagnosticLog())
                    {
                        debugLogEnabled.store(false, std::memory_order_relaxed);
                        std::cout << "info string DebugLog not applied: could not open '"
                                  << diagnosticLogPath << "'" << std::endl;
                        continue;
                    }
                    writeDiagnosticLog("EVENT logging_enabled");
                    std::cout << "info string DebugLog applied: true ("
                              << diagnosticLogPath << ")" << std::endl;
                }
                else
                {
                    writeDiagnosticLog("EVENT logging_disabled");
                    debugLogEnabled.store(false, std::memory_order_relaxed);
                    {
                        std::lock_guard<std::mutex> lock(diagnosticLogMutex);
                        if (diagnosticLog.is_open()) diagnosticLog.close();
                    }
                    std::cout << "info string DebugLog applied: false" << std::endl;
                }
            }
            else if (name == "LogFile")
            {
                if (value.empty())
                {
                    std::cout << "info string LogFile unchanged: empty path" << std::endl;
                    continue;
                }
                const std::string previousPath = diagnosticLogPath;
                diagnosticLogPath = value;
                if (debugLogEnabled.load(std::memory_order_relaxed) && !openDiagnosticLog())
                {
                    diagnosticLogPath = previousPath;
                    openDiagnosticLog();
                    std::cout << "info string LogFile not applied: could not open '"
                              << value << "' (previous path retained)" << std::endl;
                    continue;
                }
                writeDiagnosticLog("EVENT log_path_changed path=" + diagnosticLogPath);
                std::cout << "info string LogFile applied: " << diagnosticLogPath
                          << std::endl;
            }
            else if (name == "Clear Hash")
            {
                stopCurrentSearch();
                ttClear();
                std::cout << "info string Clear Hash applied" << std::endl;
            }
            else
            {
                std::cout << "info string Unknown option ignored: " << name
                          << std::endl;
            }
        }

        // ----------------------------------------------------
        // position
        // ----------------------------------------------------
        else if (token == "position")
        {
            stopCurrentSearch();

            std::string sub;
            iss >> sub;

            if (sub == "startpos")
            {
                board.reset();

                std::string maybeMoves;

                if (iss >> maybeMoves && maybeMoves == "moves")
                {
                    std::string moveStr;

                    while (iss >> moveStr)
                    {
                        Move m = parseMoveString(
                            board,
                            generator,
                            moveStr
                        );

                        if (m.from == -1)
                            break;

                        board.makeMove(
                            m.from,
                            m.to,
                            m.promotion
                        );
                    }
                }
            }
            else if (sub == "fen")
            {
                std::vector<std::string> fenTokens;
                std::string tok;
                bool movesFound = false;

                while (iss >> tok)
                {
                    if (tok == "moves")
                    {
                        movesFound = true;
                        break;
                    }

                    fenTokens.push_back(tok);
                }

                std::string fen;

                for (size_t i = 0; i < fenTokens.size(); i++)
                {
                    if (i > 0)
                        fen += " ";

                    fen += fenTokens[i];
                }

                board.loadFEN(fen);

                if (movesFound)
                {
                    std::string moveStr;

                    while (iss >> moveStr)
                    {
                        Move m = parseMoveString(
                            board,
                            generator,
                            moveStr
                        );

                        if (m.from == -1)
                            break;

                        board.makeMove(
                            m.from,
                            m.to,
                            m.promotion
                        );
                    }
                }
            }
        }

        // ----------------------------------------------------
        // go
        // ----------------------------------------------------
        else if (token == "go")
        {
            // Stop/join the previous search before changing any per-search
            // global controls (node limit, root move restrictions, etc.).
            stopCurrentSearch();

            int depth = 64;
            bool depthGiven = false;
            int mateMoves = -1;

            long long movetime = -1;
            long long wtime = -1;
            long long btime = -1;
            long long winc = 0;
            long long binc = 0;

            int movestogo = -1;
            uint64_t nodeLimit = 0;
            bool nodesTokenSeen = false;
            bool nodesLimitValid = true;
            bool infinite = false;
            bool ponderRequested = false;
            bool searchMovesSpecified = false;
            std::vector<Move> searchMoves;

            std::string sub;
            while (iss >> sub)
            {
                if (sub == "searchmoves")
                {
                    searchMovesSpecified = true;
                    continue;
                }
                if (sub == "depth")
                {
                    if (!(iss >> depth)) depth = 64;
                    depthGiven = true;
                }
                else if (sub == "mate")
                {
                    if (!(iss >> mateMoves)) mateMoves = -1;
                }
                else if (sub == "nodes")
                {
                    nodesTokenSeen = true;
                    std::string nodeText;
                    if (!(iss >> nodeText) || nodeText.empty() ||
                        !std::all_of(nodeText.begin(), nodeText.end(),
                            [](unsigned char c) { return c >= '0' && c <= '9'; }))
                    {
                        nodesLimitValid = false;
                        nodeLimit = 0;
                    }
                    else
                    {
                        try
                        {
                            nodeLimit = static_cast<uint64_t>(std::stoull(nodeText));
                            if (nodeLimit == 0) nodesLimitValid = false;
                        }
                        catch (...) { nodesLimitValid = false; nodeLimit = 0; }
                    }
                }
                else if (sub == "movetime")
                {
                    iss >> movetime;
                }
                else if (sub == "wtime")
                {
                    iss >> wtime;
                }
                else if (sub == "btime")
                {
                    iss >> btime;
                }
                else if (sub == "winc")
                {
                    iss >> winc;
                }
                else if (sub == "binc")
                {
                    iss >> binc;
                }
                else if (sub == "movestogo")
                {
                    iss >> movestogo;
                }
                else if (sub == "infinite")
                {
                    infinite = true;
                }
                else if (sub == "ponder")
                {
                    ponderRequested = true;
                }
                else if (searchMovesSpecified)
                {
                    Move move = parseMoveString(board, generator, sub);
                    if (move.from != -1)
                        searchMoves.push_back(move);
                    else
                        std::cout << "info string Ignoring illegal searchmove: "
                                  << sub << std::endl;
                }
            }

            if (depth < 1) depth = 1;
            if (nodesTokenSeen && !nodesLimitValid)
            {
                std::cout << "info string Invalid nodes limit; ignoring it" << std::endl;
                nodeLimit = 0;
            }
            if (mateMoves == 0 || mateMoves < -1)
            {
                std::cout << "info string Invalid mate limit; ignoring it" << std::endl;
                mateMoves = -1;
            }
            if (mateMoves > 0)
            {
                const int mateDepth = (mateMoves >= 32) ? 64 : mateMoves * 2;
                depth = depthGiven ? std::min(depth, mateDepth) : mateDepth;
                depthGiven = true;
            }

            setNodeLimit(nodeLimit);
            setRootSearchMoves(searchMoves, searchMovesSpecified);
            if (searchMovesSpecified && searchMoves.empty())
            {
                stopCurrentSearch();
                std::cout << "info string No legal moves supplied in searchmoves" << std::endl;
                std::cout << "bestmove 0000" << std::endl;
                continue;
            }

            // ------------------------------------------------------------
            // Opening book:
            // If position is in book, return book move immediately.
            // Search is skipped only for book positions.
            // ------------------------------------------------------------
            if (useOpeningBook && !searchMovesSpecified && multiPV == 1)
            {
                Move bookMove = getBookMove(board);

                if (bookMove.from != -1)
                {
                    // Safety: validate book move against current legal moves.
                    std::vector<Move> legalMoves =
                        generator.generateLegalMoves(board);

                    Move validatedBookMove{-1, -1, NONE, NONE, NONE, FLAG_NONE};

                    for (const Move& m : legalMoves)
                    {
                        if (
                            m.from == bookMove.from &&
                            m.to == bookMove.to &&
                            m.promotion == bookMove.promotion
                        )
                        {
                            validatedBookMove = m;
                            break;
                        }
                    }

                    if (validatedBookMove.from != -1)
                    {
                        stopCurrentSearch();

                        std::cout
                            << "info string Opening book move"
                            << std::endl;

                        std::cout
                            << "bestmove "
                            << uciMoveToString(validatedBookMove)
                            << std::endl;

                        continue;
                    }
                }
            }

            // ------------------------------------------------
            // Time management
            // ------------------------------------------------
            long long timeLimitMs = -1;

            if (movetime >= 0)
            {
                timeLimitMs = movetime - moveOverheadMs;
                if (timeLimitMs < 1) timeLimitMs = 1;
            }
            else if (wtime >= 0 && btime >= 0)
            {
                long long myTime =
                    board.isWhiteToMove() ? wtime : btime;

                long long myInc =
                    board.isWhiteToMove() ? winc : binc;

                int assumedMovesLeft =
                    (movestogo > 0) ? movestogo : 30;

                timeLimitMs =
                    (myTime / assumedMovesLeft) + (myInc / 2);

                long long maxAllowed = myTime / 2;

                if (timeLimitMs > maxAllowed)
                    timeLimitMs = maxAllowed;

                timeLimitMs -= moveOverheadMs;
                if (timeLimitMs < 1) timeLimitMs = 1;
            }

            const bool ponderMode = ponderRequested && ponderEnabled;
            if (ponderRequested && !ponderEnabled)
                std::cout << "info string Ponder requested but disabled; searching normally"
                          << std::endl;

            if (infinite || ponderMode)
            {
                // Ponder searches must continue until ponderhit, stop, or a
                // later clock deadline. A clock allocation is held pending and
                // begins only when the GUI confirms the predicted move.
                depth = 64;
                if (infinite)
                    timeLimitMs = -1;
            }
            else if (!depthGiven && timeLimitMs < 0)
            {
                depth = 64;
            }

            if (ponderMode)
                std::cout << "info string Ponder search started; waiting for ponderhit"
                          << std::endl;

            startSearchAsync(board, depth, timeLimitMs, ponderMode,
                             searchMovesSpecified || multiPV > 1);
        }

        // ----------------------------------------------------
        // stop
        // ----------------------------------------------------
        else if (token == "stop")
        {
            writeDiagnosticLog("EVENT stop_received");
            activePonderSearch = false;
            requestSearchStop();
        }

        // ----------------------------------------------------
        // bench [depth] [threads]
        // Synchronous, deterministic strength/NPS benchmark:
        // fixed depth, TT cleared, book disabled, single- or
        // multi-threaded. Prints total nodes, wall time, nps.
        // ----------------------------------------------------
        else if (token == "bench")
        {
            stopCurrentSearch();

            int benchDepth = 8;
            int benchThreads = 1;

            iss >> benchDepth >> benchThreads;
            if (benchDepth < 1) benchDepth = 1;
            if (benchThreads < 1) benchThreads = 1;
            if (benchThreads > MAX_THREADS) benchThreads = MAX_THREADS;

            static const char* BENCH_FENS[] = {
                "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
                "r3k2r/p1ppqpb1/bn2pnp1/2q1p3/2p1P3/P1N2N2/1PB1QPPP/R3K2R w KQkq - 0 1",
                "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1",
                "r4rk1/1pp1qppp/p1np1n2/2b1p1B1/2B1P3/2NP1N2/PPPQ1PPP/R4RK1 b - - 0 1",
                "6k1/5pp1/8/8/8/8/1Q6/6K1 w - - 0 1",
                "8/8/3k4/8/8/8/8/4K2R w - - 0 1",
            };

            // Keep the benchmark independent of interactive UCI settings.
            // A previous `go searchmoves` / `go nodes` or a MultiPV request
            // must not leak into the fixed-position benchmark suite.
            setOpeningBookEnabled(false);
            setRootSearchMoves({}, false);
            setNodeLimit(0);
            setMultiPV(1);
            setDetailedInfo(false);
            setInfoInterval(100);
            ttClear();

            const auto t0 = std::chrono::steady_clock::now();
            uint64_t totalNodes = 0;

            for (const char* fen : BENCH_FENS)
            {
                Board benchBoard;
                benchBoard.loadFEN(fen);

                Move best;
                if (benchThreads == 1)
                {
                    best = findBestMove(benchBoard, benchDepth);
                    totalNodes += nodesSearched();
                }
                else
                {
                    ThreadPool pool(benchThreads);
                    pool.startSearch(benchBoard, benchDepth, -1);
                    best = pool.getBestMove();
                    totalNodes += nodesSearched();
                }

                std::cout
                    << "info string bench fen " << fen
                    << " bestmove " << uciMoveToString(best)
                    << std::endl;
            }

            const auto t1 = std::chrono::steady_clock::now();
            const double secs =
                std::chrono::duration<double>(t1 - t0).count();
            const double nps =
                secs > 0.0 ? double(totalNodes) / secs : 0.0;

            std::cout
                << "info string bench done"
                << " nodes " << totalNodes
                << " time " << std::fixed << std::setprecision(3) << secs
                << "s nps " << static_cast<long long>(nps)
                << " depth " << benchDepth
                << " threads " << benchThreads
                << " eval HCE"
                << std::endl;

            // Restore interactive configuration after the isolated bench.
            setOpeningBookEnabled(useOpeningBook);
            setMultiPV(multiPV);
            setDetailedInfo(detailedInfo);
            setInfoInterval(infoIntervalMs);
            setNodeLimit(0);
            setRootSearchMoves({}, false);
        }

        // ----------------------------------------------------
        // buildinfo
        // ----------------------------------------------------
        else if (token == "buildinfo")
        {
            printBuildInfo();
        }

        // ----------------------------------------------------
        // eval [fen]
        // Static evaluation of the current (or given) position,
        // through whichever evaluator is active. Used to verify
        // HCE wiring at the engine level.
        // ----------------------------------------------------
        else if (token == "eval")
        {
            stopCurrentSearch();

            std::string rest;
            std::getline(iss, rest);

            Board evalBoard = board;
            if (!rest.empty())
            {
                // trim leading spaces
                size_t b = rest.find_first_not_of(" \t");
                if (b != std::string::npos)
                    evalBoard.loadFEN(rest.substr(b));
            }

            std::cout
                << "info string eval "
                << evaluateBoard(evalBoard)
                << " (HCE"
                << "_cp, side-to-move POV)"
                << std::endl;
        }

        // ----------------------------------------------------
        // ponderhit
        // ----------------------------------------------------
        else if (token == "ponderhit")
        {
            writeDiagnosticLog("EVENT ponderhit_received");
            if (activePonderSearch && searching.load())
            {
                const bool clockStarted = activatePonderTiming();
                activePonderSearch = false;
                std::cout << (clockStarted
                    ? "info string ponderhit accepted; game clock started"
                    : "info string ponderhit accepted; no clock was supplied")
                    << std::endl;
            }
            else
            {
                std::cout << "info string ponderhit ignored: no active ponder search"
                          << std::endl;
            }
        }

        // ----------------------------------------------------
        // quit
        // ----------------------------------------------------
        else if (token == "quit")
        {
            stopCurrentSearch();
            break;
        }
    }

    stopCurrentSearch();
}
