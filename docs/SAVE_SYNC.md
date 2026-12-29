# PhantomKingdom save sync

Optional server-side storage of one opaque binary archive per existing Arena
account. It is independent of the legacy Arena HTTP listener and disabled by
default. The archive is not interpreted, merged or validated by the server.
A client must opt in and handle conflicts; this is not a substitute for backups.

## Deployment and security

This implementation is available on POSIX systems with `openat`, `flock`, atomic
same-directory `renameat`, and file and directory `fsync` (tested on Linux).
On Windows, enabling it fails startup; the rest of the server still works with
sync disabled. Use one server process per storage directory, on a local
filesystem that implements those operations correctly. It takes an exclusive
advisory lock for its lifetime. Do not edit the directory or run other writers
while the server is running; network filesystems and multiple hosts are not
supported. Restrict its permissions to the server user, and keep the account
file and archive directory on persistent, backed-up storage. Archive files are
mode 0600; their names are hex-encoded canonical account names, not user-supplied
paths. Archives are not encrypted at rest. Back up the account file and sync
directory together; restoring older backups can roll back revisions. Account
names are the storage identities: do not delete, reset, rename, or replace the
account store independently of its archives. Doing so can let a newly registered
account with a reused name claim an older archive. The legacy account store has
no immutable account IDs; coordinated backups and access to account management
are essential.

For example, create a private directory owned by the service user, then set:

```ini
arena_accounts = /var/lib/gamecommsd/gamecomms-arena.txt
sync_dir = /var/lib/gamecommsd/saves
sync_port = 9843
```

`sync_port=0` (the default) disables sync. The directory must already exist and
be writable. Startup requires an existing readable account file containing at
least one loadable account, to avoid starting against an accidentally missing
account store. Provision the first Arena account before enabling sync. The
account store is the same live store used by Arena, not a second copy; accounts
and password changes are shared. Arena's existing password hashes are unsalted SHA-1, not a modern
password KDF: protect the account file and require strong unique passwords.
For the shipped systemd unit, a service override can set
`StateDirectory=gamecommsd gamecommsd/saves` so systemd creates and grants the
dynamic service user access to the private subdirectory. Verify ownership and
access under the deployed systemd version.
The sync listener is **always** bound to IPv4 `127.0.0.1`, never the public
interface. It is plaintext HTTP, including the Basic credentials. Only trusted
local processes and a trusted local reverse proxy may reach it. Loopback is not
a security boundary against other local users. Do not forward this port,
expose it through a container port mapping, or connect to it remotely. Legacy
Arena's plaintext transports are separate and do not become safe through this
feature.

Terminate HTTPS with a trusted reverse proxy, validate its public certificate on
clients, and restrict routing to the exact endpoint. For example, with nginx,
substitute your host, certificate, and key; configure certificate renewal and
TLS policy according to your environment:

```nginx
# http context; tune limits to your traffic and monitor authentication failures
limit_req_zone $binary_remote_addr zone=pk_sync:10m rate=5r/m;
server {
	listen 443 ssl;
	server_name sync.example.org;
	ssl_certificate /etc/ssl/sync/fullchain.pem;
	ssl_certificate_key /etc/ssl/sync/privkey.pem;
	add_header Strict-Transport-Security "max-age=31536000" always;
	location = /v1/phantom-kingdom/save {
		limit_req zone=pk_sync burst=10 nodelay;
		client_max_body_size 1m;
		proxy_http_version 1.1;
		proxy_set_header Connection close;
		proxy_set_header Authorization $http_authorization;
		proxy_request_buffering off;
		proxy_buffering off;
		proxy_cache off;
		proxy_pass http://127.0.0.1:9843;
	}
	location / { return 404; }
}
```

Do not redirect plaintext requests containing credentials to HTTPS: clients must
start with `https://` and must not retry credentials on an untrusted redirect.
Never log Authorization headers, passwords or archive bodies. Protect proxy
logs and configure connection/request limits, TLS, firewall and monitoring.
If the proxy is on a different host, a separately authenticated encrypted tunnel
is required; do not send Basic credentials over a network in plaintext. The
service trusts neither `X-Forwarded-For` nor a proxy identity header. It has a
maximum of 16 simultaneous connections and a 30-second total connection deadline;
rate-limit per public client at the proxy, not by loopback address. Proxy-generated
errors can differ from the backend errors below.

## Through a bridge, for N-Gages

An N-Gage cannot do TLS. With

```ini
sync_tunnel = 1
```

