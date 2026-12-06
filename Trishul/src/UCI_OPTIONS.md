# Trishul UCI options (HCE)

Generated from the engine's own `uci` output.

| Option | Type and range |
|---|---|
| Hash | spin default 64 min 1 max 4096 |
| Threads | spin default 1 min 1 max 256 |
| UseBook | check default true |
| BookFile | string default OpeningBook.txt |
| Clear Hash | button |
| DetailedInfo | check default false |
| Ponder | check default true |
| MultiPV | spin default 1 min 1 max 32 |
| Move Overhead | spin default 20 min 0 max 5000 |
| InfoInterval | spin default 100 min 0 max 5000 |
| DebugLog | check default false |
| LogFile | string default trishul_uci.log |

Notes:
- `Move Overhead` is subtracted from each clock-based search budget (default 20 ms).
- `UseBook` loads `BookFile` (default `OpeningBook.txt`).
- `Clear Hash` resets the transposition table.
- `DebugLog` / `LogFile` write diagnostic events to the log file.
