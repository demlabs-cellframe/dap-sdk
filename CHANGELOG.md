# dap-sdk Changelog

## Shipped with cellframe-node 5.8 — 2026-12-03

Changes in this SDK compared to the 5.7 release. The 5.8 SDKs contain every
fix the 5.7 line received after the split — nothing on the 5.7 side is missing
here.

This is the infrastructure layer of the node: command-line and HTTP access,
the GlobalDB storage, HTTP parsing, crypto primitives. The work in 5.8 is
mostly about making these safe to expose and hard to knock over under load.

### Added

- **A standalone HTTP JSON-RPC service.** A second, purpose-built RPC endpoint
  next to the command-line server. It keeps connections alive between
  requests, parses each request body exactly once, and writes replies directly
  to the socket without building intermediate objects.

- **Rate limiting for the HTTP and CLI paths.** A token bucket per client
  caps request rates. Behind a trusted reverse proxy the limit follows the
  real end client from `X-Forwarded-For` — a proxy cannot be used to launder
  a flood, and the proxy itself is not punished for traffic it forwards. The
  local command-line client is never queued behind remote requests. A request
  over its limit receives an immediate HTTP 429.

- **A ban list for HTTP clients**, with a callback that lets services export
  and inspect it.

- **A command list endpoint.** The JSON list of registered commands, with the
  marks showing which of them are public, is served for documentation and
  monitoring tools.

### Changed

- **Command access control on the command-line server.** Three things
  together decide whether a caller may run a command: whether it arrives over
  loopback, whether it is a local socket peer running under the node's own
  user, and whether the command is in the administrator's `allowed_cmd` list.
  The list accepts the `allowed-cmd` spelling as well, so old configurations
  keep working. The default socket mode is documented as 0660.

- **The `version` command always answers.** A node's self-identification is
  what monitoring tooling reads to know what it is talking to; it is no longer
  subject to the access list, so tools that run as root with a reduced
  capability set can always read it.

- **GlobalDB is hardened for production use.** Each group's database handle
  is opened exactly once and never through a lookup; record lengths are
  overflow-checked; a raised size limit is applied to the already-open
  database instead of being silently cut back to zero; raw writes are signed
  and rejected objects are reported; text-key lookups can find deleted-record
  tombstones; the write queue drains before the storage driver closes.

- **GlobalDB fails soft when the disk is full.** A storage-full latch guards
  the synchronous and batch write paths and the worker backlog, so a full
  database degrades writes with clear errors instead of aborting the process.

- **HTTP parsing is strict.** `Content-Length` is parsed strictly with a 16 MB
  cap and a 413 response; there is no unbounded buffer growth on malformed
  input. The behaviour is covered by a regression test.

- **Cryptography defaults are safer.** Key material on disk is owner-only;
  outbound TLS peers are verified by default; the key-exchange body is
  capped and its parameters validated; the session store is bounded; the
  signature helper bounds-checks untrusted sign buffers before parsing.

- **Command-line server cleanups.** Wildcard CORS is gone, `::1` is
  recognized as loopback, password masking no longer writes past its buffer,
  the executor queue drains safely on shutdown, and a double slot acquisition
  in the raw-body backpressure wrapper is fixed.

### Fixed

- Build fixes for 32-bit Android, clang and Windows: an atomic
  function-pointer declaration, a portable type for `inet_addr()` results,
  and a unix-only helper declared only where unix sockets exist.
- A misplaced IPv4-mapped IPv6 prefix declaration in the command-line server.
- Empty HTTP 429 replies are reported as "busy" by the command-line client
  instead of a format error.