(default 0; needs `sync_port` and `sync_dir`) the server also answers the
requests below on TCP port 9843 *inside* the tunnel that a bridge carries for a
registered N-Gage ([ARENA.md](ARENA.md)). The number is fixed and has nothing to
do with `sync_port`. No port of the computer is opened for it, and the loopback
listener stays as it is.

**This is not encrypted.** The Basic credentials, the save and the N-Gage's ID
go over the link from the bridge to the server as they are, like everything
else of the Arena there. Anybody who can read that link can take the account's
password and its save. Enable it only if the bridges reach the server over a
trusted network or a VPN, or if that risk is acceptable, and set an
`access_key`. Use no password that is used elsewhere.

The contract is the same, with the same accounts, revisions and limits for
failed logins, which count together with those of the HTTPS side. Different are:

* An archive has 65,536 bytes at most. A larger one, also one stored over
  HTTPS, gives `413 Content Too Large`; a save with its identity takes about
  11 KB.
* 2 connections for each N-Gage and 16 for all; more are reset.
* A connection whose request is not complete after 30 seconds is reset.

## HTTP contract

All paths below are relative to the HTTPS origin. Use HTTP Basic
`Authorization: Basic base64(username:password)` on **every** request. These
are the existing Arena account's actual password bytes, not its SHA-1 or a
new sync token. Arena usernames are case-insensitive for ASCII letters; the
original account spelling identifies storage. Basic's colon separator means
usernames containing `:` cannot use this API. A username is at most 32 bytes;
the decoded `username:password` is at most 1026 bytes, with no NUL bytes.
Passwords must be nonempty. The existing account must already have a password.
An unknown account, wrong password, or missing/invalid Basic header returns
`401 Unauthorized` with `WWW-Authenticate: Basic realm="PhantomKingdom"`.
After 10 failed logins for one account name within 15 minutes, or 60 failed
logins over all names within a minute, further attempts get `429 Too Many
Requests` with `Retry-After: 60` without the password being checked, even
when it is right. The account store separately refuses an account after 20
wrong passwords within 15 minutes on any protocol. Both limits are kept in
memory only. Failed logins (with the sanitised name, never the password) and
stored revisions are logged.
Authentication checks never create an account, change the password, or check or
bind an IMEI. Credentials are checked against the live store again when an
upload finishes.

`GET /v1/phantom-kingdom/save`:

* `200 OK`: raw archive bytes, `Content-Type: application/octet-stream`,
  `Content-Length`, and `ETag: "N"`.
* `404 Not Found`: this account has no archive.

`PUT /v1/phantom-kingdom/save`:

* Supply the entire archive as the body, `Content-Length`, and exactly one
  precondition. Length must be decimal without leading zeroes except `0`.
  `Content-Type: application/octet-stream` is recommended. Zero-length
  archives are allowed; the maximum is **1,048,576 bytes**.
* For first creation send `If-None-Match: *`. Success: `201 Created`, empty
  body and `ETag: "1"`.
* For replacement send `If-Match: "N"` using the exact last returned ETag.
  Success: `200 OK`, empty body and a new ETag. Every successful PUT increments
  the account's unsigned 64-bit revision, even for identical bytes. Revisions
  are canonical positive decimal digits without leading zeroes, surrounded by
  double quotes. Weak, wildcard, or multiple If-Match tags are not accepted.
* If the condition no longer holds, including replacement of a nonexistent
  archive, return `412 Precondition Failed` and do not change the archive.
  Fetch again and let the user resolve the conflict; do not blindly overwrite.
* Missing precondition returns `428 Precondition Required`; missing length
  returns `411 Length Required`; size above the limit returns `413 Content Too
  Large`. Invalid or duplicate preconditions, malformed/duplicate length,
  transfer encoding (including chunked), `Expect`, or malformed headers return
  `400 Bad Request`. Header bytes including the request line and final CRLF are
  limited to 8192; exceeding that limit returns `431 Request Header Fields Too
  Large`. Unknown paths and unsupported methods return `404 Not Found`.

Responses contain `Cache-Control: no-store` and `Connection: close`; errors have
short `text/plain` bodies. Backend storage or integrity errors return `500 Storage
Error`. Files and revisions are committed together with a flushed temporary file,
atomic replacement and directory flush. A failed response, connection loss, or
`500` after replacement may leave the outcome **unknown** (e.g. directory flush
failed). GET and reconcile before retrying. An early rejection while the client
is still sending a request body may appear as a connection reset instead of an
HTTP error. Revision exhaustion returns 500 and never wraps. Only one request
per connection is supported; request bodies must be fixed-length, not chunked.
No delete, list, cross-account selection, or unconditional overwrite endpoint is
provided.
