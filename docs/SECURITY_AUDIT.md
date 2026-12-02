# Security audit: gamecommsd (endpoint server)

Scope: `server/` (session manager and network front end), the shared
protocol library in `protocol/` that the server parses untrusted input with,
and the PC bridge's link id generation (`pcbridge/src/pcb_main.c`), which
determines how well the server's session resumption can be protected.
The N-Gage DLL and ESP32 firmware were not audited beyond the parts they
share with the server.

Every finding below was reproduced against the original code with a
proof-of-concept test under AddressSanitizer/UndefinedBehaviorSanitizer
before it was fixed. The tests live in `server/tests/test_core.c`
(`test_sec_*`) and now serve as regression tests; each can be run on its own
with `test_server_core <test name>`.

## Findings

| # | Severity | Finding | Precondition |
|---|---|---|---|
| 1 | Critical | Heap use-after-free via a second HELLO on an established connection | any registered client |
| 2 | Critical | Heap use-after-free via malformed HELLO, then transport close | any registered client |
| 3 | High | NULL pointer write (crash) via CLOSE + HELLO in one read | network access only |
| 4 | High | NULL dereference (crash) in `session_end()` via re-entrant peer destruction | host + stalled client |
| 5 | High | NULL dereference (crash) in `h_kick()`, same root cause as 4 | host + stalled client |
| 6 | High | Session hijack of a live player by presenting its link id | knowledge of a 32-bit link id |
| 7 | Medium | Unbounded unauthenticated connections lock out all players | network access only |
| 8 | Medium | Unlimited online guessing of the access key, non-constant-time compare | network access only |
| 9 | Medium | Predictable session ids defeat hidden sessions | any registered client |
| 10 | Low | Log forging and terminal escape injection through peer strings | network access only |
| 11 | Medium | PC bridge link ids from clock-seeded `rand()` (resumption credential) | knowledge of bridge start time |

### 1, 2: use-after-free of a peer still referenced by its session

The server sometimes marked a peer dead with a bare `p->dead = 1` instead of
going through `peer_kill()`, so the peer was freed while its session still
pointed at it. Two routes reached this:

1. `peer_on_hello()` treated any HELLO naming a known link id as a
   resumption, even on a connection that was already established and
   registered. The established peer was retired without leaving its session.
2. `gc_link_reject()` (malformed HELLO) closed the link without telling the
   owner. On the next transport close the registered peer looked like it had
   never connected, and `gcs_core_conn_closed()` flagged it dead directly.

The next message routed to that session (for example a JOIN, which notifies
the host) wrote through the dangling pointer.

### 3: frames processed after the link was closed

The deframer keeps decoding frames from the same read after a CLOSE or
REJECT. A HELLO following a CLOSE reached `peer_on_hello()` for a peer
`peer_kill()` had already detached, which then executed
`o->conn = p->conn; o->conn->peer = o;` with a NULL connection. Two
unauthenticated TCP connections were enough to crash the server.

### 4, 5: re-entrant peer destruction

`peer_send_raw()` killed a peer synchronously when its outbound queue
overflowed. `session_end()` and `h_kick()` sent a notification and then
dereferenced the member pointer, which the nested kill had already cleared.
A host and one client that stops reading could crash the server at will.

### 6: session hijack

The 32-bit link id was accepted as sufficient proof to take over any peer,
including one whose connection was alive. The victim was disconnected and
its traffic was routed to the attacker. Combined with finding 11, link ids
from the PC bridge were guessable.

### 7 to 10

- Connections in `WAIT_HELLO` never timed out, and each held a peer slot.
- `REGISTER` with a wrong access key could be repeated without limit on one
  connection, and the key was compared with `strcmp`.
- Session ids came from xorshift32, whose output equals its state. One
  observed id predicts all later ids, so hidden sessions are joinable by id.
- Registration names and ERROR texts were logged before sanitisation.

## Fixes

### Session manager (`server/src/gcs_core.c`)

