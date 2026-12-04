# Pocket Kingdom leaderboard website

The game server can serve this HTML5 site and its Phantom Kingdom logo. The
web-sized `kingdom-logo-web.png` is optimized from `logo.png` to fit the server's
64 KiB asset limit. At startup and after Pocket Kingdom updates, the server
writes a fresh `data.json` from its live state into `pk_web_root`. An external
web server can serve this directory as its document root. Requests to
`/pocket-kingdom/data.json` also regenerate and return the snapshot. The
configured directory must be writable by the game server and readable by the
web server. No separate data-generation script is needed. The bundled
`data.json` is a **fictional test fixture** and is replaced by the first
successful live generation.

## Deployment

Copy this directory to a location readable and writable by the game server and
configure its path with `pk_web_root` (or `--pk_web_root=DIR`). The default is
empty, which disables the site and JSON endpoint. The game server creates or
refreshes `data.json` in this directory at startup and after Pocket Kingdom
updates. Configure `pk_data` to persist kingdoms and auction history
across restarts. Enable the direct Arena HTTP listener with `direct=1`, and
choose `direct_bind` and `direct_http_port` as
appropriate. For example, with a loopback listener on port 8000, open
`http://127.0.0.1:8000/pocket-kingdom/`. The site is also available through
Arena's existing HTTP transport. Asset and data URLs are limited to the site
files and `/pocket-kingdom/data.json`.

The endpoint exposes player names, Arena profile quotes, VP, loot and auction
information without its own authentication or TLS. Enable it only with appropriate
permission and on a trusted network or behind a secured reverse proxy. The game server's
existing direct listener settings control its network exposure. Until a game
sends a summary or a supported save is uploaded, VP and loot are unknown, not
zero; reported values can be stale. `updatedAt` is JSON generation time, not
the player's last visit. The endpoint returns HTTP 503 and logs an error if generation or writing the output
file fails, or the JSON exceeds 60,000 bytes. It does not expose the state file
or pending messages.

Player names are byte-based: non-ASCII bytes are represented as U+00XX in JSON.

## Current limitations

The server stores the latest kingdom summary and up to five collected auction
results per player, starting when this version is deployed. The history records
collection time, item bytes, outcome and the amount received, paid or refunded;
older and uncollected results may be missing, and undecoded item bytes are
shown as codes. No records means unavailable, not proof of no auctions. The
original leaderboard rules and much of the summary's unit/profile format are
not established. Top unit, skill rating, lab level, items, throne room and vault
remain unavailable. The quote comes from the matching Arena account profile,
not the game summary; missing or empty quotes are unavailable. This does not
recreate the original site's complete data collection or functionality.

POSIX server builds require zlib development headers and library. When save sync
is enabled, the server also reads validated plain PhantomKingdom `save.dat`
files from the account's synced ZIP at startup and after a successful
upload. This publishes VP, loot, the top unit (highest rank) and the current
location; these are save snapshots, not guaranteed current values or PvP counts.
Unit and area names are not in the save, so set `pk_game_data` to a directory
holding the game's `unit.dat` and `area.dat` (not shipped here); without it
top unit and location stay unavailable. At startup a usable save takes precedence over an existing
summary because old summaries have no reliable timestamp; afterward the most
recently received supported save or game summary wins. Unit and location values always come
from the last usable save. Unsupported encrypted phone saves, invalid archives,
and saves with invalid checksums are ignored and logged. Sync is optional and
original N-Gage protocol and game state are unchanged. Only derived statistics
are published, not the archive or device identity. Enable the public site only
with players' permission, including permission to publish save-derived statistics.

## Approximate ranking rules

The server records each summary's VP and loot balance. Higher composite scores
rank first; equal scores share a competition rank (1, 1, 3), with names in
bytewise order within ties. A player without a summary or usable save is not
ranked. Rankings combine the existing summary peaks with the latest usable save
snapshot; older overwritten saves are not preserved as historical peaks. A save
contributes to the month of its upload, which may differ from when it was played.
Both input peaks are shown with each score; they may come from different reports.
The following integer formulas are design choices, not recovered game rules:

- **All-Time Owners:** `1000 * peak VP + floor(peak loot / 1000)`.
- **Monthly Owners:** the same formula using peak VP and peak loot observed in
  the current UTC calendar month. Only players with both observations in that
  month are ranked. The first report counts its entire balances, not just gains
  during the month; this is a monthly high-water mark, not monthly progress.
- **All-Time Looters:** `100 * peak VP + floor(peak loot / 10)`. Loot is weighted
  more heavily: 1 VP has the same score value as 1,000 loot, versus 1,000,000
  loot for the owner boards. These exchange rates are approximate choices, not
  measured original-game economics. Scores use 64-bit integer arithmetic.

Loot is a balance, not cumulative loot earned or stolen; spending and other
sources affect it. VP is a broad progress indicator, not a confirmed PvP win
count. Earlier peaks cannot be reconstructed: existing saved summaries initialize
all-time peaks. Monthly loot tracking starts with the first report after this
version is deployed; an existing monthly VP peak remains valid in its month.
Reports can be stale or miss activity between reports. A backwards clock does
not overwrite a later monthly observation; correct the clock to restore normal
monthly tracking. Players may submit unverified values and rankings are not
cheat-resistant.

PvP units owned, wins and losses are exposed as null (unavailable), not zero,
and are not included in the scores. The summary contains an undecoded unit
and party table; its layout does not establish an owned-unit count or which
units were gained in PvP. The server sees attack and battle-start relays but
not a verified outcome, and a battle start is not a win. Decoding the retail
protocol or obtaining reliable outcome reports is necessary before those
statistics can be tracked and fairly included in a formula.

The [archived original owner board](https://web.archive.org/web/20051018050303/http://pocket-kingdom.com/n-gage/web/en/pocketkingdom/rankings.jsp)
shows that displayed current VP and loot do not determine its ordering.
[Google Play Games leaderboard documentation](https://developer.android.com/games/pgs/leaderboards)
and its [TypeANumber sample](https://github.com/playgameservices/android-basic-samples/blob/master/TypeANumber/src/main/java/com/google/example/games/tanc/MainActivity.java)
provide a general best-submitted-score reference, not Pocket Kingdom's rules.
Google's documented periods are daily, weekly and all-time, not monthly; this
site's UTC calendar month is an independent choice.

## Data contract

The JSON `version` is `1`, `description` describes its source, and `updatedAt`
is a UTC ISO 8601 timestamp. The leaderboard keys are `allTimeOwners`,
`monthlyOwners`, and `allTimeLooters`. Each has a displayable `period` and
`entries`: null means unavailable; an array contains player IDs and positive
integer ranks. Live boards also provide a `method` description and each entry
has non-negative integers `score`, `peakVictoryPoints` and `peakLoot`. The site
accepts older fixtures without these optional fields. For available boards, an
omitted player is unranked. The site sorts by supplied rank and does not infer
a ranking formula or break ties.
Boards must include all ranks intended to appear on profiles.

A player has a stable `id`, `name`, `topUnit`, `loot`, `victoryPoints`,
`skillRating`, `labLevel`, `topItems`, `recentAuctions`, `throneRoom`, `vault`
and `quote`. The optional `pvpUnitsOwned`, `pvpWins` and `pvpLosses` fields
are null when unknown. Unknown values are null. `topItems` is null or an ordered array
of up to five names; `recentAuctions` is null or an array of up to five objects
with `item`, UTC ISO 8601 `date`, `result`, and nullable `loot`. The site uses
auction dates for sorting but does not display them. Empty arrays mean known to
be empty. Numbers are non-negative. Text is rendered as text, not HTML. The
site removes non-ASCII punctuation and symbols from displayed text, without
changing the stored data; letters in other languages are retained. The server
uses the ASCII-case-insensitive player name as its ID.
Profile links use `?player=`. `auctionHistoryPartial` indicates that the
auction results may be incomplete.

Run `node --test app.test.js` to test the site. The game server tests cover
collection, persistence and the direct HTTP endpoint.
