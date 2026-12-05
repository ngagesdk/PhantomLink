# Pocket Kingdom leaderboard website

The game server can serve this HTML5 site and its Phantom Kingdom logo. The
web-sized `kingdom-logo-web.png` is optimized from `logo.png` to fit the server's
64 KiB asset limit. At startup and after Pocket Kingdom updates, the server
writes a fresh `data.json` from its live state into `pk_web_root`. An external
web server can serve this directory as its document root. Requests to
`/pk/data.json` also regenerate and return the snapshot. The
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
`http://127.0.0.1:8000/pk/`. The site is also available through
Arena's existing HTTP transport. Asset and data URLs are limited to the site
files and `/pk/data.json`.

The endpoint exposes player names, Arena profile quotes, VP, loot, auction
information, current online presence, game mode and reported game area without its own
authentication or TLS. Enable it only with appropriate permission (including
permission to publish presence, mode and area) and on a trusted network or behind a
secured reverse proxy. The game server's existing direct listener settings
control its network exposure. Until a game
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
not established. Top unit, items, throne room and vault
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

## Live world map

The optional SVG map is a schematic: area positions and connecting roads match
Pocket Kingdom, but it does not reproduce the original artwork or terrain. To
configure it, generate `map.json` locally from your own supported, uncompressed
Pocket Kingdom v. 110804 `6RAH.APP` (Python 3 required):

```text
python make-map.py "C:\game\6RAH.APP" "C:\pk_web_root\map.json" --area-data "C:\game\area.dat"
```

The language-specific `area.dat` argument is optional; without it the map uses
`Area N` labels. The generator validates the executable header, table bounds,
positions and road endpoints. Its output contains game-derived data: keep it
out of the repository, and publish it only if you have the necessary rights.
It contains no original artwork. The built-in HTTP server serves only the exact
`/pk/map.json` path and applies its normal 64 KiB asset limit. External web
servers must also allow access to this file. If the file is absent or invalid,
the online table remains available and the site retries loading it automatically.
Reload the website after replacing a map that was already loaded.

Each marker counts mapped online players; the table beside the map shows all
online players, their locations and their current Ranked or Scrimmage mode.
Unknown modes and unknown or unmapped areas remain visible. Select a
marker or mapped location by mouse, touch or keyboard to focus on that area, and
use Show all areas to restore the full table. The map and table poll for updates
every five seconds without reloading the page. A failed refresh leaves the
previous data visible with a warning; updates depend on the game reporting an
area and the server publishing the snapshot. Configure external web servers and
proxies not to cache `data.json`. A marker represents the last area reported by
the game, not a precise in-area position. Older servers without area IDs cannot
populate markers, even if they provide location names.

## Ranking rules

Owners are ranked by peak VP and looters by peak loot; the other value breaks ties,
and equal entries share a competition rank (1, 1, 3). The monthly board uses the
current UTC month. Only summary reports received while the player is in the Ranked
room update the tracked rankings. Scrimmage, Auction, and unknown-room reports are
ignored. Rankings are approximations, not the original game's, and the site shows
no scores or methods.

Loot is a balance, not cumulative loot earned or stolen; spending and other
sources affect it. VP is a broad progress indicator, not a confirmed PvP win
count. Earlier peaks cannot be reconstructed. Existing saved summaries and
synced-save snapshots have no mode provenance, so their values can still appear in
rankings until replaced by Ranked reports; this also applies to snapshots synced
after this change. Monthly loot tracking starts with the first Ranked report after
this version is deployed; an existing monthly VP peak remains valid in its month.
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
integer ranks. Live boards may carry an optional `method` string, which the site does not display. For available boards, an
omitted player is unranked. The site sorts by supplied rank and does not infer
a ranking formula or break ties.
Boards must include all ranks intended to appear on profiles.

A player has a stable `id`, `name`, `topUnit`, `loot`, `victoryPoints`, `labLevel` (the in-game kingdom level, counted from VP thresholds 10, 40, 70, 110, 150, 200, 250, 300, 350, 400),
`topItems`, `recentAuctions`, `throneRoom`, `vault`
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
auction results may be incomplete. `onlineUsers` is the current set of players
registered in a Pocket Kingdom room, excluding players who logged out or left.
Its `location` is the current live area name from `area.dat` in `pk_game_data`,
or `Area N` if the name is unavailable, or null until the game reports an area.
`areaId` is the non-negative live area number, or null if unknown; older
snapshots may omit it. `mode` is `Ranked` or `Scrimmage` according to the
current room's lobby, or null in other lobbies or when unknown; older snapshots
may omit it. The name lookup works without save sync. The website
displays the map and online table first and refreshes them every five seconds.
Older snapshots without `onlineUsers` show that live presence is unavailable.
Live areas may differ from save-derived profile locations.

Run `node --test app.test.js` to test the site and `python test_make_map.py`
to test the generator without game data. The game server tests cover collection,
persistence and the direct HTTP endpoint.