- Deferred destruction. Sends never destroy a peer; an overflowing peer
  is marked `doomed` and killed at defined safe points (end of input
  processing, transport close, timer poll). This removes the re-entrancy
  class behind findings 4 and 5 instead of patching individual call sites.
- One cleanup path. Every peer death goes through `peer_kill()`, which
  leaves sessions and clears reservations. Before memory is released,
  `peer_scrub_refs()` verifies no session still references the peer, and
  dead sessions are unlinked from all peers (defence in depth; logged as an
  internal error if it ever triggers).
- State before notification. `session_end()`, `h_kick()` and
  `h_peer_accept()` update all membership state before sending anything.
- Handshake rules. One HELLO per connection; a different second HELLO
  closes the connection. HELLOs on dead or detached peers are ignored.
  A link whose connection is still alive is only resumed from the same
  source address; otherwise the resume waits until the old connection is
  declared dead (at most the link's 20 s dead time).
- Limits. Connections without a completed handshake are closed after
  `hello_timeout_ms`. A connection is closed after `max_auth_failures` wrong
  keys; keys are compared in constant time. Lingering connections whose link
  was closed are released.
- Unpredictable ids through `gcs_core_set_random()`, backed by the OS
  CSPRNG in `gcs_main.c`.
- Input hygiene. All log lines are stripped of control characters; all
  `strcpy`/`strncpy` replaced with a bounded copy; `SESSION_STATE` values are
  validated; slot indices are range checked before use.

### Link layer (`protocol/src/gc_link.c`)

- Frames after a CLOSE, REJECT or drop in the same input are ignored.
- Rejecting an established link reports `GC_LE_CLOSED` to the owner.

Both changes apply to all users of the library and match the documented
semantics; the bridge and DLL test suites pass unchanged.

### Network front end (`server/src/gcs_main.c`)

- OS CSPRNG (`/dev/urandom`, `BCryptGenRandom`); the server refuses to start
  without one.
- Per source address: concurrent connection limit and a token-bucket rate
  limit for new connections (loopback exempt by default, see below).
- Accept and UDP processing bounded per loop pass, so floods cannot starve
  established connections.
- UDP discovery answers are globally rate limited (the answer is larger than
  the request).
- Output buffer per connection reduced to 256 KB.
- Strict configuration parsing: range-checked integers, over-long strings
  are errors rather than silent truncation, over-long config lines rejected.
- `sigaction`, `sig_atomic_t` flags, Windows console handler, thread-safe and
  failure-safe timestamp formatting, `MSG_NOSIGNAL`.

### PC bridge (`pcbridge/src/pcb_main.c`)

- Link ids from the OS CSPRNG; a device is refused if none is available.

### Build and deployment

- Server binaries: stack protector, stack clash protection, CET where
  supported, `_FORTIFY_SOURCE=2` when compiling with optimization, PIE, full
  RELRO, `BIND_NOW`, non-executable stack; `/GS /sdl /guard:cf` on MSVC.
  Flags are probed per compiler.
- systemd unit: device, kernel, namespace and system call restrictions,
  empty capability set, `MemoryDenyWriteExecute`, restricted address
  families.
- CI: new `fuzz` job runs both libFuzzer harnesses on every push.

## Verification

- All 9 existing test suites pass under ASan + UBSan, including the
  real-socket end-to-end tests with `gamecommsd`, the PC bridge and the
  simulated BlueZ stack.
- 13 security regression tests, plus tests proving that legitimate
  resumption still works (half-open connection from the same address, and a
  detached link resuming from a new address).
- libFuzzer (ASan + UBSan) on the hardened code: the protocol decoders and
  the stateful core harness (8 simulated connections, correctly sequenced
  link frames, invariant checks for writes to closed transports and log
  injection) ran several million executions without findings. Harnesses:
  `server/fuzz/`.
- cppcheck: two reports, both reviewed as false positives.
- Release builds with no compiler warnings on GCC/Clang (Linux) and MinGW
  (Windows cross build). MSVC builds and running the Windows binaries were
  not tested.

## Residual risks

- Resumption credential. A detached link can be resumed by anyone who
  presents its 32-bit link id during the link grace period (20 s by default).
  Rate limits make guessing impractical for a single source, and the bridge
  now uses unpredictable ids, but the proper fix is a longer server-issued
  resume token. That is a protocol change across server, bridges and DLL.
- Local tunnels. Behind SSH port forwarding or stunnel every client
  appears as `127.0.0.1`. The same-address resume rule and per-address limits
  then cannot tell bridges apart. A VPN such as WireGuard keeps distinct
  addresses.
- No transport security. As before, TCP traffic and the access key are
  cleartext; remote access must go through a trusted VPN or tunnel.
- Trusted peers inside a session. A malicious host can still cause slow
  clients to be dropped by flooding them, which is inherent to relaying.

# Second audit (December 2026): new game services and save sync

Scope: everything added to `server/` since the first audit, with the focus on
the PhantomKingdom save sync (`gcs_sync.c`) and every path that can change
the credentials it trusts: Rifts and Pathway to Glory, SSX Out of Bounds,
SNAP, Pocket Kingdom, SegaChat roster and scores, the direct (GPRS)
listeners, generated pages, the Habbo Console and the shared account store.

Save sync itself held up well. Its HTTP parser, Basic decoding,
preconditions, storage names and atomic writes had no exploitable defect.
Its real exposure is indirect: an archive belongs to whoever holds the Arena
account's password. So every route to a foreign account, over any game
protocol, is also a route to that player's save, and those routes ranked
highest here.

Fixes come with regression tests, and the full host suite passes under
ASan/UBSan. On the original code the Rifts test reports an ASan
heap-buffer-overflow (a 384-byte write out of bounds).

## Fixed

| # | Severity | Finding | Precondition |
|---|---|---|---|
| 12 | Critical | Heap overflow in Rifts chunk reassembly: later chunks were checked against their own `total`, not the buffer size set by the first chunk, and `offset + len` could wrap | Any SNAP user in a Rifts lobby |
| 13 | High | Account takeover from the same public address. A SOAP call without a cookie runs as the latest login from that bridge or IP (carrier NAT), and `changePassword` did not need the old password. It now needs the old password or the login's session cookie | Shares the victim's address |
| 14 | High | Unlimited online guessing of passwords (XMPP, SOAP, SSX logon and change) and of SSX security answers. A right answer resets the password and returns it | Network access only |
| 15 | High | SNAP session table (64) filled by datagrams that never log in, or whose login was refused, for 30 minutes | Network access (direct mode) |
| 16 | Medium | Account names starting with `#` were read back as comments. After a restart the name, and with it the name's save archive, could be registered by anyone | Any new account |
| 17 | Medium | Roster file record injection: an offline message longer than the load buffer once escaped was split, and its rest was read as forged friendship or message records | Any SegaChat account |
| 18 | Medium | One player could hold all 32 Rifts action slots | Any Rifts player |
| 19 | Medium | Save sync: no server-side throttling or logging of failed logins, so guessing relied on the proxy alone | Reaches the sync listener |
| 20 | Low | Community session ids were derived from time, `clock()` and a pointer, not from the CSPRNG | None |
| 21 | Low | Stored XML attribute injection: a client-reported game class was written unescaped into `gameId` of generated list pages | Any SegaChat account |
| 22 | Low | Save sync temporary files of an interrupted upload were never removed | Process crash |

### Changes

- **`gcs_rifts.c`:**
  - Every chunk must match the stream size and type of the first chunk.
  - The range check is done in `size_t` without overflow, and each chunk must have its exact length.
  - At most 4 actions can be in progress per player.
- **`gcs_accounts.c`:**
  - A per-account guessing throttle: after 20 failures in 15 minutes, further attempts are refused without being checked. Every protocol shares it, and it is kept in memory only.
  - `gcs_accounts_guess_allowed`/`_failed` apply the same throttle to the SSX security answer.
  - Names may not start with `#`.
- **`gcs_native.c`:**
  - `changePassword` checks the old password when one is sent. Without one, it requires the login's session cookie, not the shared address fallback.
  - Session ids mix in 128 bits from the CSPRNG.
- **`gcs_snap.c`:**
  - A session that is not logged in is dropped after 15 s.
  - A refused re-login also ends the earlier login, so no half session with uid 0 is left behind.
- **`gcs_roster.c`:** the load buffer fits the worst escaped record, and longer lines are skipped whole.
- **`gcs_pages.c`:** `gameId` is escaped.
- **`gcs_sync.c`:**
  - Failed logins are throttled. After 10 failures for one account name in 15 minutes, or 60 over all names in a minute, the server answers `429 Too Many Requests` with `Retry-After: 60` without checking the password.
  - Failed logins and stored revisions are logged. Names are sanitised, and passwords are never logged.
  - Stale `.sync-*` temporary files are removed at startup, under the exclusive lock.

### Regression tests

- `tests/server/test_rifts.c`: `test_sec_chunks`.
- `tests/server/test_accounts.c`: `test_sec_names_and_guessing`.
- `tests/server/test_direct.c`: `changePassword` from a shared carrier address.
- `server/tests/test_sync.py`:
  - 429 with `Retry-After`, and other accounts unaffected.
  - Throttling reset by a restart.
  - Removal of a stale temporary file.

## Open findings (not fixed in this pass)

These need game-protocol knowledge, or behaviour changes that should first be
confirmed on hardware.

**High**

- **Rifts authorization.** Handlers act on any battle id and take the acting user from the stream, never from the SNAP login (`q->user` is unused). Any Rifts player can end, overwrite or drop other players' battles, add turns, and replace friend lists.
  - Fix: use the login name and require battle membership.
- **SSX upload limits.** Uploads have no size or count limit beyond 256 KB per file and 1024 free accounts, which adds up to GiBs of RAM and disk. `save()` also rewrites everything synchronously.
  - Fix: cap career and shadow sizes to the real formats, add global quotas, and rate-limit MT_CREATE.
- **XMPP account creation.** XMPP creates accounts on first login without limit, so 1024 names lock every game out of registration.
  - Fix: rate-limit creation per address, and consider expiring accounts that are never used.

**Medium**

- **SSX unauthenticated UDP:**
  - Plaintext messages are accepted in an encrypted, logged-in session (spoofed uploads and logouts).
  - Each datagram can cost two unauthenticated RSA private-key operations (CPU).
  - Reflection and amplification of up to about 10,000× (MT_DISC_FILE, MT_DL_OBJECT).
  - Spoofed sources evict logged-in sessions and direct clients by LRU.
- **Pocket Kingdom identity.** Names are truncated to 15 characters, so `LongPlayerName0` owns the mail, auctions and bids of `LongPlayerName01`.
- **SNAP rooms and lobbies:**
  - Any room member can set STAT/MAXI of the permanent rooms.
  - Lobbies (16) are created for any name and never freed.
- **Shared stores.** One account can fill the store limits for everyone: offline messages, friend requests, scores and lobbies. Every change rewrites the whole file.
- **Address-based identity.** The address fallback is still used for read-only and profile operations, so neighbours behind the same address can view or edit each other's profile and Habbo messages. Only the password change is closed.
  - Fix: require the session cookie for all private operations once the client's cookie handling is confirmed.
- **Direct TCP slots.** There are 128 slots with a 30-minute idle timeout, and connections stay half-closed after an answer.

**Low**

- PtG non-hosts can relay host-only message types.
- Signed overflow in score and tournament sums.
- Windows device names (`/CON`) in `www_root` paths.
- Account enumeration through the ranking search.
- The IMEI binding is optional and self-reported.
- XMPP accepts the stored SHA-1 as the password, so reading the account file gives access to every account.

**Save sync, by design**

- The single-threaded server runs `fsync` for each upload inside its event loop.
- The throttle lets anyone lock a named account out temporarily (429). This is a deliberate trade against password guessing.
- Archives are not encrypted at rest.
- Passwords are stored as unsalted SHA-1 shared with Arena.
