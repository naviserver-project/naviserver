**********************************************************************
# NaviServer 5.2.0, released 2027-01-01
**********************************************************************

NaviServer 5.2.0 is a feature release that carries forward the bug fixes
from 5.1.3. The fixes listed below are additional to that release.

Changes relative to NaviServer 5.1.3:\
316 files changed, 36741 insertions(+), 3992 deletions(-)

New Features
------------

### Module inventory and Tcl reloads

- Use `ns_server modules` to see which native and Tcl components have
  loaded for a virtual server. Modules that provide a version and build tag
  can be matched to the code actually running on a machine. You can also
  distinguish modules shared by the process from those loaded for one
  virtual server.
  [Module inventory](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_server.html#6)
- Use `ns_module files` to see the effective path of each Tcl file and
  whether it can be reloaded. This is especially useful when a private
  library overrides a file from a shared installation.
- Deploy changes to reloadable Tcl definitions without restarting the
  server. `ns_module require` records dependencies and `ns_module reload`
  reloads prerequisites before affected dependents, even across module
  boundaries. The updated definitions are published to worker interpreters
  through the normal blueprint mechanism.
  [Module dependencies and reloads](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_module.html#1)
- Reload selected core Tcl files with `ns_module reload -core`. Startup
  files such as `init.tcl` and compiled module code still require a
  restart for changes to take effect.
- The `nsstats` web interface exposes the inventory and reload controls.
  **Process and servers** lists loaded modules. **Tcl Libraries** shows
  effective files and package provenance, and lets administrators reload
  eligible modules and core Tcl files for the current virtual server.
- Use `ns_package_provenance get` to see which file provided a Tcl
  package and where it was successfully required. This helps track down
  unexpected package versions and dependencies per virtual server.
  [Package provenance](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_package_provenance.html#1)

### Database access and bulk imports

- The `-bindvars` option on `ns_db` query and execution commands
  generalizes the bind variables previously available through `nsdbpg`.
  Applications can pass typed SQL parameters through drivers that
  support bind variables. `ns_db bindinfo` shows which types a handle
  supports, such as binary data and one-dimensional native SQL arrays.
  [SQL bind variables](https://naviserver.sourceforge.io/5.2/nsdb/files/ns_db.html#section3)
- Use `ns_db withhandle` to acquire a pooled handle for a Tcl script
  and return it to the pool even when the script exits with an error.
  The command can also borrow a handle that the caller already owns.
  [Scoped database handles](https://naviserver.sourceforge.io/5.2/nsdb/files/ns_db.html#36)
- Use `ns_db batchinsert` to load prepared Tcl rows or an existing
  record batch through a driver that supports bulk insertion. Column
  mapping and explicit NULLs let callers describe the destination data.
  The caller controls the transaction and can commit inserted rows and
  their import checkpoint together.
  [Bulk insertion](https://naviserver.sourceforge.io/5.2/nsdb/files/ns_db.html#4)
- Use per-handle database statistics, where supported, to examine the
  work done on one connection alongside the existing pool-wide totals.
  [Database statistics](https://naviserver.sourceforge.io/5.2/nsdb/files/ns_db.html#34)

### Outbound connections and DNS

- When a DNS name resolves to several IP addresses, timed TCP connects can
  try those addresses in parallel with staggered starts. This applies to
  multiple addresses in one family as well as a mix of IPv4 and IPv6.
  A slow or unreachable endpoint is less likely to delay a usable one.
  On a cold lookup, the core can start using addresses from one family
  while the other lookup completes.
  [Timed TCP connections](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_sockopen.html#1)
- Use `-timeout` on `ns_addrbyhost` and `ns_hostbyaddr` to bound
  how long a request waits for an uncached lookup. A zero timeout checks
  only the cache. Tcl error codes let callers distinguish a timeout from
  other DNS failures. The DNS wait and TCP connect have separate budgets.
  [Forward lookup](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_addrbyhost.html#1) ·
  [Reverse lookup](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_hostbyaddr.html#1)
- Bind `ns_connchan connect` to a specific local address or port using
  `-localhost` and `-localport`. This lets applications select a source
  interface on a host with multiple addresses.
  [Outbound connection options](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_connchan.html#7)

### Detached HTTP responses

- Use `ns_connchan detach -autoheaders` to hand a response to a
  background job and free the connection thread for other requests.
  NaviServer preserves the pending status and headers and emits them
  before the first body write, or on close for a response without a body.
- The same Tcl code can send response headers over HTTP/1 or HTTP/3.
  The background job still supplies the body and handles any framing
  its response requires.
  [Detaching with automatic response headers](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_connchan.html#2)

### Socket activation and startup

- A service manager can bind listening sockets before NaviServer starts
  and pass them to the server. This lets NaviServer run as an unprivileged
  service account while accepting traffic on ports such as 80 and 443.
  Socket activation removes the need for the command-line prebind options
  `-b` and `-B` for those listeners. When the manager keeps a listener open
  during a restart, new connections can queue while the server starts.
- On Linux, configure a systemd `.socket` unit with `Accept=no` and
  build NaviServer with systemd support. On macOS, configure the job's
  socket group as `NaviServerListeners`. Configure matching listener
  addresses in NaviServer. Both integrations are experimental.
  [Running NaviServer under systemd](https://naviserver.sourceforge.io/5.2/manual/files/admin-running.html#subsection4)
- NaviServer can adopt TCP and UDP sockets and pathname-based Unix
  stream sockets where the driver supports them. The systemd-compatible
  path requires a build that detects `sd_listen_fds()`. The macOS
  path uses `launch_activate_socket()`.
- On NetBSD and OpenBSD, configure a TCP service with `inetd` in
  `wait` mode and launch `nsd --inetd -t /path/to/nsd.tcl`. Use the
  absolute path to `nsd` as the first server argument in `inetd.conf`
  and configure the matching address and port in NaviServer. The
  process stays in the foreground and takes over the listener from
  standard input. When NaviServer exits, `inetd` keeps the listener
  open and can start a new process on the next incoming connection.
  [The `--inetd` startup option and configuration example](https://naviserver.sourceforge.io/5.2/manual/files/admin-running.html#1)

### Static mappings and request registration

- A single `ns_param map {GET /prefix /directory}` entry in a virtual server's
  fastpath configuration combines handler registration and the directory
  mapping that previously needed separate settings. The optional directory
  lets administrators mount a separate tree, such as an ACME challenge
  directory, without changing the site's page root.
  [Virtual-server fastpath configuration](https://naviserver.sourceforge.io/5.2/manual/files/admin-config-params.html#subsection15)
- Use `-server` on the `ns_register` family of request registration
  commands when a shared initialization script needs to register handlers
  for a specific virtual server.
  [Request registration commands](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_register.html)

### Shared state and caching

- Use `nsv_array create -scope process` when trusted applications in
  different virtual servers need to share a value or a coordination
  record. Existing arrays continue to default to virtual-server scope.
- Use `nsv_array eval` to serialize multi-step updates among callers
  that use the same array's coordination lock. This can protect a
  read-modify-write sequence such as claiming responsibility for an
  operation.
  [Shared arrays and coordination locks](https://naviserver.sourceforge.io/5.2/naviserver/files/nsv.html#1)
- Cache statistics distinguish collisions and waits, helping operators
  see when several requests compete for the same computation.
  `memoizetimeout` lets them cap how long a caller waits for a pending
  memoized result.
  [Cache statistics](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_cache.html#12)

### Request and response utilities

- `ns_returnredirect` warns when a redirect URL is improperly encoded.
  Applications can opt into repair mode to send the corrected URL, or
  use silent mode to retain their existing handling of diagnostics.
  [Redirect validation modes](https://naviserver.sourceforge.io/5.2/naviserver/files/returnstatus-cmds.html#3)
- `ns_parsehtml -status` returns the parsed elements and the byte
  positions of malformed markup. Applications that inspect submitted
  HTML can locate the problematic text and decide how to report it.
  [HTML parser status](https://naviserver.sourceforge.io/5.2/naviserver/files/textutil-cmds.html#1)
- `ns_ip anonymize` applies configurable IPv4 and IPv6 masks. Tcl code
  can use the same masking approach as the access logger to redact IP
  addresses before exporting data, including logs or diagnostics shared
  with an AI tool.
  [IP address anonymization](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_ip.html#1)
- When the form decoder recognizes an injection probe,
  `logfail2banprobes` emits one notice per request with the client IP.
  Applications can emit the same marker for other requests they
  classify as malicious. Fail2Ban can watch for these notices and
  dynamically block the source IPs at the firewall.
  [Protecting NaviServer with Fail2Ban](https://naviserver.sourceforge.io/5.2/manual/files/admin-fail2ban.html#section2)

### Access-log analysis and import

- Use `ns_accesslog scan` to read a fixed snapshot of a log in bounded
  batches while the server continues appending entries. The scanner
  preserves the original field text and can handle different logging
  layouts through format options or auto-detection.
- Save a validated checkpoint between scans to resume work at the
  previous record boundary. This supports periodic imports without
  rereading the whole log or treating a partial final line as a record.
- Inspect sampled records as JSON triples or pass a batch to
  `ns_db batchinsert`. An importer can save its checkpoint in the same
  transaction as the inserted records.
  [Access-log scanning and checkpoints](https://naviserver.sourceforge.io/5.2/nslog/files/ns_accesslog.html#8)

### Connection-pool and scheduler diagnostics

- `ns_server active -logidentifier -timings` links an active request
  to its log entries and reports time spent queued, in filters, and
  in the handler. This helps distinguish pool pressure from slow
  authorization or application code.
  [Active-request diagnostics](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_server.html#16)
- Enable `poolfulldiagnostics` on a pool to investigate what delayed
  request completion when the queue filled. Rate-limited reports
  separate work in trace filters, server traces, and cleanup, with
  request log identifiers for correlation.
  [Queue tuning and pool-full diagnostics](https://naviserver.sourceforge.io/5.2/manual/files/admin-tuning.html#subsection3)
- `ns_info scheduler` separates dispatch lateness, worker wait, and
  callback runtime. Operators can use these timings and the retained
  and temporary worker counts to decide whether to tune the worker
  pool or investigate a slow job.
  [Scheduler diagnostics](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_info.html#25)

### Runtime diagnostics and history

- With NSF/NX loaded, `ns_stats describe` and `ns_stats snapshot`
  let an administrator inspect the server layout and see current
  request queues, worker counts, and process resource use. This
  information is available from Tcl for administration tools. For example,
  the `nsstats` **Utilization** page uses it to show request backlogs,
  connection-pool utilization, and CPU use over time.
- Enable periodic sampling to compare request rates, queue depths,
  response timing averages, and CPU use over a recent window. The
  sampler records the maximum waiting queue depth between samples, so
  a short burst can be visible even when the queue has since drained.
- Keep recent samples in bounded memory, or configure optional SQLite
  history to look back further and retain observations across restarts.
  Sampling and persistent history are off by default.
- On Linux, inspect CPU ceilings imposed by cgroups and compare storage
  stall observations with request queues. These measurements help
  distinguish process limits and storage pressure from a shortage of
  connection threads.
  [Runtime statistics, sampling, and history configuration](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_stats.html#section2)

Modules
-------

### Bundled modules

These are the major module changes since NaviServer 5.1.3.

- **nscgi** can create a missing directory for an explicit CGI mapping
  at startup when its parent directory already exists. If creation
  fails, the server logs the error and skips that mapping.
  [CGI configuration](https://naviserver.sourceforge.io/5.2/nscgi/files/nscgi.html)
- **nscp** can listen on several addresses on the same port, including
  IPv4 and IPv6 loopback. The interactive console negotiates Telnet
  echo, supports line editing, and displays a separate result for
  each pasted command. Use a Telnet-capable client for the interactive
  console.
  [Control port guide](https://naviserver.sourceforge.io/5.2/nscp/files/nscp.html)
- **nsdb** gives applications a common API for SQL bind variables,
  scoped database handles, and bulk insertion. Drivers can expose the
  types they support for bind variables, batch operations, and per-handle
  statistics.
  [Database access and bulk imports](#database-access-and-bulk-imports) ·
  [Database commands](https://naviserver.sourceforge.io/5.2/nsdb/files/ns_db.html)
- **nslog** can write slow requests to a dedicated access log. Its
  access-log scanner can resume from a checkpoint and feed batches
  into database imports while the server continues logging.
  [Access-log configuration and commands](https://naviserver.sourceforge.io/5.2/nslog/files/ns_accesslog.html)
- **quic** reports an explicit HTTP/3 protocol error for malformed
  requests so clients do not wait indefinitely for a response. It also
  handles stream registration failures and missing control streams
  during shutdown.
  [HTTP/3 driver configuration](https://naviserver.sourceforge.io/5.2/quic/files/quic.html)
- **revproxy** reports its version and build tag from the running
  NaviServer core in the module inventory.
  [Reverse proxy module](https://naviserver.sourceforge.io/5.2/revproxy/files/revproxy.html)

### Separately distributed modules

The companion modules archive contains the module releases to use with
5.2.0. The highlights below cover changes since 5.1.0, including two new
modules first included in the 5.1.3 companion archive.

- **nsdbbdb 0.6 and nsdblmdb 0.6** support scalar bind variables. Berkeley DB
  now honors explicit transactions, and the LMDB build uses read-only
  transactions for reads with optional transaction reuse per handle.
  [Berkeley DB and LMDB driver](https://github.com/naviserver-project/nsdbbdb#readme)
- **nsdbmysql 0.9** releases pending MySQL results before running another
  statement, preventing result sets from accumulating on reused handles.
  [MySQL driver](https://github.com/naviserver-project/nsdbmysql#readme)
- **nsdbpg 2.11** supports the common `ns_db` options for bind variables,
  including binary parameters and one-dimensional PostgreSQL arrays. PostgreSQL
  notices go to the server log, and the driver reports client and server
  versions.
  [PostgreSQL driver](https://github.com/naviserver-project/nsdbpg#readme)
- **nsdbsqlite 1.1** supports SQL bind variables and native batch insertion.
  Administrators can configure read-only pools and inspect per-handle
  connection and statement statistics, including WAL information where
  available.
  [SQLite driver](https://github.com/naviserver-project/nsdbsqlite#readme)
- **nsdns 0.10.0** extends IPv6 and multi-string TXT support. Applications can
  request DNS response codes and sections, join TXT strings within a
  record, and set a total query deadline. Truncated UDP replies can be
  retried over TCP.
  [DNS module](https://github.com/naviserver-project/nsdns#readme)
- **nsgperftools 0.1** is a new Linux module for diagnosing memory growth.
  Its `ns_heapprofile` command starts and inspects heap profiles or
  collects sampled allocations in a running server using gperftools
  tcmalloc.
  [Heap profiling and sampling](https://github.com/naviserver-project/nsgperftools#readme)
- **nsmarkdown 0.1** is a new preview module for rendering CommonMark or
  GitHub Flavored Markdown extensions on the server. Tcl scripts can
  render text and collect code-block metadata, and ADP pages can include
  Markdown files.
  [Markdown rendering](https://github.com/naviserver-project/nsmarkdown#readme)
- **nssmtpd 2.8**
  - Build incoming-mail rules from recipient validation, greylisting
    that survives orderly restarts, SPF checks, and a standard DATA
    policy with link-domain and local-domain impersonation checks.
    Reverse DNS lookups for incoming mail are opt-in.
  - Enable TLS-gated SMTP AUTH PLAIN for client submission. Review
    delivery and policy decisions in the SMTP Events and SMTP Sent
    pages in `nsstats`. With a persistent quarantine configured,
    administrators can inspect held mail, download the original message,
    and release it for pending recipients.
    [Incoming mail policy](https://github.com/naviserver-project/nssmtpd/blob/main/docs/mail-policy.md) ·
    [Monitoring and delivery](https://github.com/naviserver-project/nssmtpd/blob/main/docs/monitoring.md)
- **nsstats 1.16**
  - The Utilization page shows request rates, queue depths, pool-overrun
    rejections, and phase timings. It uses the new core `ns_stats`
    command to display sampled request and CPU history and help investigate
    storage stalls on Linux. With SQLite history enabled on persistent
    storage, those samples remain available after NaviServer restarts
    and host reboots.
    [Statistics sampling and history](https://naviserver.sourceforge.io/5.2/naviserver/files/ns_stats.html#section2)
  - Process and Tcl Libraries show loaded module versions, effective
    Tcl files, and package provenance. Administrators can reload eligible
    Tcl files for the current virtual server, correlate active requests
    with log entries, and resume bounded log searches.
    [Utilization and history](https://github.com/naviserver-project/nsstats#utilization-sampling-and-history) ·
    [Tcl Libraries](https://github.com/naviserver-project/nsstats#tcl-libraries)
  - The plugin registry lets modules add their own administration pages
    to the `nsstats` menu with the usual access controls. For example,
    `nssmtpd` provides the SMTP Events and SMTP Sent pages, including
    quarantine inspection and release.
    [Module-provided admin pages](https://github.com/naviserver-project/nsstats#module-provided-admin-pages)

Performance and Scalability
---------------------------

- Fewer mutex acquisitions on the request path reduce contention as
  concurrency rises. In the HTTP/3 handoff test, the waiting-queue mutex
  was acquired roughly twice per request, down from three times.

Tcl API Changes
---------------

The following changes are relative to the 5.1 branch. The list compares
the command inventories and includes related changes documented in the
individual command manuals.

- **Modules and packages**
  - Added `ns_server modules`.
  - Added `ns_package_provenance get`.
  - Added `ns_module files`.
  - Added `ns_module reload`.
  - Added `ns_module require`.
  - Added `ns_module clear`.
  - Added `ns_module name`.
  - Added `ns_module private`, also available as `ns_module library`.
  - Added `ns_module shared`.
  - Added `ns_module tag`.
  - Added `ns_module version`.
- **Database**
  - Added `ns_db batchinfo`.
  - Added `ns_db batchinsert`.
  - Added `ns_db bindinfo`.
  - Added `ns_db withhandle`.
  - `ns_db 0or1row` accepts options for SQL bind variables.
  - `ns_db 1row` accepts options for SQL bind variables.
  - `ns_db dml` accepts options for SQL bind variables.
  - `ns_db exec` accepts options for SQL bind variables.
  - `ns_db select` accepts options for SQL bind variables.
  - The options for SQL bind variables are `-bindvars`, `-bindset`, `-binddict`, `-bindtypes`, and `-emptynull`.
  - `ns_db stats` accepts a handle and optional `-database` for per-handle statistics, alongside its no-argument pool form.
- **Network and HTTP**
  - `ns_addrbyhost` adds `-timeout`.
  - `ns_hostbyaddr` adds `-timeout`.
  - `ns_connchan connect` adds `-localhost` and `-localport`.
  - `ns_connchan detach` adds `-autoheaders`.
  - `ns_returnredirect` adds `-mode warn|repair|silent`.
  - `ns_parsehtml` adds `-status`.
  - Added `ns_ip anonymize` with `-ipv4mask` and `-ipv6mask`.
- **Request registration and inspection**
  - The `ns_register` family accepts `-server`.
  - `ns_server mapped` adds `-context`.
  - `ns_server active` adds `-logidentifier` and `-timings`.
  - `ns_server waiting` adds `-resetpeak`.
- **Shared state**
  - Added `nsv_array create -scope server|process`.
  - Added `nsv_array scope`.
  - Added `nsv_array eval`.
- **Logs and scheduler statistics**
  - Added `ns_accesslog scan open`.
  - Added `ns_accesslog scan next`.
  - Added `ns_accesslog scan info`.
  - Added `ns_accesslog scan triples`.
  - Added `ns_accesslog scan close`.
  - Added `ns_info scheduler`.
- **Runtime statistics with NSF/NX loaded**
  - Added `ns_stats describe`.
  - Added `ns_stats snapshot`.
  - Added `ns_stats sample`.
  - Added `ns_stats sampling start`.
  - Added `ns_stats sampling status`.
  - Added `ns_stats sampling stop`.
  - Added `ns_stats sampling history`.
  - Added `ns_stats history configure`.
  - Added `ns_stats history status`.
  - Added `ns_stats history disable`.
  - Added `ns_stats history query`.
  - Added `ns_stats history storage`.
  - Added `ns_stats history allocator`.
  - Added `ns_stats storage stalls`.

Upgrade and Configuration Notes
-------------------------------

- Asynchronous log writing is enabled by default. Optional write batching
  provides a byte limit and a flush interval, with pending writes drained
  before rotation or shutdown.

- The scheduler retains two reusable workers by default and starts one-shot
  workers when those are busy. Set `schedthreads` to `-1` to restore
  unlimited worker retention or to `0` for one-shot workers only.

- The shipped NaviServer and OpenACS configurations disable the catch-all
  outbound HTTPS certificate validation exception. When upgrading from
  4.99 or an earlier 5.x release, check the deployed HTTPS client settings.
  Configurations with `validationException {accept *}`, including the
  shipped 5.1 samples, accepted arbitrary certificate validation errors.
  Review logged failures and use scoped exceptions where required.

- Per-connection gzip state is released after requests by default to reduce
  memory retention. The `compressstatepolicy` setting can retain it, and
  existing configurations using `compresspreinit` retain their behavior.

### Tcl compatibility

- DNS lookup failures from `ns_addrbyhost` and `ns_hostbyaddr` now
  include structured `NS_DNS` error codes. Use the Tcl error code in
  scripts that classify resolver failures by matching message text.
- `ns_mkdtemp` now raises a Tcl error if directory creation fails.
  Update callers that expect an empty result on failure to catch the
  error at the call site.
- Worker interpreters restore the versions of packages provided during
  initialization. Check that `package require` calls in worker scripts
  are compatible with the restored version, particularly on Tcl 9.
- `ns_returnredirect` now logs a warning by default when a redirect URL
  is improperly encoded. Use `-mode silent` where the application
  already handles redirect validation.

### C compatibility

- Rebuild third-party C modules against the 5.2 headers and the Tcl
  major version used by the target server.
- Static modules that call `Ns_RegisterModule` require a build with
  deprecated APIs enabled. The function is now marked deprecated.
- `NsAsyncWriterQueueDisable()` now returns `Ns_ReturnCode`. Update
  function-pointer declarations and check for `NS_OK` before rotating,
  closing, or reusing a descriptor used by the asynchronous writer.
  Pair each successful temporary pause with
  `NsAsyncWriterQueueEnable()`.

Additional Bug Fixes
--------------------

- **Connection pools.** Correct an out-of-bounds write during pool
  initialization and guard against concurrent dequeues that leave the
  waiting queue empty. Active-request introspection reads metadata only
  while a connection is running. Fix the argument storage for
  `ns_server waiting -resetpeak`.

- **HTTP handling.** Recognize the HTTPS default port when constructing
  outbound Host headers and use the request-target authority for outbound
  forward-proxy requests. Reject an HTTP/2 connection preface on HTTP/1
  listeners. Restore query parsing for JSON requests with an empty body.

- **Tcl interpreter blueprints.** Preserve provided package versions when
  restoring worker interpreters. Tcl 9 needs these registrations to
  satisfy compatible `package require` calls using packages whose
  definitions have already been restored, without running their
  initialization scripts again.

- **Database and mail handling.** Correct database handle initialization
  and clean up failed scoped handle acquisition. Trim whitespace from
  individual recipient addresses in `ns_sendmail`.

- **Logging and portability.** Consolidate duplicate diagnostics for
  rejected requests, bound script excerpts in slow-job logs, and correct
  integer formatting for file offsets, byte counts, cache statistics,
  and thread flags.

Build and Tests
---------------

- Release testing covered Ubuntu 22.04, Ubuntu 20.04.6 with
  OpenSSL 1.1.1, openSUSE Tumbleweed, macOS, OpenBSD 7.9, and
  FreeBSD 14.4. The Tcl versions tested were 8.5, 8.6.19, 8.7a5, 9.0.5,
  and 9.1.0.

- The full regression suite passed on native Linux ARM64 with Tcl 9.0.5
  under AddressSanitizer (ASan) and UndefinedBehaviorSanitizer (UBSan).
  ThreadSanitizer (TSan) runs also found unsynchronized reads and writes
  in shared state, including queues and counters. Most fixes use atomic
  operations to keep mutex acquisitions low.

- The core Tcl regression suite has 4,278 cases in 5.2.0, compared
  with 3,691 in 5.1.2 (+597 cases). These totals include skipped cases
  and were measured in the same Linux ARM64 environment with Tcl
  9.0.5.

- Build and documentation updates include LibreSSL 4.1 support, 5.2
  documentation assets, and optional native C checks for atomics and
  thread primitives.

Contributors and Bug Reporters
------------------------------

- John Buckman
- Dave Hwang
- Gustaf Neumann
- Oleg Oleinik
- Héctor Romojaro
- Serhii Shunko
- whisperzer0
- Wolfgang Winkler

**********************************************************************
# NaviServer 5.1.3, released 2026-12-28
**********************************************************************

 Changes relative to NaviServer 5.1.2:\
 77 files changed, 5308 insertions(+), 978 deletions(-)

Security Fixes:
---------------

 - HTTP forward proxy: Require an explicit allowhttpproxy policy when
   enablehttpproxy is enabled. Each rule pairs a direct client IP
   address or CIDR network with an allowed HTTP or HTTPS origin.
   GET and POST forwarding returns HTTP 403 for unauthorized requests
   or when the policy is missing, empty, or invalid. CONNECT retains
   its existing behavior. (commit da4d4c13d)

 - TLS listeners: Limit server-side TLS handshakes to 60 seconds so
   clients that do not complete a handshake cannot hold a connection
   thread indefinitely. Clean up failed and timed-out handshakes.
   (commit 9b6970a12)


Bug Fixes:
----------

 - Connection pools: Synchronize request handoff with worker idle
   transitions so queued requests are not left waiting while a worker
   becomes idle. (commit 36505325a)

 - Shutdown: Avoid a lock inversion when waking idle connection
   threads whose idle callbacks access the connection pool. This
   prevents a shutdown deadlock. (commit ca4470c0d)

 - ns_http: Skip TLS shutdown when cancelling an HTTPS request and
   close the connection directly. Release reused connections once and
   keep cancelled connections out of the keep-alive pool.
   (commit 0b2fcfe58)

 - Logging: Prevent recursive Tcl log callbacks from exhausting the
   stack, including during interpreter initialization on Tcl 8.5.
   (commit 427260272)

 - Log filters: Coordinate concurrent removal with active callbacks,
   defer reclamation until filters are no longer in use, and run
   cleanup callbacks outside the registry mutex. Support removal from
   callbacks without deadlocking. (commit 4a355ec12)

 - Interpreter updates: Reserve update slots under the update mutex
   so concurrent workers respect the configured update limit.
   (commit 9172614f2)

 - Virtual hosts: Preserve brackets around IPv6 addresses when
   registering default-port Host aliases. (commit 3b7e23628)

 - Query parsing: Preserve decoding failures in parameter names and
   values even when later fields decode successfully. This allows
   fallback decoding or error reporting instead of silently accepting
   a partially decoded query. Guard the ADP debugger against a failed
   query parse. (commit d49e4f855)

 - Tcl 9 interpreter blueprints: Record shared-library filenames so
   extensions can be reloaded after the last interpreter using them
   is deleted. Preserve load options and static-package handling, and
   load extensions into the interpreter being initialized rather than
   the original target interpreter. This prevents a failed load from
   interrupting blueprint replay and leaving worker interpreters
   without their procedures. (commit ab2d7348c; issue #53)
   Many thanks to John Buckman for the report.

 - C API: Remove the incorrect pure attribute from the declaration
   of Ns_LogSeveritySetEnabled, which changes logging state.
   (commit fd2404db8)

 - HTTP keep-alive and pipelining: Check for buffered requests in the
   driver after it regains socket ownership. This prevents a worker
   from reading recycled request state and lets pipelined requests
   continue promptly after a writer response. (commit 899d86a9a)

 - Connection pools: Coordinate request admission, worker creation and
   retirement, and shutdown. Drain admitted requests, avoid lost
   wakeups, and retry queued driver and spooler requests when capacity
   becomes available. (commits 3aca0ec17, 6a334ba84, df73b0d53)

 - Driver, writer, and spooler: Synchronize writer submission and
   shutdown, fix socket admission counts, and make request and queue
   counters safe to read and update concurrently.
   (commits ff546ea75, 19334b234, 872ef9251, 6ee6f18c9, 84c6c8151)

 - Asynchronous logging: Reclaim the writer thread's resources when
   it exits, fix detached-thread startup on Windows, and synchronize
   queued and active write statistics with shutdown.
   (commits 2cfe4bc28, 2cd5458b2)

 - Access logs: Find the access-log trace even when other native
   traces run first. This restores missing entries on the fallback
   logging path. (commits 28c108b01, 2d649bbe4)

 - TLS logging: Report socket read failures once. The TLS diagnostic
   retains peer and SNI context. (commit 4ee1dc306)

 - ns_http: Synchronize client request flags so waiting for a queued
   request preserves its decompression settings and honors -raw.
   Protect the procedure registry during concurrent registration
   and lookup. (commits b4b3fc4b8, d460958f8)

 - Thread-safe diagnostics: Fix races in log severity state and
   counts, live Tcl set counts, NSV lookup counts, read/write lock
   counters, and Tcl thread naming.
   (commits 97e6cabf5, 05302f766, a2cffcb7b, aa10457ed, 94e9072cb)

 - Mutex statistics: Synchronize tracing, acquisition and contention
   counts, and timing samples. Exclude condition waits from mutex hold
   time and report deferred hold diagnostics after unlocking.
   (commits 28631c7f3, fcc60d85f, 3531bff68)

 - ns_ip: Correct IPv6 address validation with "ns_ip valid -type ipv6".
   This also allows IPv6 entries in forward-proxy policies to be
   validated correctly. (commit 907e0cafd)


HTTP/3 and QUIC:
----------------

 - Honor the driver stop flag so idle HTTP/3 drivers can shut down
   promptly. Send GOAWAY, reject new requests, and bound draining of
   dispatched responses and queued writes by the shutdown deadline.
   Preserve resources still referenced by unfinished deliveries.
   (commit e36a73c66; issue #52)

 - Reserve part of the shutdown budget for connection close and poll
   in short slices so an idle wait cannot consume the close budget.
   (commit 2c45e4230)

 - Skip stream flushing when rejecting an incomplete upload if the
   connection has not dispatched a request or queued a response.
   This avoids waiting for a paused client during shutdown.
   (commit 12be0971a)

 - Reschedule HTTP/3 writes when response data remains queued so
   large downloads do not stall, including when writer threads are
   disabled. (commit f9e268653; issue #54)

 - Report H3_MESSAGE_ERROR for malformed HTTP/3 requests. Older
   nghttp3 versions reset the affected stream via a callback. When
   newer versions return a fatal parser error, close the connection
   with the HTTP/3 error code. (commit ff89ba4a9)


Sample Configuration:
---------------------

 - The NaviServer and OpenACS samples document why the outbound HTTPS
   validation exception stays enabled during upgrades from 4.99.
   This lets ns_http data collection continue while administrators
   review logged validation errors and replace the catch-all with
   scoped exceptions or remove it. (commits d125edf2a, 0e49b9b15)


Build and Tests:
----------------

 - The full regression suite passed on native Linux ARM64 with Tcl
   9.0.5 under AddressSanitizer (ASan) and UndefinedBehaviorSanitizer
   (UBSan).

 - Add regression coverage for concurrent request handoff, shutdown
   with idle callbacks, recursive logging and log-filter removal,
   IPv6 Host aliases, and malformed query data.

 - Adapt HTTPS cancellation coverage to the 5.1 client API and wait
   for server handlers to finish during test cleanup so later
   active-connection tests are not affected.
   (commits ca208bdb5, e5f75f55e)

 - Test shared-library replay after unloading, including load options.
   Match fixture copies by filename so libraries with the same package
   prefix do not interfere with each other. (commit cfdc9fd1e)

 - Match numeric connection-channel handles instead of assuming fixed
   IDs. Earlier tests may allocate and close channels before the
   ns_connchan detach tests run. (commit 8f236d9e4)

 - Move atomic helpers into libnsthread and add native regression
   checks for native and mutex-backed atomics, read/write lock
   counters, and mutex timing and diagnostics. (commit bb9779345)

 - Test forward-proxy policy validation, access-log fallback with
   multiple native traces, and HTTP pipelining after a writer response.


**********************************************************************
# NaviServer 5.0.8, released 2026-12-28
**********************************************************************

 Changes relative to NaviServer 5.0.7:\
 47 files changed, 1779 insertions(+), 275 deletions(-)

Security Fixes:
---------------

 - HTTP forward proxy: Require an explicit allowhttpproxy policy when
   enablehttpproxy is enabled. Each rule pairs a direct client IP
   address or CIDR network with an allowed HTTP or HTTPS origin.
   GET and POST forwarding returns HTTP 403 for unauthorized requests
   or when the policy is missing, empty, or invalid. CONNECT retains
   its existing behavior. (commit bc71aa756)

 - TLS listeners: Limit server-side TLS handshakes to 60 seconds so
   clients that do not complete a handshake cannot hold a connection
   thread indefinitely. Clean up failed and timed-out handshakes.
   (commit a06096bb8)


Bug Fixes:
----------

 - Connection pools: Synchronize request handoff with worker idle
   transitions so queued requests are not left waiting while a worker
   becomes idle. (commit 583506c31)

 - Shutdown: Avoid a lock inversion when waking idle connection
   threads whose idle callbacks access the connection pool. This
   prevents a shutdown deadlock. (commit 66318f668)

 - ns_http: Skip TLS shutdown when cancelling an HTTPS request and
   close the connection directly. Release reused connections once and
   keep cancelled connections out of the keep-alive pool.
   (commit 4d6163eb6)

 - Logging: Prevent recursive Tcl log callbacks from exhausting the
   stack, including during interpreter initialization on Tcl 8.5.
   (commit 5dbec06f6)

 - Log filters: Coordinate concurrent removal with active callbacks,
   defer reclamation until filters are no longer in use, and run
   cleanup callbacks outside the registry mutex. Support removal from
   callbacks without deadlocking. (commit 81fea6fee)

 - Interpreter updates: Reserve update slots under the update mutex
   so concurrent workers respect the configured update limit.
   (commit a10134acb)

 - Virtual hosts: Preserve brackets around IPv6 addresses when
   registering default-port Host aliases. (commit 115631b2f)

 - Query parsing: Preserve decoding failures in parameter names and
   values even when later fields decode successfully. This allows
   fallback decoding or error reporting instead of silently accepting
   a partially decoded query. Guard the ADP debugger against a failed
   query parse. (commit 6b97ebe0a)

 - Tcl 9 interpreter blueprints: Record shared-library filenames so
   extensions can be reloaded after the last interpreter using them
   is deleted. Preserve load options and static-package handling, and
   load extensions into the interpreter being initialized rather than
   the original target interpreter. This prevents a failed load from
   interrupting blueprint replay and leaving worker interpreters
   without their procedures. (commit 8fd84b112; issue #53)
   Many thanks to John Buckman for the report.

 - C API: Remove the incorrect pure attribute from the declaration
   of Ns_LogSeveritySetEnabled, which changes logging state.
   (commit b92a6a0b4)

 - String parsing: Correct pointer qualifiers for mutable buffers
   and read-only search results. Parse header keys, time prefixes,
   and CGI mapping prefixes from copies instead of modifying const
   inputs. This resolves qualifier-discard warnings with newer
   string-search declarations. (commit 8189606d1)

 - HTTP keep-alive and pipelining: Check for buffered requests in the
   driver after it regains socket ownership. This prevents a worker
   from reading recycled request state and lets pipelined requests
   continue promptly after a writer response. (commit f0db3d651)

 - Access logs: Find the access-log trace even when other native
   traces run first. This restores missing entries on the fallback
   logging path. (commits 2d119468c, dd44a95aa)

 - TLS logging: Report socket read failures once rather than logging
   the same error in both the TLS receive path and the driver.
   (commit a64d29f6a)

 - ns_ip: Correct IPv6 address validation with "ns_ip valid -type ipv6".
   This also allows IPv6 entries in forward-proxy policies to be
   validated correctly. (commit 7e2bc9eae)


Build and Tests:
----------------

 - The full regression suite passed on native Linux ARM64 with Tcl
   9.0.5 under AddressSanitizer (ASan) and UndefinedBehaviorSanitizer
   (UBSan).

 - Add regression coverage for concurrent request handoff, shutdown
   with idle callbacks, recursive logging and log-filter removal,
   IPv6 Host aliases, and malformed query data.

 - Adapt HTTPS cancellation coverage to the 5.0 client API and wait
   for server handlers to finish during test cleanup so later
   active-connection tests are not affected.
   (commits 34a295583, b4444f7ba)

 - Test shared-library replay after unloading, including load options.
   Match fixture copies by filename so libraries with the same package
   prefix do not interfere with each other. (commit 5963f4e7e)

 - Match numeric connection-channel handles instead of assuming fixed
   IDs. Earlier tests may allocate and close channels before the
   ns_connchan detach tests run. (commit 32add1556)

 - Test forward-proxy policy validation, access-log fallback with
   multiple native traces, and HTTP pipelining after a writer response.


**********************************************************************
# NaviServer 4.99.36, released 2026-12-23
**********************************************************************

 Changes relative to NaviServer 4.99.35:\
 36 files changed, 1315 insertions(+), 244 deletions(-)

Security Fixes:
---------------

 - TLS listeners: Limit server-side TLS handshakes to 60 seconds so
   clients that do not complete a handshake cannot hold a connection
   thread indefinitely. Clean up failed and timed-out handshakes.
   (commit 866cdf933)


Bug Fixes:
----------

 - Connection pools: Synchronize request handoff with worker idle
   transitions so queued requests are not left waiting while a worker
   becomes idle. (commit dda4970ef)

 - Shutdown: Avoid a lock inversion when waking idle connection
   threads whose idle callbacks access the connection pool. This
   prevents a shutdown deadlock. (commit fce369576)

 - ns_http: Skip TLS shutdown when cancelling an HTTPS request and
   close the connection directly. This avoids waiting for the peer
   during cancellation. Adapt the fix to the 4.99 HTTP client, which
   has no persistent connection pool. (commit b6d380f33)

 - Logging: Prevent recursive Tcl log callbacks from exhausting the
   stack, including during interpreter initialization on Tcl 8.5.
   (commit d1223ead1)

 - Log filters: Coordinate concurrent removal with active callbacks,
   defer reclamation until filters are no longer in use, and run
   cleanup callbacks outside the registry mutex. Support removal from
   callbacks without deadlocking. (commit 206406092)

 - Interpreter updates: Reserve update slots under the update mutex
   so concurrent workers respect the configured update limit.
   (commit 2a337f207)

 - Virtual hosts: Preserve brackets around IPv6 addresses when
   registering default-port Host aliases. (commit 822244a88)

 - Query parsing: Preserve decoding failures in parameter names and
   values even when later fields decode successfully. This allows
   fallback decoding or error reporting instead of silently accepting
   a partially decoded query. Guard the ADP debugger against a failed
   query parse. (commit 55487b3ea)

 - ns_fseekchars: Find matches across read boundaries and return
   consistent byte offsets despite Tcl channel buffering, encoding,
   newline translation, and EOF characters. Preserve channel options
   and use the Tcl channel interface for raw reads.
   (commit 5e378a4ec)

 - C API: Remove the incorrect pure attribute from the declaration
   of Ns_LogSeveritySetEnabled, which changes logging state.
   (commit dc08deefb)

 - String parsing: Correct pointer qualifiers for mutable buffers
   and read-only search results. Parse header keys and time prefixes
   from copies instead of modifying const inputs. This resolves
   qualifier-discard warnings with newer string-search declarations.
   (commit 68bcb78f1)


Build and Tests:
----------------

 - Add regression coverage for concurrent request handoff, shutdown
   with idle callbacks, recursive logging and log-filter removal,
   IPv6 Host aliases, malformed query data, and ns_fseekchars.

 - Adapt the HTTPS cancellation regression to the 4.99 client API
   and wait for its server handler to finish during test cleanup so
   later active-connection tests are not affected.
   (commits 5aca8d8ce, ecf7492ff)


**********************************************************************
# NaviServer 5.1.2, released 2026-11-16
**********************************************************************

 Changes relative to NaviServer 5.1.1:\
 58 files changed, 3950 insertions(+), 871 deletions(-)

Security Fixes:
---------------

 - Outbound TLS: When certificate verification is enabled, ns_http
   and ns_connchan now check that the certificate matches the
   expected DNS name or IP address as well as validating its chain.
   ns_http also keeps connections with different TLS identities or
   verification settings separate when reusing connections. The fix
   covers direct connections, HTTPS proxy tunnels, and Unix-domain
   transports. (commits 05dfcf98c, 8e8376e3d)
   Many thanks to Dave Hwang for reporting the issue and testing
   the fix.

   See security advisory GHSA-wjxw-c57g-rmpq.
   https://github.com/naviserver-project/naviserver/security/advisories/GHSA-wjxw-c57g-rmpq

 - Unsupported proxy requests receive a plain HTTP 404 and the
   connection is closed. This keeps proxy requests out of application
   error handlers that expect normal authorization processing.

 - Escape ASCII control characters in access logs to preserve log
   record boundaries.

 - ns_writer validates file ranges on the opened descriptor, so
   submitfile and submitfiles check the same file they send.
   (commit 80a2455eb)

 - Unix-domain sockets with an explicit mode are staged privately.
   NaviServer sets the permissions before publishing the socket and
   checks ownership and permissions on the directory path.
   (commit 99ac846f3)


Bug Fixes:
----------

 - Coordinate listener callback cancellation and socket closure so
   the port can be reused immediately. Keep the listener active when
   an individual accepted connection is rejected.

 - Synchronize asynchronous log writes with shutdown and publish the
   writer only after initialization. Late writes use the synchronous
   fallback after the queue stops.

 - Make command-mode shutdown orderly while preserving script exit
   status and restart requests.

 - Track Tcl channel closure in ns_chan, reject duplicate pooled
   names, and clean up failed transfers. Many thanks to Serhii
   Shunko (ccsimplyspolit) for the report.

 - Handle multiline nscp commands across socket reads, including
   split CRLF sequences, and handle IPv6 peer addresses correctly.

 - Run database-pool maintenance on scheduler workers. Stop cache
   processing when a wait for another computation fails, avoiding
   orphaned entries.

 - Return HTTP 502 when the reverse proxy cannot queue an upstream
   request. Stop retrying when DNS returns only one address and the
   connection attempt fails. Many thanks to Dave Hwang for
   reporting the reverse proxy issue.

 - Make ns_fseekchars use raw channel I/O and byte offsets. Validate
   ns_mkdtemp templates and report directory creation failures.
   Many thanks to Serhii Shunko (ccsimplyspolit) for reporting
   the ns_mkdtemp issue.

 - Run janitor callbacks on scheduler workers and preserve thread
   names for writer and spooler queues.


HTTP/3 and QUIC:
----------------

 - Correct HTTP/3 streaming response framing. (commit 1a1107af7)

 - Combine repeated HTTP/3 Cookie headers correctly.
   (commit d02c57a1c)
   Many thanks to John Buckman for reporting the Cookie handling issue.

 - Report HTTP/3.0 in request metadata, access logs, and CGI
   SERVER_PROTOCOL. (commit b71609d03)
   Many thanks to John Buckman for reporting the logging issue.

 - Bound HTTP/3 response send queues even when writer threads are
   disabled. Blocking senders wait for queue space, limiting memory
   growth while a receiver reads slowly. (commit 2cbffe6f5)
   Many thanks to John Buckman for reporting the temporary memory growth.

 - Yield the HTTP/3 write loop when the transport cannot accept more
   data, avoiding a busy loop. (commit 98e407114)

 - Make the UDP send buffer configurable. Improve stream setup
   diagnostics and reduce log noise from routine reset and cleanup
   events.


Documentation:
--------------

 - Clarify the return value of ns_conn urlencoding. Many thanks
   to Oleg (ooa64) for reporting the documentation mismatch.


nsstats (separate module):
--------------------------

 - The updated nsstats 1.15 module searches multiple log files and
   labels matches by source file. This release fixes ns_fseekchars
   to use byte offsets, which nsstats uses to locate log matches.
   All visible menu entries, including Utilization, and the 47
   log-search tests passed. Retained storage stalls and Tcl package
   provenance require newer core support.


Build and Tests:
----------------

 - Build the documentation with the configured Tcl interpreter and
   version-specific assets.

 - Make the ADP timeout tests use a delayed loopback endpoint. Update
   file and nscp tests for Tcl 9 and adapt TLS tests to the available
   Tcl and OpenSSL versions.


**********************************************************************
# NaviServer 5.0.7, released 2026-11-16
**********************************************************************

 Changes relative to NaviServer 5.0.6:\
 50 files changed, 3316 insertions(+), 651 deletions(-)

Security Fixes:
---------------

 - Outbound TLS: When certificate verification is enabled, ns_http
   and ns_connchan now check that the certificate matches the
   expected DNS name or IP address as well as validating its chain.
   ns_http also keeps connections with different TLS identities or
   verification settings separate when reusing connections. The fix
   covers direct connections, HTTPS proxy tunnels, and Unix-domain
   transports. (commits 38771ea0a, 75a3b1d37)
   Many thanks to Dave Hwang for reporting the issue and testing
   the fix.

   See security advisory GHSA-wjxw-c57g-rmpq.
   https://github.com/naviserver-project/naviserver/security/advisories/GHSA-wjxw-c57g-rmpq

 - Unsupported proxy requests receive a plain HTTP 404 and the
   connection is closed. This keeps proxy requests out of application
   error handlers that expect normal authorization processing.

 - Escape ASCII control characters in access logs to preserve log
   record boundaries.

 - ns_writer validates file ranges on the opened descriptor, so
   submitfile and submitfiles check the same file they send.
   (commit 1e457faeb)

 - Unix-domain sockets with an explicit mode are staged privately.
   NaviServer sets the permissions before publishing the socket and
   checks ownership and permissions on the directory path.
   (commit 904a9462b)


Bug Fixes:
----------

 - Coordinate listener callback cancellation and socket closure so
   the port can be reused immediately. Keep the listener active when
   an individual accepted connection is rejected.

 - Synchronize asynchronous log writes with shutdown and publish the
   writer only after initialization. Late writes use the synchronous
   fallback after the queue stops.

 - Make command-mode shutdown orderly while preserving script exit
   status and restart requests.

 - Track Tcl channel closure in ns_chan, reject duplicate pooled
   names, and clean up failed transfers. Many thanks to Serhii
   Shunko (ccsimplyspolit) for the report.

 - Handle multiline nscp commands across socket reads, including
   split CRLF sequences, and handle IPv6 peer addresses correctly.

 - Run database-pool maintenance on scheduler workers. Stop cache
   processing when a wait for another computation fails, avoiding
   orphaned entries.

 - Return HTTP 502 when the reverse proxy cannot queue an upstream
   request. Stop retrying when DNS returns only one address and the
   connection attempt fails. Many thanks to Dave Hwang for
   reporting the reverse proxy issue.

 - Make ns_fseekchars use raw channel I/O and byte offsets. Validate
   ns_mkdtemp templates and report directory creation failures.
   Many thanks to Serhii Shunko (ccsimplyspolit) for reporting
   the ns_mkdtemp issue.


Documentation:
--------------

 - Clarify the return value of ns_conn urlencoding. Many thanks
   to Oleg (ooa64) for reporting the documentation mismatch.


nsstats (separate module):
--------------------------

 - The updated nsstats 1.15 module searches multiple log files and
   labels matches by source file. This release fixes ns_fseekchars
   to use byte offsets, which nsstats uses to locate log matches.
   All visible menu entries and the 47 log-search tests passed.
   Utilization remains hidden on 5.0.


Build and Tests:
----------------

 - Build the documentation with the configured Tcl interpreter and
   version-specific assets.

 - Make the ADP timeout tests use a delayed loopback endpoint. Update
   file and nscp tests for Tcl 9 and adapt TLS tests to the available
   Tcl and OpenSSL versions.


**********************************************************************
# NaviServer 4.99.35, released 2026-11-16
**********************************************************************

 Changes relative to NaviServer 4.99.34:\
 38 files changed, 2101 insertions(+), 495 deletions(-)

Security Fixes:
---------------

 - ns_http: When certificate verification is enabled with
   -verify true, check the certificate against the expected hostname
   or IP address as well as validating its chain. Reject the connection
   if the TLS library cannot perform the identity check. On 4.99,
   enable -verify true for HTTPS requests to authenticate the server.
   With verification disabled (the default), ns_http checks neither
   the certificate chain nor the hostname or IP address. ns_connchan
   retains its legacy unsafe TLS behavior.  (commits c9d36b242, a64524614)

   Many thanks to Dave Hwang for reporting the issue and testing
   the fix.

   See security advisory GHSA-wjxw-c57g-rmpq.
   https://github.com/naviserver-project/naviserver/security/advisories/GHSA-wjxw-c57g-rmpq

 - Proxy requests: Return a plain HTTP 404 for unsupported proxy
   requests and close the connection. This keeps rejected requests
   from reaching application-specific error handlers outside the
   normal authorization processing. (commits 7b5fe3be8, c215fffa1)

 - Access logs: Escape ASCII control characters in logged request
   data so they cannot alter the structure of log records.
   (commit 4c158d0b8)

 - ns_writer: Validate file ranges against the opened file descriptor
   so submitfile and submitfiles check the same file they send.
   (commit 2725aae6b)

 - Unix-domain sockets: Apply an explicitly requested mode in a
   private staging directory before publishing the socket at its
   configured path. Staging requires trusted directory ancestors.
   (commit 06a15f453)


Bug Fixes:
----------

 - ns_chan: Track ordinary Tcl channel closure and reject duplicate
   pooled names. This prevents stale channel access and leaks during
   channel transfer and interpreter cleanup.
   (commits 1bae41119, 910ab8abc)
   Many thanks to Serhii Shunko (ccsimplyspolit) for the report.

 - Socket listeners: Coordinate callback cancellation, socket closure,
   and port registration cleanup. A closed listener releases its port
   for immediate reuse, and a rejected connection leaves the listener
   available for subsequent connections.
   (commits e42969b14, 41f6494c6, e8a8a65ee)

 - Asynchronous logging: Publish the initialized writer safely and
   synchronize writes with shutdown. Late writes can fall back to
   synchronous logging. (commits 73cce876d, ecca27011)

 - Command mode: Shut down worker threads before Tcl finalization,
   preserving script exit status and restart requests.
   (commit 4b51f25c0)

 - nscp: Handle multiline Tcl input across socket reads, including
   split CRLF sequences, and handle IPv6 peer addresses correctly.
   (commits 4ca9d1b36, 4851da281, 013a57611)

 - Database pools: Run periodic maintenance on scheduler workers so
   it cannot hold up the scheduler thread. (commit 832c98864)

 - Cache: Stop processing when a wait for another computation fails,
   avoiding orphaned cache entries. (commit 532e94298)


nsstats (separate module):
--------------------------

 - The updated nsstats 1.15 module renders the Open Files and
   Allocator Memory pages on 4.99. Open Files omits the unavailable
   HTTP client keep-alive slots, and Allocator Memory displays N/A
   when overhead cannot be calculated. Proxy Workers explains when
   worker details are unavailable. Utilization remains hidden.
   All visible menu entries and the 47 log-search tests passed.


Build and Tests:
----------------

 - Build the documentation with the configured Tcl interpreter and
   version-specific documentation assets. (commit d6b78dd96)

 - Use a delayed loopback endpoint for ADP HTTP timeout tests so the
   tests exercise the timeout path without an external connection.
   (commit 5e24ebd96)


**********************************************************************
# NaviServer 5.1.1, released 2026-09-11
**********************************************************************

 Changes relative to NaviServer 5.1.0:\
 95 files changed, 12476 insertions(+), 3407 deletions(-)

New Features:
-------------

 - HTTP/3 / QUIC:

   * HTTP/3 server support changed from expermiental to ready-for-use
   * Added support for multiple QUIC driver threads on the same UDP port
     when SO_REUSEPORT is available.
   * Added the "port_ext" parameter for advertising an external HTTP/3
     port that differs from the internally bound UDP port, as required
     by common Docker port mappings.
   * Added the "sendqueuesize" parameter for bounding writer-fed HTTP/3
     response queues. The default high-water mark is 256 KiB per stream.
   * Added configurable QUIC client-address validation.
   * Added support for HTTP/3-specific configuration values overriding
     values inherited from the associated HTTPS driver section.
   * Added optional HTTP/3 and QUIC diagnostic logging.

 - Runtime Diagnostics:

   * Added "ns_info threadcputimes", returning cumulative user and system
     CPU times for active threads, keyed by operating-system thread ID.
     Implementations are provided for Linux, macOS, and Windows.
   * Added OpenSSL build-time and runtime version information to
     "nsd -V".
   * Improved driver, writer, spooler, and main-thread names used in
     diagnostics and statistics.
   * Added writer and HTTP/3 shared-lock statistics counters.
     (commit ec8e9087)
   * Connection-thread diagnostics: Log creation only after a free thread
     slot has been claimed, avoiding misleading messages and reducing
     system-log noise. Include the server, pool, creation reason, and
     thread and queue counts captured at the decision point.
   * Consolidated each OpenSSL error stack into a single log entry and
     preserved the first error across TLS read-error handling.
   * TLS diagnostics: Include the requested SNI hostname, safely escaped,
     in TLS read-error messages. This helps identify certificate failures
     associated with obsolete or unexpected hostnames.
   * QUIC diagnostics: Clarified transport-close messages and their
     origin. Generic remote transport closures are reported at Notice
     severity and local transport failures at Warning severity.
   * Improved messages for skipped trace filters to identify the
     processing stage, return code, HTTP status, connection ID, and URL.
     This helps distinguish failures in different request-processing
     paths.

 - nsstats (separate module):

   * Added a utilization page covering operating-system limits,
     driver and networking limits, and request-processing limits
     per connection pool, helping identify capacity bottlenecks.
   * Extended the threads page with per-thread user CPU time (utime)
     and system CPU time (stime), using "ns_info threadcputimes".
     Per-thread CPU accounting is now also supported on macOS.
   * These improvements are provided by the accompanying modules
     archive and require an updated nsstats installation.


Security and Hardening:
-----------------------

 - Fastpath Directory Listings:

   * Prevented cross-site scripting through filenames displayed in
     automatically generated directory listings.
   * Added regression tests covering the corrected escaping behavior.

 - JSON parsing: Enforced the configured nesting-depth limit for
   "ns_json parse -output set", preventing excessive nesting from
   exhausting the stack.  Added regression coverage across all output
   formats.  (commit ccb7aeec3)

 - nsdbpg:

   * Prevented SQL injection through caller-supplied BLOB identifiers in
     the legacy ns_pg blob_get, blob_put, blob_dml_file, blob_write, and
     blob_select_file commands.
   * Required BLOB identifiers to be positive integers before including
     them in PostgreSQL statements.
   * Replaced fixed-size query buffers in the BLOB retrieval path with
     dynamically sized strings, also eliminating a potential stack
     buffer overflow.
   * Added regression tests covering the affected BLOB commands and SQL
     injection probes.
   * This correction is provided by nsdbpg commit 969ba18b or newer.

 - nsconf:

   * Prevented reflected cross-site scripting in the web-based
     configuration editor.
   * Applied context-appropriate encoding to section names,
     configuration keys and values, help text, generated links, form
     fields, and select options.
   * URL-encoded generated query parameters and avoided inserting
     configuration keys into inline JavaScript.
   * This correction is provided by nsconf commit cca221e3 or newer.


Bug Fixes:
----------

 - HTTP/3 / QUIC:

   * Fixed high-load hangs and persistent driver CPU usage caused by
     incorrect stream write polling and retry handling.
   * Deferred transport-dependent write retries until poll readiness.
   * Prevented permanent polling of unused outgoing stream capacity.
   * Avoided redundant OpenSSL event handling and QUIC reactor passes.
   * Corrected handling of OpenSSL WANT conditions, zero-progress writes,
     completed streams, stream resets, and final writes containing
     response data.
   * Stopped scheduling stream resumes after connections begin closing.
   * Avoided read spinning while request streams wait for the peer's
     HTTP/3 SETTINGS frame.
   * Limited short poll intervals to connections with active asynchronous
     producers. This eliminates idle CPU usage previously observed with
     multiple SO_REUSEPORT QUIC driver threads.
   * Applied the configured connection-pool overrun policy to HTTP/3
     requests.
   * Retried completed requests when dispatch was temporarily deferred by
     unavailable connection-pool capacity.
   * Corrected response-header encoding and submission for multiplexed
     transports.
   * Corrected stream and connection cleanup during normal completion,
     resets, aborted transfers, and connection shutdown.
   * Fixed partially registered and detached stream cleanup.
   * Prevented stale poll-item pointers after pollset growth.
   * Preserved pending stream resumes while resume rings grow.
   * Corrected socket delivery, ownership, and recycle-list handling.
   * Released nghttp3 connection state during teardown.
   * Deferred stream destruction while sockets are still referenced by
     request delivery or writer threads.
   * Added defensive handling for failed stream-context creation and
     events returned for inactive poll items.
   * Isolated HTTP/3 runtime and wakeup state for every QUIC driver
     thread.
   * Reduced locking in shared HTTP/3 transmit queues and resume handling.
   * Made HTTP/3 header and stream I/O state publication thread-safe.
   * Corrected stale resume-pending state while draining connections.
   * Prevented sends to concluded or reset HTTP/3 streams.

 - HTTP/3 Writer Backpressure:

   * Bounded application payload retained by writer-fed HTTP/3 response
     queues.
   * Parked writer threads when their stream queues reach the configured
     high-water mark.
   * Resumed parked writers after sufficient queue space becomes
     available.
   * Propagated writer timeouts and abnormal producer termination to the
     corresponding HTTP/3 stream.
   * Ensured that resets, aborts, write errors, and connection teardown
     wake parked writers and release their resources.
   * Prevented terminal HTTP/3 sends from repeatedly retrying on the
     writable UDP listener.

 - Network Drivers:

   * Corrected propagation and classification of errors returned while
     accepting connections.
   * Treated EAGAIN and EWOULDBLOCK after listener readiness as normal
     listener-drain conditions.
   * Retried appropriate transient connection errors.
   * Distinguished connections accepted and discarded during immediate
     read-ahead from failures of accept().
   * Preserved system and TLS error details for unexpected accept
     failures.
   * Avoided flooding logs with misleading "unspecified error" warnings
     under SO_REUSEPORT and high connection load.
   * Improved TLS read-error context while reducing log noise from
     routine client-side TLS failures.
   * Deferred host-map cleanup until all associated driver threads have
     stopped.
   * Corrected reporting of the configured "recvwait" value in driver
     information.
   * Retried sockets retained after connection-queue timeouts when
     polling times out, preventing them from remaining pending
     indefinitely.  (commit 7d85b3ee)
   * Driver shutdown: Tracked each driver's shutdown wait independently.
     A timeout in one driver no longer causes subsequent drivers to
     skip their waits and report misleading timeout warnings.
     (commit b5b4b3d1)

 - Streaming Writers:

   * Corrected initialization and lifetime handling for streaming
     writers.
   * Prevented recycled streaming sockets from retaining stale
     connection references.
   * Corrected writer and memory-statistics mutex initialization.

 - TLS:

   * Corrected handling of missing TLS SNI local-port metadata.
   * Reduced unnecessary driver-linkage logging.

 - JSON parsing:

   * Rejected unescaped NUL characters in Tcl string input,
     including object keys, while continuing to accept valid JSON
     \u0000 escapes.  (commit 53b733be)

 - Core:

   * Avoided sharing mutable module-list Tcl objects between threads.
   * Corrected a printf attribute declaration used by panic-reporting
     functions.
   * Improved mutex timing measurements by measuring hold time from
     successful acquisition.
   * Added the missing "-T" option to the command-line usage message.
   * Corrected initialization of spooler queue thread names.
   * Fixed uninitialized read/write diagnostic flags in the QUIC driver
     and added error handling for failed socket duplication when
     registering socket callbacks.  (commit 56fac70e)


C API Changes:
--------------

 - Added optional logical send-readiness callbacks for multiplexed
   transports in network driver interface version 7.
 - Added callbacks for atomically testing logical send readiness,
   registering a one-shot writer wakeup, and cancelling a registered
   wakeup.
 - Added portable socket error aliases for connection reset and
   connection abort conditions.
 - Added atomic uint32 operations required by the HTTP/3 shared-state
   implementation.
 - Added Ns_InfoBinPath() for locating the executable directory in
   split installation layouts.  Relaxed the nonnull annotations on
   Ns_InfoHomePath().  (commit 880cec5a)


Compatibility and Platform Fixes:
---------------------------------

 - OpenSSL:

   * Qualified HTTP/3 operation with stock OpenSSL 4.0.2 and nghttp3.
   * Tightened HTTP/3 build and configuration checks to require the
     necessary OpenSSL 4.0.2 and nghttp3 capabilities.
   * Updated ASN.1 string handling for OpenSSL 4.1 compatibility.

 - Installation Layouts:

   * Added support for the NAVISERVER environment variable to specify
     the NaviServer home directory.
   * Supported split installation layouts in which the executable,
     private binaries, Tcl library, and server home reside in different
     directories (important for distros such as Debian).
   * Preserved execution from uninstalled source trees.

 - Compiler and Platform Support:

   * Improved const correctness for newer C compilers.
   * Fixed per-thread CPU accounting builds on Linux.
   * Updated affected tests for Tcl 9 compatibility.
   * Improved Clang warning coverage and enabled explicit fallthrough
     annotations with Clang.  Initialized local variables to make
     conditional initialization explicit to the compiler.


Configuration Updates:
----------------------

 - HTTP/3:

   * Added sample configuration and generated parameter documentation
     for "sendqueuesize", "port_ext", and client-address validation.
   * Added optional HTTP/3 module wiring to the sample configuration.
   * Allowed HTTP/3 settings to inherit values from the associated HTTPS
     section while retaining HTTP/3-specific overrides.

 - Writers:

   * Increased the default "writerbufsize" value to 32 KiB.
   * Updated sample configurations and documentation to reflect the new
     default.


Documentation Updates:
----------------------

 - Documented the HTTP/3 external-port advertisement parameter.
 - Documented HTTP/3 configuration inheritance and overrides.
 - Clarified network-driver counter and gauge semantics.
 - Updated HTTP/3 and QUIC comments and diagnostics.
 - Updated installation-path documentation for split distribution
   layouts.
 - Updated the "ns_info" documentation for per-thread CPU accounting.


Build System:
-------------

 - Included required configuration files and test certificates in source
   distribution layouts.
 - Removed build-time debug artifacts and runtime files from distribution
   archives.
 - Improved feature detection for atomics, operating-system thread IDs,
   OpenSSL, and nghttp3.
 - Updated continuous-integration coverage for current Tcl versions and
   openSUSE.


Tests:
------

 - Added and extended tests for HTTP/3 stream completion, slow and
   aborted writers, queue backpressure, connection-pool admission, poll
   readiness, and teardown behavior.
 - Added tests for per-thread CPU accounting.
 - Updated fastpath directory-listing tests for the XSS correction and
   Tcl 9 compatibility.
 - Improved HTTP character-set test portability.
 - Extended the GitHub regression test suite to include OpenSUSE
   in addition to older Ubuntu (20.04, with OpenSSL 1.1.1), FreeBSD
   and OpenBSD, covering Tcl versions from Tcl 8.5 to Tcl 9.1b0.


Notes:
------

 This is a bug-fix and stability release with a strong focus on the
 HTTP/3 implementation. It improves behavior under high concurrency,
 slow-client conditions, aborted transfers, writer timeouts, and
 multiple SO_REUSEPORT driver threads.

 With this release, NaviServer's HTTP/3 implementation is no longer
 considered experimental and is ready for use on public Internet
 sites. HTTP/3 remains opt-in and is enabled only when the QUIC module
 is built, configured, and loaded.

 The minimum OpenSSL requirement for HTTP/3 has changed from OpenSSL
 4.0 to OpenSSL 4.0.2. HTTP/3 requires stock OpenSSL 4.0.2 or newer
 together with nghttp3.

 Existing network drivers remain compatible with older driver
 interface versions. The logical send-readiness callbacks are
 available to drivers using network driver interface version 7 or
 newer.

 The nsdbpg and nsconf security corrections are maintained in their
 respective module repositories and are not contained in the
 NaviServer core source tree. Installations using these modules should
 update them together with NaviServer 5.1.1.

**********************************************************************
# NaviServer 5.0.6, released 2026-09-08
**********************************************************************

 Changes relative to NaviServer 5.0.5:\
 56 files changed, 3018 insertions(+), 1935 deletions(-)

Security Fixes
--------------

 - HTTP/1.x request framing:
   * Rejected requests containing both Content-Length and
     Transfer-Encoding instead of choosing one framing interpretation.
   * Parsed Content-Length strictly as a non-negative decimal value.
   * Accepted only a single, case-insensitive "chunked"
     Transfer-Encoding token for request bodies.
   * Tightened chunked-message termination, chunk-size, extension, and
     CRLF validation while preserving the macOS Finder/WebDAV
     X-Expected-Entity-Length compatibility path.
   * Added regression coverage for ambiguous and malformed request
     framing.  This prevents request-smuggling differentials between
     NaviServer and proxies or other HTTP parsers.
     (commit 7caabb1f)

 - HTTP request targets:
   * Rejected backslash path separators in plain request targets,
     preventing inconsistent path and traversal interpretation.
   * Added regression tests for the affected request forms.
     (commits f686b439, 3c863824)

 - Reverse proxies:
   * Hardened forwarding of inbound request headers by reverse-proxy
     code.  (commit 3674b63f)

 - Fastpath:
   * Prevented cross-site scripting through filenames displayed in
     automatically generated directory listings.
   * Added regression tests covering HTML-sensitive filenames.
     (commits 56b3f93f, 61e79a1d)

 - Multipart forms:
   * Hardened multipart/form-data parsing and validation against
     malformed input.  (commit 8c6db2aa)

 - nscgi:
   * Suppressed the incoming Proxy request header when constructing the
     CGI environment, preventing creation of an unsafe HTTP_PROXY
     environment variable.  (commit fd6c0980)

 - nsperm and nscp:
   * Ensured that .htaccess permissions are loaded before processing
     the first POST request to a protected location.
     (commit c44382f2)
   * Rejected the default nsperm administrator password for nscp
     logins.  Administrators must configure a non-default password
     before the account can be used.  (commit d2895724)
   * Redacted passwords and lowered the verbosity of authentication
     logging.  (commit 9e707bb0)

 - TLS:
   * Hardened the default TLS protocol policy.  (commit b7c857b7)

     The accompanying NaviServer modules archive is a snapshot of all
     module versions current at the time of this release. It includes
     the nsdbpg and nsconf security corrections described above, which
     are maintained in separate repositories and are not contained in
     the NaviServer core source tree.

     Installations using these modules should install the versions from
     the accompanying modules archive, or update the affected modules
     individually to revisions containing these fixes.

     * nsdbpg prevents SQL injection through identifiers supplied to
       the legacy PostgreSQL BLOB commands and replaces fixed-size
       query buffers.  (naviserver-project/nsdbpg commit
       969ba18b57148e500ac77f617d4f184478041b35)

     * nsconf prevents reflected cross-site scripting in the web-based
       configuration editor.  (naviserver-project/nsconf commit
       cca221e30f8e6f1bf0056aad60e054b88500a2a6)


Bug Fixes
---------

 - Network Drivers:
   * Continued listener accept sweeps after interrupted, reset, or
     aborted connection attempts.
   * Distinguished drained listeners from transient and fatal accept
     errors.
   * Preserved socket errors across driver accept callbacks instead of
     relying on a potentially overwritten thread-local errno value.
   * Distinguished accept() failures from read-ahead errors occurring
     after a transport connection was accepted.
   * Retried pending sockets after poll timeouts.
   * Used the recorded receive error when handling asynchronous socket
     read failures.
   * Deferred host-map cleanup until all associated driver threads had
     stopped.

 - Streaming Writer:
   * Properly initialized the streaming-writer spool mutex.
   * Detached recycled streaming sockets from their former connections.
   * Initialized the writer memory-statistics mutex when enabled.

 - Tcl:
   * Avoided sharing loaded-module Tcl objects between interpreter
     threads.
   * Corrected non-creating Tcl hash-table lookups for Tcl 9.1.
   * Preserved environment-variable names in ns/environment/*
     configuration sections.
   * Treated an empty Tcl filter result as filter_return.
   * Honored the documented unlimited connection-thread lifetime.

 - ADP:
   * Allowed hyphens in registered ADP tag names.

 - Time parsing:
   * Returned an error for unparseable time strings and guarded
     interpreter access while reporting parsing errors.

 - TLS:
   * Improved SSL_read error context and removed redundant low-level
     error messages.


Compatibility and Platform Fixes
--------------------------------

 - OpenSSL:
   * Added support for the opaque ASN.1 string representation and
     const-correct X.509 extension accessors used by OpenSSL 4.1.
   * Retained compatible accessor types for OpenSSL 3.x, allowing clean
     compilation with both API generations.
     (commits 4f8e18a4, e0452093)

 - Socket handling:
   * Added portable aliases for timeout, connection-reset,
     connection-aborted, and nonblocking retry errors.
   * Used these aliases consistently on Unix and Windows.

 - Installation:
   * Made the post-installation nsadmin permission check portable to
     macOS, avoiding unsupported su options and interactive password
     prompts.  (commit ca90247a)

 - Distribution:
   * Included the Windows makefile, certificate bundle, and LICENSE in
     the source distribution.  (commit 20839b08)

 - C API:
   * Corrected printf-format attribute argument positions for the
     internal panic logging function.

 - Tests:
   * Adjusted raw HTTP tests for Tcl 8.5 and a curl IPv6-literal proxy
     regression.


Documentation Updates
---------------------

 - Clarified the fields and semantics returned by ns_localtime.


Notes:
------

  NaviServer modules are released independently of the core server.
  Deployments using nsdbpg or nsconf should install the modules tar
  file accompanying this NaviServer release, or update the affected
  modules individually to the revisions listed above.

  This is a security, stability, and portability release.  No
  configuration changes are required.



**********************************************************************
# NaviServer 5.0.6, released 2026-09-08
**********************************************************************

 Changes relative to NaviServer 5.0.5:\
 56 files changed, 3018 insertions(+), 1935 deletions(-)

Security Fixes
--------------

 - HTTP/1.x request framing:
   * Rejected requests containing both Content-Length and
     Transfer-Encoding instead of choosing one framing interpretation.
   * Parsed Content-Length strictly as a non-negative decimal value.
   * Accepted only a single, case-insensitive "chunked"
     Transfer-Encoding token for request bodies.
   * Tightened chunked-message termination, chunk-size, extension, and
     CRLF validation while preserving the macOS Finder/WebDAV
     X-Expected-Entity-Length compatibility path.
   * Added regression coverage for ambiguous and malformed request
     framing.  This prevents request-smuggling differentials between
     NaviServer and proxies or other HTTP parsers.
     (commit 7caabb1f)

 - HTTP request targets:
   * Rejected backslash path separators in plain request targets,
     preventing inconsistent path and traversal interpretation.
   * Added regression tests for the affected request forms.
     (commits f686b439, 3c863824)

 - Reverse proxies:
   * Hardened forwarding of inbound request headers by reverse-proxy
     code.  (commit 3674b63f)

 - Fastpath:
   * Prevented cross-site scripting through filenames displayed in
     automatically generated directory listings.
   * Added regression tests covering HTML-sensitive filenames.
     (commits 56b3f93f, 61e79a1d)

 - Multipart forms:
   * Hardened multipart/form-data parsing and validation against
     malformed input.  (commit 8c6db2aa)

 - nscgi:
   * Suppressed the incoming Proxy request header when constructing the
     CGI environment, preventing creation of an unsafe HTTP_PROXY
     environment variable.  (commit fd6c0980)

 - nsperm and nscp:
   * Ensured that .htaccess permissions are loaded before processing
     the first POST request to a protected location.
     (commit c44382f2)
   * Rejected the default nsperm administrator password for nscp
     logins.  Administrators must configure a non-default password
     before the account can be used.  (commit d2895724)
   * Redacted passwords and lowered the verbosity of authentication
     logging.  (commit 9e707bb0)

 - TLS:
   * Hardened the default TLS protocol policy.  (commit b7c857b7)

 - The accompanying NaviServer modules archive contains two additional
   security fixes:

     * nsdbpg prevents SQL injection through identifiers supplied to
       the legacy PostgreSQL BLOB commands and replaces fixed-size
       query buffers.  (naviserver-project/nsdbpg commit
       969ba18b57148e500ac77f617d4f184478041b35)

     * nsconf prevents reflected cross-site scripting in the web-based
       configuration editor.  (naviserver-project/nsconf commit
       cca221e30f8e6f1bf0056aad60e054b88500a2a6)


Bug Fixes
---------

 - Network Drivers:
   * Continued listener accept sweeps after interrupted, reset, or
     aborted connection attempts.
   * Distinguished drained listeners from transient and fatal accept
     errors.
   * Preserved socket errors across driver accept callbacks instead of
     relying on a potentially overwritten thread-local errno value.
   * Distinguished accept() failures from read-ahead errors occurring
     after a transport connection was accepted.
   * Retried pending sockets after poll timeouts.
   * Used the recorded receive error when handling asynchronous socket
     read failures.
   * Deferred host-map cleanup until all associated driver threads had
     stopped.

 - Streaming Writer:
   * Properly initialized the streaming-writer spool mutex.
   * Detached recycled streaming sockets from their former connections.
   * Initialized the writer memory-statistics mutex when enabled.

 - Tcl:
   * Avoided sharing loaded-module Tcl objects between interpreter
     threads.
   * Corrected non-creating Tcl hash-table lookups for Tcl 9.1.
   * Preserved environment-variable names in ns/environment/*
     configuration sections.
   * Treated an empty Tcl filter result as filter_return.
   * Honored the documented unlimited connection-thread lifetime.

 - ADP:
   * Allowed hyphens in registered ADP tag names.

 - Time parsing:
   * Returned an error for unparseable time strings and guarded
     interpreter access while reporting parsing errors.

 - TLS:
   * Improved SSL_read error context and removed redundant low-level
     error messages.


Compatibility and Platform Fixes
--------------------------------

 - OpenSSL:
   * Added support for the opaque ASN.1 string representation and
     const-correct X.509 extension accessors used by OpenSSL 4.1.
   * Retained compatible accessor types for OpenSSL 3.x, allowing clean
     compilation with both API generations.
     (commits 4f8e18a4, e0452093)

 - Socket handling:
   * Added portable aliases for timeout, connection-reset,
     connection-aborted, and nonblocking retry errors.
   * Used these aliases consistently on Unix and Windows.

 - Installation:
   * Made the post-installation nsadmin permission check portable to
     macOS, avoiding unsupported su options and interactive password
     prompts.  (commit ca90247a)

 - Distribution:
   * Included the Windows makefile, certificate bundle, and LICENSE in
     the source distribution.  (commit 20839b08)

 - C API:
   * Corrected printf-format attribute argument positions for the
     internal panic logging function.

 - Tests:
   * Adjusted raw HTTP tests for Tcl 8.5 and a curl IPv6-literal proxy
     regression.


Documentation Updates
---------------------

 - Clarified the fields and semantics returned by ns_localtime.


Notes:
------

  NaviServer modules are released independently of the core server.
  Deployments using nsdbpg or nsconf should install the modules tar
  file accompanying this NaviServer release, or update the affected
  modules individually to the revisions listed above.

  This is a security, stability, and portability release.  No
  configuration changes are required.



**********************************************************************
# NaviServer 4.99.34, released 2026-09-07
**********************************************************************

 28 files changed, 1771 insertions(+), 307 deletions(-)

Security Fixes:
---------------

 - HTTP request-target parsing: Reject backslash path separators in
   plain request targets.  This prevents backslash-based traversal
   attempts from being interpreted inconsistently by downstream
   components.  Regression tests cover the affected request forms.
   (commits 7e3f9f40, df9ae9190)

 - HTTP/1.x request framing: Harden request-body framing and reject
   ambiguous or otherwise invalid combinations of framing headers.
   This reduces the risk of request-smuggling behavior caused by
   inconsistent request interpretation.  (commit 840653dc)

 - Multipart forms: Harden multipart/form-data parsing and validation
   against malformed input.  (commit 1151b5e5)

 - Fastpath directory listings: Escape displayed filenames and encode
   filename components used in links.  This prevents cross-site
   scripting through specially crafted file or directory names.
   (commits f0cc5f54, 1f7a07ef)

 - nscgi: Suppress the incoming Proxy request header when constructing
   the CGI environment.  This prevents creation of the potentially
   unsafe HTTP_PROXY environment variable.  (commit 4aebbb9c)

 - nsperm: Ensure that .htaccess permissions are loaded before
   processing the first POST request to a protected location.
   (commit 0d19fea3)

 - The accompanying NaviServer modules archive contains two additional
   module security fixes:

     * nsdbpg prevents SQL injection in the legacy PostgreSQL BLOB
       commands and replaces fixed-size query buffers.
       (naviserver-project/nsdbpg commit
       969ba18b57148e500ac77f617d4f184478041b35)

     * nsconf prevents reflected cross-site scripting in the
       configuration editor.
       (naviserver-project/nsconf commit
       cca221e30f8e6f1bf0056aad60e054b88500a2a6)

   Users should install the modules from the accompanying modules
   archive.  When modules are maintained separately, update nsdbpg and
   nsconf to the listed commits or newer versions.


Bug Fixes:
----------

 - Corrected the overlapping NS_CONN_SOCK_WAITING connection-state
   bitmask.  (commit 3f9c9ad4)

 - Avoid sharing the server module-list Tcl object between interpreter
   threads.  The module registry now uses thread-independent storage,
   preventing unsafe Tcl object access across threads.
   (commit 0bbdfdc6)

 - Improved socket-accept processing under load.  The driver now
   preserves accept errors, recognizes retryable failures, continues
   accept sweeps after transient connection errors, and retries sockets
   retained after connection-queue timeouts.  This also prevents benign
   EAGAIN/EWOULDBLOCK readiness races from being reported as
   unspecified accept errors.
   (commits ca759062, c3e09a39, 2b64a4ac, e8ca7054,
   1e3c74ef, ef0d05f9)

 - Correctly distinguish failures of accept() from errors encountered
   during immediate read-ahead of an already accepted connection.

 - TLS diagnostics now provide the socket context with OpenSSL errors
   while avoiding redundant and difficult-to-read SSL_read messages.
   (commit dc36fe8a)


Compatibility and Portability:
------------------------------

 - Added portable socket-error aliases for connection reset,
   connection aborted, timeout, and nonblocking retry conditions.
   Driver error handling now uses these aliases consistently on Unix
   and Windows.  (commits 143e24b9, d5debae9)

 - Adjusted raw HTTP regression tests for Tcl 8.5, where the IPv6 test
   setup and newer test constraints are not available.
   (commits 8408c80a, 19c16d3)


Tests:
------

 - Added regression coverage for backslash request-target traversal,
   malformed HTTP request framing, multipart form parsing, and
   fastpath directory-listing escaping.

 - Made the fastpath directory-listing tests compatible with Tcl 9 and
   with the legacy 4.99 parent-directory link formatting.


Notes:
------

  This is a security, stability, and portability release for the
  NaviServer 4.99 series.  No new features are introduced.

  The accompanying NaviServer modules archive is a snapshot of the
  module versions current at the time of this release and includes the
  nsdbpg and nsconf security fixes listed above.  Users of separately
  maintained module installations should update these modules
  explicitly.

  No configuration changes are required.



**********************************************************************
# NaviServer 5.1.0, released 2026-07-09
**********************************************************************

 335 files changed, 76587 insertions(+), 11322 deletions(-)

New Features:
-------------

 - Native JSON support:
   * Added strict RFC 8259 JSON parsing and generation.
   * Added explicit JSON typing, including support for JSON null, booleans,
     numbers, strings, arrays, and objects without silent coercions.
   * Added output modes for Tcl values, lossless triples, and ns_set-style
     flattened representations.
   * Added lossless round-trips via canonical triples.
   * Added configurable JSON null handling.
   * Added automatic parsing of in-memory JSON request bodies for JSON content
     types.
   * Added JSON key sharing and atom sharing to reduce memory usage and
     allocation overhead.
   * Added C-level JSON parsing support for internal reuse.

 - JSON Pointer support:
   * Added JSON Pointer based addressing for accessing and updating values in
     JSON triples.
   * Added path- and pointer-based lookup for JSON triples.
   * Added JSON Pointer based diagnostics for schema-validation errors.

 - JSON schema support:
   * Added schema derivation from JSON triples.
   * Added schema merging across multiple example documents.
   * Added optional required-property inference.
   * Added structural schema matching for triples values.
   * Added support for validating triples values against the supported JSON
     Schema subset.

 - Native JWT support:
   * Added Tcl-level JWT encode, decode, and verify support.
   * Added support for compact JWTs using JSON triples for typed payloads.
   * Added support for asymmetric signatures, HMAC algorithms, and alg=none
     for testing/debugging.
   * Added verification support for PEM keys, JWK, and JWKS.
   * Added optional validation of registered claims such as exp, nbf, iat,
     iss, sub, and aud.

 - Native CBOR support:
   * Added a CBOR decoder for RFC 8949 data.
   * Provides binary typed-data decoding needed by protocols such as COSE and
     WebAuthn.
   * Complements the new JSON, JWT, and crypto functionality.

 - Passkey/WebAuthn infrastructure:
   * Added the NaviServer-side building blocks needed for passkey/WebAuthn
     support in higher-level frameworks such as OpenACS.
   * Provides required support for CBOR decoding, COSE key handling, JSON/JWT,
     and extended crypto operations (see also other bullets)
   * Enables password-less login implementations without external CBOR/crypto
     dependencies at the framework level.

 - Extended cryptographic APIs:
   * Added purpose-oriented public-key APIs based on signing, key agreement,
     key encapsulation, and generic key inspection.
   * Added support for modern OpenSSL provider-based key handling.
   * Added generic key generation, import, inspection, and public/private key
     extraction.
   * Added key agreement support for algorithms such as X25519, X448, EC,
     DH, and DHX, depending on OpenSSL capabilities.
   * Added KEM support for post-quantum key encapsulation algorithms where
     provided by OpenSSL.
   * Added signature support for classical and modern algorithms, including
     provider-backed post-quantum signature schemes where available.
   * Added EC public-key construction from explicit coordinates.
   * Added native UUID generation via ns_crypto::uuid, supporting UUID v4
     and UUID v7. The existing ns_uuid command remains available as a
     backward-compatible wrapper for UUID v4 generation.

 - Mutual TLS (mTLS) and certificate introspection:
   * Added proper mTLS support for server-side TLS.
   * Added client certificate verification via client CA file/path
     configuration.
   * Added runtime access to client certificate details via Tcl.
   * Added client certificate summaries to connection details.
   * Added certificate inspection support via ns_certctl.
   * Added support for SAN entries, including DNS, email, URI, and IP
     information.

 - TLS certificate/key handling:
   * Added support for separate server certificate-chain and private-key files.
   * Retained backward compatibility with combined certificate/key PEM files.
   * Extended virtual-host certificate handling to support matching private
     key files.
   * Extended certificate reload to reload both certificate and key material.

 - HTTP/3 / QUIC:
   * Added an experimental HTTP/3 driver using QUIC and nghttp3.
   * Added support for serving HTTP/3 over UDP while keeping existing HTTP/1.x
     and HTTPS configurations unchanged unless the new module is loaded.
   * Added QUIC connection and stream handling for multiplexed HTTP/3
     requests.
   * Added integration with NaviServer's driver infrastructure for drivers
     with their own event loop.
   * Added HTTP/3 Alt-Svc advertisement support for HTTPS configurations.
   * Added QUIC-aware TLS context handling.
   * Requires OpenSSL 4.0 or newer and nghttp3.
   * Status: experimental, disabled by default, and not yet intended
     as a production-ready replacement for the mature HTTP/1.x path.
     Automated release regression tests do not cover HTTP/3 yet due to
     client and certificate constraints.

 - Configuration directories:
   * Added support for using a directory of ordered configuration fragments
     instead of a single Tcl configuration file.
     Existing single-file configurations continue to work unchanged.
   * Added split-up sample OpenACS configuration files.
   * Added environment-variable driven configuration for optional module
     activation, especially for containerized deployments.
   * Added configuration support intended to reduce duplication across larger
     configurations.
   * Extended ns_section to support inheritance and ns_set import.

 - Request privacy signals:
   * Added "ns_conn privacy" for exposing passive, header-derived privacy
     signals to application code.
   * Reports Global Privacy Control via Sec-GPC, Do Not Track via DNT, and
     ADPC header presence/details where available.
   * The command is intentionally passive: it does not implement consent
     management, does not interpret application policy, and does not modify
     cookies, logging, or responses.

 - nscgi interpreter configuration:
   * Added a structured Tcl-list syntax for nscgi interpreter definitions.
   * Interpreter definitions can now specify program, named environment
     sections, inline environment variables, and fixed argv elements.
   * Inline interpreter environment values override values from named
     ns/environment/$name sections.
   * The old program(environment) notation is still accepted for
     compatibility, but now emits a deprecation warning.

 - Runtime diagnostics:
   * Added "ns_driver info" queues for current read/write/close operations.
   * Expanded "ns_info meminfo" with optional tcmalloc version, textual stats,
     and numeric memory counters when tcmalloc support is available.
   * Added optional Debug(memory) diagnostics for queue-full and request
     memory-growth analysis, emitting tcmalloc values when available.

 - Charset configuration:
   * Added explicit global defaults for per-server charset handling
     (output charset, URL charset, and form-fallback charset).
   * Preserved compatibility with historical ns/parameters locations while
     documenting and warning about deprecated usage.

 - Configuration parameter reference:
   * Added machine-readable configuration parameter metadata.
   * Added generated documentation for configuration parameters.
   * Added generated include files for module and command documentation.
   * Added configuration-parameter tooltips for nsstats.
   * Consolidated duplicated configuration documentation across the manual and
     command reference.
   * Expanded coverage for core, included, and selected external modules.
   * Covers 428 configuration parameters.

 - Named ADP tag sets:
   * Added named ADP tag sets to avoid relying exclusively on one global
     server-wide ADP tag table.
   * Added optional fallback to the default tag set.
   * Added tag-set selection for explicit ADP parsing and inclusion.
   * Added tag-set aware ADP cache handling.
   * Preserves existing default ADP tag behavior for applications that do not
     use named tag sets.
   * Intended to support gradual migrations and local tag vocabularies for
     larger applications.

 - Internal infrastructure:
   * Added and extended atom tables for shared immutable Tcl objects and
     frequently used dictionary keys with per-thread caches.
   * Added infrastructure used by JSON atom sharing and Tcl dictionary result
     construction.
   * Added driver/thread hooks and header-encoding infrastructure needed by
     QUIC and future driver extensions.
   * Added provider/consumer linkage between drivers.
   * Added additional helper APIs for string/object conversion and empty-string
     normalization.


Security and Hardening:
-----------------------

 - HTTP request parsing and request-smuggling hardening:
   * Reject ambiguous HTTP/1.x request framing before dispatching requests to
     application code.
   * Reject requests containing both Content-Length and Transfer-Encoding.
   * Parse Content-Length strictly as a non-negative decimal value.
   * Accept only a single chunked Transfer-Encoding token for request bodies.
   * Require properly terminated chunked request bodies, including the final
     zero-size chunk, while preserving the existing macOS Finder/WebDAV
     X-Expected-Entity-Length compatibility path.
   * Tightened chunk-size and CRLF validation and added regression coverage
     for malformed and ambiguous request bodies.

 - Reverse proxy hardening:
   * Strip hop-by-hop and message-framing headers before forwarding requests
     to backend servers.
   * Do not forward client-supplied Transfer-Encoding, TE, Trailer,
     Connection, Keep-Alive, Proxy-Connection, or headers named by
     Connection tokens.
   * Avoid backend CL/TE ambiguity when the reverse proxy normalizes request
     bodies and generates a fresh Content-Length.

 - CGI hardening:
   * Suppress the incoming Proxy request header when constructing CGI
     environments, avoiding the classic HTTP_PROXY/httpoxy class of issues.
   * Improved nscgi interpreter/environment diagnostics and error handling.

 - Multipart form parsing:
   * Hardened multipart/form-data parsing against malformed or adversarial
     request bodies.
   * Avoided invalid pointer arithmetic while locating multipart boundaries.
   * Required candidate multipart boundaries to appear at valid delimiter
     positions.
   * Fixed escaped-character handling after external-to-UTF conversion in
     multipart form fields.

 - nsperm / nscp hardening:
   * Load nsperm .htaccess permission records for first POST requests as well
     as GET requests.
   * Prevented a first-request authorization bypass for POST-capable resources
     protected by nsperm .htaccess rules.
   * Rejected nscp logins authenticated via the shipped default nsperm
     administrator credential.
   * Reduced authentication log verbosity and stopped logging plaintext
     passwords.

 - TLS hardening:
   * Changed the built-in default TLS listener protocol policy to disable
     SSLv2, SSLv3, TLSv1.0, and TLSv1.1 when the protocols parameter is
     omitted.
   * Preserved the special meaning of an explicitly empty protocols value,
     which leaves protocol selection to OpenSSL and the system crypto policy.
   * Updated documentation for TLS protocol defaults and omitted-vs-empty
     configuration behavior.

 - Static-file hardening:
   * Disabled generated fastpath directory listings by default.
   * Sites that intentionally provide browseable directories must now enable
     directory listings explicitly.
   * Rejected backslash-based traversal in origin-form request targets before
     URL decoding and filesystem mapping, covering both raw backslashes and
     traversal-relevant `%5C` sequences such as `/..%5Cfile`.
   * Preserved existing URL decoding behavior for `%5C` when used as ordinary
     data inside path segments.

Bug Fixes:
----------

 - TLS and certificates:
   * Fixed previously incomplete client certificate handling by making client
     CA verification configurable and usable.
   * Fixed certificate reload handling for separate key material.
   * Improved TLS diagnostics and reduced unsafe or overly verbose logging.

 - HTTP, driver, and connection handling:
   * Fixed startup timing of the HTTP client janitor.
   * Avoided "untrusted location" notices with per-server network drivers.
   * Improved queue-full warning logs and avoided leaking query strings in
     diagnostics.
   * Fixed host-buffer cleanup on parse failures.
   * Skipped redundant IPv4 binds when already covered by dual-stack IPv6
     wildcard binds.
   * Improved connection/driver helper hardening and warning cleanup.

 - Configuration:
   * Treated empty configuration values as unset in server/TLS initialization.
   * Aligned memory-unit defaults and documented rate-limit disabling via zero.
   * Improved detection of explicitly provided configuration parameters.

 - ADP:
   * Clarified the documented behavior of ns_adp_include argument passing.
   * Added regression-test coverage for the long-standing behavior that only
     explicitly supplied include arguments are visible to the included ADP.
   * Preserved the existing runtime behavior for compatibility.

 - Portability and build correctness:
   * Added compatibility guards for supported OpenSSL versions.
   * Fixed OpenSSL header inclusion issues.
   * Fixed compiler warnings related to const handling, alignment, casting,
     and format validation.
   * Improved macOS signal handling in driver/socket code.
   * Added fallbacks for platform-specific format macros where needed.

 - Tcl 9.1 compatibility:
   * Fixed NSV read-only hash lookups for Tcl 9.1 by using Tcl_FindHashEntry()
     instead of Tcl_CreateHashEntry(..., NULL).
   * Prevents accidental creation of uninitialized hash entries and fixes
     startup crashes in missing-array lookup paths such as nsv_array exists.

 - nscgi and environment handling:
   * Preserved case of parameter names in ns/environment/* sections, since
     these names are used as externally visible CGI environment variable
     names.
   * Fixed a NaviServer 5.0 regression where variables such as
     GIT_PROJECT_ROOT could be lowercased by configuration normalization.
   * Freed interpreter inline environment sets during nscgi cleanup.

 - ADP:
   * Allowed hyphens in registered ADP tag names after the first character.
   * Fixed startup failures for existing hyphenated registered tags such as
     listfilters-form.
   * Normalized ADP tagset fallback option parsing and improved related
     diagnostics and documentation.

 - Tcl filter handling:
   * Treated empty successful Tcl filter results as filter_return.
   * Restored the documented behavior of return -code return for Tcl filter
     procedures, while preserving the existing symbolic filter_ok,
     filter_break, and filter_return forms.

 - Connection and driver handling:
   * Honored connsperthread=0 as an unlimited connection-thread lifetime,
     matching the documented configuration semantics.
   * Closed accepted sockets when SSL_new fails during accept handling.
   * Released driver socket lists safely during shutdown.
   * Fixed per-socket progress-state cleanup.

 - HTTP and content parsing:
   * Kept HTTP message first-line length calculation precise.
   * Hardened content-type parameter parsing.
   * Fixed request-line logging when request structures are not available.

 - Memory-safety and cleanup fixes:
   * Fixed several leaks and cleanup paths found by static analysis, including
     invalid request registration, query-row handling, Tcl set transfer,
     parse-message error handling, task queue names, TLS filename startup
     handling, and HSM/OpenSSL signing contexts.
   * Added ns_malloc_nonzero for allocation paths that must reject zero-sized
     allocations explicitly.
   * Tightened initialization and NULL checks in server, auth, proxy, Tcl
     callback, and logging code.

 - Portability and sanitizer fixes:
   * Removed or isolated intentional unsigned wraparound in NSV
     bucket hashing, SHA1/MD5 transforms, UTF-8 validation, and CLS/SLS
     cleanup loops to keep UBSan/static-analysis output meaningful.
   * Preserved locale strings across setlocale calls.
   * Fixed use of the system locale.h header.
   * Corrected poll-event casts, websocket opcode masking, ns_inet_ntop buffer
     length handling, and several status/return-code type mismatches.
   * Improved fatal-signal handling by restoring the default disposition,
     unblocking the signal, and re-raising it to allow normal core-dump
     generation. This fixes a recursive logging loop in certain error conditions.


C API Changes:
--------------

 - Added public C-level support for native JSON parsing via Ns_JsonParse()
   and the associated Ns_JsonOptions configuration structure.

 - Extended the network driver API for HTTP/3/QUIC and other drivers with
   custom event loops:
   * Added NS_DRIVER_VERSION_6.
   * Added driver hooks for driver-owned event loops, response-header
     encoding, and client-certificate introspection.

 - Added public C-level support for mTLS and certificate/key configuration:
   * Added Ns_TLSClientCertMode.
   * Added TLS context creation APIs that support separate certificate/key
     files and client-certificate modes.

 - Added configuration helper APIs for detecting explicitly provided
   parameters and parsing enum-style configuration values.

 - Added helper APIs used by Tcl command implementations, including nested
   subcommand dispatch and object/table formatting helpers.

 - Added utility helpers for converting Tcl_DString values to Tcl objects,
   normalizing empty strings, strict numeric parsing, and UTF-8 code-point
   conversion.

 - Added or exposed socket/address helpers used by the updated driver and
   QUIC infrastructure.

 - Tightened const-correctness in several public structures, callback types,
   and function signatures. This may require source changes in external
   modules that implement affected callbacks or pass mutable data to APIs now
   declared as immutable.


Compatibility Notes:
--------------------

 - OpenSSL baseline:
   * Dropped support for OpenSSL versions older than 1.1.1.
   * Older OpenSSL versions continue to be supported in the NaviServer 5.0
     release branch.
   * NaviServer 5.1 continues to support OpenSSL 1.1.1, while adding and
     extending code paths for OpenSSL 3.x and later.

 - OpenSSL 3.x / 4.x compatibility:
   * Added provider-oriented OpenSSL 3.x code paths for selected crypto and
     TLS functionality.
   * Reduced reliance on deprecated OpenSSL APIs where possible.
   * Prepared parts of the TLS and crypto implementation for OpenSSL 4.x.

 - TLS protocol defaults:
   * When the TLS listener protocols parameter is omitted, NaviServer now
     applies a secure built-in default disabling SSLv2, SSLv3, TLSv1.0, and
     TLSv1.1.
   * An explicitly empty protocols value retains the previous behavior of
     leaving protocol selection to OpenSSL and the system crypto policy.

 - HTTP request parsing:
   * NaviServer now rejects several malformed or ambiguous request-framing
     combinations that may previously have reached application code.
   * Requests with both Content-Length and Transfer-Encoding are rejected.
   * Unsupported or malformed Transfer-Encoding and Content-Length values are
     rejected fail-closed.

 - HTTP/3 availability:
   * HTTP/3 support requires nghttp3 and OpenSSL 4.0 or newer.
   * OpenSSL 4.0 is required because NaviServer depends on QUIC APIs for
     retrieving peer-address information from QUIC connections, which is
     needed for normal server functionality such as access logging.
   * The HTTP/3 driver is experimental and disabled unless explicitly loaded.
   * Existing HTTP/1.x and HTTPS configurations remain unchanged when the
     HTTP/3 module is not used.

 - ns_sendmail configuration:
   * The canonical configuration section for the legacy ns_sendmail command is
     now ns/sendmail.
   * SMTP-related defaults were moved in the sample configurations from
     ns/parameters to ns/sendmail.
   * The historical ns/parameters settings for smtp* are still read as a
     compatibility fallback.
   * A deprecation warning is logged once when legacy SMTP settings from
     ns/parameters are used.
   * The legacy mailhost parameter is retained only as a fallback for
     smtphost; it is not promoted to the new ns/sendmail section.

 - Configuration parameter moves:
   * The reverse proxy mode parameter ns/parameters:reverseproxymode is
     deprecated. Use ns/reverseproxymode:enabled instead.
   * The historical reverse proxy parameter location remains supported as a
     compatibility fallback and produces a deprecation warning when used.
   * Per-server charset settings remain canonical under ns/server/$server;
     global ns/parameters values for outputcharset, urlcharset, and
     formfallbackcharset are supported as defaults for compatibility.

 - ns/environment/* configuration:
   * Parameter names in ns/environment/* sections are now preserved exactly,
     since they become CGI environment variable names.
   * Other configuration sections remain case-insensitive as before.

 - fastpath directory listings:
   * The default value of ns/server/$server/fastpath:directorylisting changed
     from simple to none. This security-hardening change avoids potential
     information disclosure when no index file is present and NaviServer would
     otherwise generate a directory listing.
   * Sites that intentionally rely on generated directory listings must now
     enable this explicitly by setting ns/server/$server/fastpath:directorylisting
     to simple or fancy.

 - nscgi interpreter configuration:
   * The legacy program(environment) interpreter notation remains accepted,
     but is deprecated in favor of the new Tcl-list syntax using program,
     environment, env, and argv fields.

 - API deprecations:
   * No new Tcl commands are currently listed as deprecated in the generated
     command index for this release.
   * No new C API deprecations are visible in the public header diff.
   * Configuration parameter deprecations are listed separately above.

 - Compatibility notes for C extensions:
   * Extensions implementing network drivers may need updates for
     NS_DRIVER_VERSION_6 when using the new driver-thread, header-encoding,
     or client-certificate hooks.
   * Extensions using changed callback typedefs may need source updates due to
     const-correctness changes, especially for Ns_LogFilter,
     Ns_UrlSpecificWalk, Ns_TaskCallback, and Ns_TclGetOpaqueFromObj.
   * Extensions using process execution APIs may need source updates because
     argv-style arguments are now declared as const char *const *.
   * Extensions using Ns_URL should treat URL component pointers as immutable.
   * Extensions using Ns_InflateBuffer() should check call sites, since the
     renamed argument now clearly represents an output buffer.


Tcl API Changes:
----------------

 - JSON and CBOR:

   * Added the 'ns_json' command family for parsing, generating, inspecting,
     and updating JSON values:
       ns_json isnull value
       ns_json keydecode string
       ns_json keyencode string
       ns_json keyinfo key
       ns_json null
       ns_json parse ?-output tclvalue|triples|set? ?-scan? ?-top any|container? ?-nullvalue value? ?-validatenumbers? ?-maxdepth integer? ?-maxstring integer? ?-maxcontainer integer? ?--? value
       ns_json value ?-type auto|string|number|boolean|null|object|array? ?-pretty? ?--? value

   * Added JSON triples subcommands for querying, updating, matching, and
     deriving schemas from parsed JSON data:
       ns_json triples gettype ?-path value? ?-pointer value? ?-indices? ?--? triples
       ns_json triples getvalue ?-path value? ?-pointer value? ?-indices? ?-output json|triples? ?-pretty? ?--? triples
       ns_json triples match -schema value ?-ignoreunsupported? ?--? triples
       ns_json triples schema ?-pretty? ?-required? ?--? triples ...
       ns_json triples setvalue ?-path value? ?-pointer value? ?-type auto|string|number|boolean|null|object|array? ?--? triples value

   * Added 'ns_getjson' for accessing parsed JSON request bodies:
       ns_getjson ?-output json|triples?

   * Added 'ns_cbor parse' for parsing CBOR input:
       ns_cbor parse ?-binary? ?-encoding hex|base64url|base64|binary? ?-scan? ?--? value

 - JWT:

   * Added 'ns_jwt' commands for decoding, encoding, and verifying JSON Web Tokens:
       ns_jwt decode token
       ns_jwt encode -alg value ?-key value? ?-jwk value? ?-secret value? ?-kid value? ?-typ value? ?-cty value? ?-extraheader value? ?-iss value? ?-sub value? ?-aud value? ?-exp value? ?-nbf value? ?-iat value? ?-jti value? ?extrapayload?
       ns_jwt verify ?-alg value? ?-key value? ?-jwk value? ?-jwks value? ?-secret value? ?-kid value? ?-requirekid? ?-verifyclaims? ?-aud value? ?-iss value? ?-sub value? ?-clockskew value? ?-now value? token

 - Cryptography:

   * Added generic key-management commands:
       ns_crypto::key generate -name value ?-group value? ?-outfile value?
       ns_crypto::key import -name value ?-from public|keypair? -params value ?-format raw|pem? ?-encoding hex|base64url|base64|binary? ?-outfile value?
       ns_crypto::key info ?-encoding hex|base64url|base64|binary? ?-passphrase value? -pem value
       ns_crypto::key priv ?-encoding hex|base64url|base64|binary? ?-passphrase value? -pem value
       ns_crypto::key pub ?-encoding hex|base64url|base64|binary? ?-format raw|pem? ?-passphrase value? ?-outfile value? -pem value
       ns_crypto::key type ?-passphrase value? -pem value

   * Added key-agreement commands:
       ns_crypto::agreement generate ?-name value? ?-group value? ?-outfile value?
       ns_crypto::agreement pub ?-passphrase value? ?-outfile value? -pem value
       ns_crypto::agreement derive ?-encoding hex|base64url|base64|binary? ?-passphrase value? -pem value -peer value

   * Added key encapsulation mechanism commands:
       ns_crypto::kem generate ?-name value? ?-group value? ?-outfile value?
       ns_crypto::kem pub ?-passphrase value? ?-outfile value? -pem value
       ns_crypto::kem encapsulate ?-encoding hex|base64url|base64|binary? ?-passphrase value? -pem value
       ns_crypto::kem decapsulate ?-encoding hex|base64url|base64|binary? ?-passphrase value? -pem value -ciphertext value

   * Added signature commands:
       ns_crypto::signature generate ?-name value? ?-group value? ?-outfile value?
       ns_crypto::signature pub ?-passphrase value? ?-outfile value? -pem value
       ns_crypto::signature sign ?-binary? ?-digest value? ?-id value? ?-encoding hex|base64url|base64|binary? ?-passphrase value? -pem value ?--? message
       ns_crypto::signature verify ?-binary? ?-digest value? ?-id value? ?-passphrase value? -pem value -signature value ?--? message

   * Added native UUID generation (RFC 4122 and RFC 9562):
       ns_crypto::uuid ?-version v4|v7?

     The default UUID version is v4, so ns_crypto::uuid is equivalent
     to 'ns_crypto::uuid -version v4'.  The existing ns_uuid command
     remains fully backward compatible and is implemented on top of
     ns_crypto::uuid.  New code may call ns_crypto::uuid directly to
     avoid the Tcl-level compatibility wrapper, while existing code
     using ns_uuid does not need to be changed.

   * Added EC public-key construction from explicit coordinates:
       ns_crypto::eckey fromcoords ?-binary? -curve value -x value -y value ?-format pem|der? ?-outfile value?

   * Updated several existing 'ns_crypto' command signatures to make required
     cryptographic inputs explicit, including options such as '-key', '-tag',
     '-salt', '-secret', '-info', and '-pem'.

   * Reworked 'ns_crypto::eckey' output handling to use explicit '-outfile'
     and '-format' options where applicable.

 - TLS, certificates, and client authentication:
    * Added certificate inspection:
       ns_certctl info cert

   * Added access to the client certificate of the current connection:
       ns_conn clientcert

   * Added detailed TLS/OpenSSL capability reporting:
       ns_info ssl ?-details?

   * Added '-key' support to TLS-capable HTTP client commands (use when private key is not included in certificate file)
       ns_http run ... ?-cert value? ?-key value? ... url
       ns_http queue ... ?-cert value? ?-key value? ... url
       ns_connchan open ... ?-cert value? ?-key value? ... url
       ns_connchan connect ... ?-cert value? ?-key value? ?-tls? host port

 - Configuration and server introspection:
   * Added ns_server charset for querying the effective charset settings of a
     server:
       ns_server ?-server server? charset ?output|url|formfallback?

   * When no charset kind is specified, the command returns all effective
     charset values as a dictionary.

   * The reported values reflect the fallback from global ns/parameters
     charset defaults to canonical per-server settings in ns/server/$server.

   * Extended ns_section:
       ns_section ?-update? ?-from sectionName? ?-set set? ?--? sectionName ?script?

 - HTTP, connection, and content handling:
   * Added access to the current connection content type:
        ns_conn contenttype

 - URL encoding:
   * Extended URL percent-encoding and decoding with 'fullpath' and 'fragment' modes:
       ns_urlencode ?-charset value? ?-part query|path|fullpath|fragment|cookie|oauth1? ?-uppercase? ?--? component ...
       ns_urldecode ?-charset value? ?-fallbackcharset value? ?-part query|path|fullpath|fragment|cookie|oauth1? ?--? string

 - Request privacy:
   * Added:
       ns_conn privacy

 - Driver diagnostics:
   * Added:
       ns_driver queues ?driver|spooler|writer?

 - Memory diagnostics:
   * Extended:
       ns_info meminfo
     to include optional tcmalloc textual and numeric counters when available.


Documentation Updates:
----------------------

 - Added generated configuration-parameter reference documentation.
 - Consolidated configuration sections across command, module, and manual
   pages.
 - Added or updated documentation for core modules, included modules, and
   selected external modules.
 - Added documentation for ns_json, ns_cbor, ns_jwt, ns_crypto extensions,
   mTLS, client certificates, and certificate inspection.
 - Added HTTP/3 / QUIC module documentation.
 - Added documentation for configuration directories and segmented
   configuration files.
 - Clarified ADP include argument passing behavior.
 - Added TLS certificate/key examples and mTLS examples.
 - Added Makefile support for generating and validating configuration-parameter
   documentation includes before building the manual.
 - Added optional documentation validation via VALIDATE_DOC=1.

Build System:
-------------

 - Reworked the Makefile around explicit core/module subdirectory
   groups and per-directory build targets.
 - Enabled parallel builds by default when the user did not explicitly request
   serial execution or provide a -j setting.
 - Added VERBOSE=1 support for showing recursive build commands.
 - Added build and install support for the new quic module.
 - Added generation of consolidated configuration files from ordered
   configuration fragment directories.
 - Added build targets for generated configuration-parameter documentation
   includes.
 - Updated distribution packaging to include the new conf/ configuration
   layout, generated configuration files, and configuration fragment
   directories.
 - Reworked installation directory handling using explicit directory targets.
 - Reworked certificate generation:
   * Added demo CA, server, and client certificate generation.
   * Added client certificate material for mTLS tests.
   * Skipped certificate generation gracefully when OpenSSL support is not
     configured.
   * Avoided installing private-key, CSR, serial, and extension files as demo
     certificates.
 - Improved distclean to work more reliably after generated build files have
   already been removed and to clean generated certificate material.
 - Updated static-analysis support to include the quic sources and to write
   cppcheck output to a dedicated log file.
 - Added nghttp3 detection for HTTP/3 / QUIC support.
 - Added support for overriding nghttp3 detection via configure arguments or
   environment variables.
 - Raised the minimum supported OpenSSL version to 1.1.1.
 - Added conditional support for OpenSSL 3.x/4.x functionality.
 - Added build guards so NaviServer can still be compiled when optional
   HTTP/3/QUIC dependencies are not available.
 - Updated configuration examples and split OpenACS configuration fragments.


Regression Tests:
-----------------

 - Extended the number of regression test cases from 2850 to 3543 (+693).
 - Added regression tests for native JSON parsing, generation, triples, schema
   derivation, and schema matching.
 - Added regression tests for JSON request-body handling.
 - Added regression tests for JWT encode/decode/verify workflows.
 - Added regression tests for crypto key handling, signatures, KEM, agreement,
   UUIDs, and OpenSSL capability-dependent behavior.
 - Added regression tests for mTLS/client-certificate handling.
 - Added regression tests for ADP include argument handling.
 - Added HTTP/3 / QUIC tests where supported by the build environment.
 - Added platform and OpenSSL capability constraints for tests that depend on
   specific Tcl or OpenSSL features.
 - Standardized the test environment locale for regression-test runs.
 - Reworked test certificate generation to provide CA, server, and client
   certificates for TLS and mTLS tests.
 - Extended the GitHub regression test suite to include older Ubuntu
   (20.04, with OpenSSL 1.1.1), FreeBSD and OpenBSD, covering Tcl versions
   from Tcl 8.5 to Tcl 9.1b0.


**********************************************************************
# NaviServer 5.0.5, released 2026-05-28
**********************************************************************

 64 files changed, 3515 insertions(+), 1876 deletions(-)

Bug Fixes
---------

 - Networking / IP Address Handling:
   * Fixed classification of non-public IP address ranges.
   * Corrected the IPv6 unique-local range from fd00::/8 to fc00::/7.
   * Corrected the IPv4 link-local range from 69.254.0.0/16 to
     169.254.0.0/16.
   * Improved handling of IPv4-mapped IPv6 addresses in address masking,
     matching, and CIDR parsing.
   * Made IPv4 and IPv4-mapped IPv6 comparisons behave consistently in
     ns_ip matching and related internal address operations.

 - TLS / nsssl:
   * Added support for explicit client CA configuration via clientcafile
     and clientcapath (fixes nsssl configurations with "verify true"
     in nsssl section)
   * Ensured client CA locations are loaded into OpenSSL verification
     contexts when client certificate verification is enabled.
   * Advertised configured client CA names to clients during TLS handshakes.
   * Applied client CA configuration consistently to dynamically created
     TLS contexts, including virtual-host certificate contexts.
   * Improved diagnostics for TLS context creation, certificate loading,
     OCSP stapling activation, and disabled protocol versions.
   * Improved client certificate verification handling after completed
     TLS handshakes.
   * Fixed send-error accounting in nsssl by preserving OpenSSL error
     reasons on failed send operations.
   * Added a Darwin-specific socket workaround for writable poll events
     where no data can actually be written.

 - ns_set:
   * Fixed pointer relocation during ns_set growth when the backing
     Tcl_DString buffer moves.
   * Corrected value appending and replacement logic to keep field name
     and value pointers valid after reallocations.
   * Added Ns_SetClearValues() support to compact set storage and release
     excess allocation where appropriate.
   * Improved debug logging and assertions around ns_set resizing and
     data movement.

 - ADP:
   * Improved regression coverage for ns_adp_include argument passing.
   * Adjusted ADP test expectations to tolerate platform- and formatting-
     dependent output differences.
   * Added tests for included ADP pages receiving and exposing argv values.

 - HTTP / Request Parsing:
   * Simplified internal header parsing by removing the obsolete header
     case-disposition argument from Ns_ParseHeader().
   * Updated all internal callers to use the simplified Ns_ParseHeader()
     signature.
   * Kept parsed header handling aligned with NaviServer 5's default
     case-insensitive header behavior.
   * Improved robustness of HTTP limit tests where platforms differ in
     whether the client receives a normal error response or an early
     connection failure.

 - Core:
   * Improved behavior of ns_conn isconnected when connections are already
     closed or detached.
   * Added defensive assertions for iovec counts in socket send/receive
     operations.
   * Cleaned up unused arguments and platform-specific branches in socket
     defer-accept handling.
   * Improved condition-variable timeout diagnostics.
   * Reduced tracing noise from TclOO internals by excluding the ::oo
     namespace from nstrace.

 - Crypto:
   * Adjusted ECDSA signing code to use the expected integer digest length
     type for OpenSSL compatibility.


Compatibility and Platform Fixes
--------------------------------

 - OpenSSL Build Detection:
   * Reworked --with-openssl handling in configure logic.
   * Added support for --with-openssl=DIR and
     --with-openssl=INCLUDEDIR,LIBDIR.
   * Preferred absolute OpenSSL library paths when an explicit prefix or
     library directory is supplied, reducing accidental linkage against
     unrelated system OpenSSL libraries.
   * Improved configure failures when explicit OpenSSL paths are invalid
     or incomplete.

 - Tcl:
   * Updated CI coverage to Tcl 8.6.18 and Tcl 9.0.3.
   * Improved OpenACS sample configuration lookup for Tcl 9 thread library
     names.
   * Produced clearer configuration errors when the Tcl thread library is
     not found.

 - BSD / macOS:
   * Avoided OpenBSD rand() warnings in nsthread tests by using
     arc4random_uniform() on BSD-derived platforms and macOS.
   * Kept rand()-based fallback behavior for other platforms.

 - C API:
   * Removed the obsolete Ns_HeaderCaseDisposition enum.
   * Simplified Ns_ParseHeader() by dropping the case-conversion argument.
   * Changed Ns_SockaddrMask() and Ns_SockaddrMaskBits() to return a
     boolean success value, allowing callers to detect invalid address
     family combinations.


Configuration Updates
---------------------

 - Sample Configurations:
   * Added modular network configuration fragments for NaviServer and
     OpenACS deployments.
   * Introduced shared ns/driver/common defaults for HTTP and HTTPS
     driver configuration.
   * Used ns_section -from and -update to reduce duplication between
     HTTP and HTTPS driver sections.
   * Added Docker-aware host:port mapping support for published container
     ports.
   * Ignored wildcard "any" addresses when building server host mappings.
   * Added detailed comments for driver limits, timeouts, backlog,
     keep-alive behavior, upload spooling, writer threads, and TCP tuning.
   * Added commented client certificate configuration examples for nsssl.

 - OpenACS Configuration:
   * Added documented client certificate parameters for HTTPS:
     verify, clientcafile, and clientcapath.
   * Improved Tcl thread-library discovery for Tcl 9 installations.


Documentation Updates
---------------------

 - nsssl:
   * Documented the certificate parameter as required.
   * Clarified certificate chain ordering and PEM file expectations.
   * Documented runtime certificate reload via HUP.
   * Improved documentation for ciphers, TLS 1.3 ciphersuites, and
     protocol selection.
   * Added detailed documentation for verify, clientcafile, and
     clientcapath.
   * Clarified that client certificate verification currently applies
     at driver level and is inherited by virtual-host TLS contexts.

 - ns_adp_*:
   * Improved documentation for ns_adp_argc, ns_adp_argv,
     ns_adp_bind_args, and ns_adp_include.
   * Clarified ADP include argument handling and examples.

 - ns_ip:
   * Updated documentation for IP matching and classification behavior,
     including IPv4-mapped IPv6 handling.

 - ns_parseheader:
   * Updated documentation for the simplified ns_parseheader /
     Ns_ParseHeader interface.
   * Removed references to obsolete header case-conversion behavior.

 - README:
   * Clarified Tcl version support for NaviServer 5 and Tcl 9.
   * Added documentation for --with-openssl forms and behavior.
   * Clarified GitHub checkout build instructions and documentation
     generation requirements.

 - NEWS:
   * Reformatted existing NaviServer 5.0 release notes to use plain
     ASCII bullets and section headings consistently.


Build System
------------

 - Added install-sf-doc target for installing generated documentation
   into a local SourceForge documentation tree.
 - Made common build command variables overridable via ?=, including
   RM, MKDIR, CP, LN, MV, CAT, CHMOD, CHOWN, and OPENSSL.
 - Replaced sudo-based log-directory permission checks with su-based
   checks for better portability.
 - Updated .gitignore for generated helper binaries, local dump files,
   and test access logs.


Security and Trust Store Updates
--------------------------------

 - Updated bundled ca-bundle.crt from Mozilla certificate data as of
   2026-02-11.
 - Updated CA extraction metadata and source URL.
 - Removed expired or obsolete root certificates and refreshed the
   bundled trust material used for HTTP client certificate validation.


Tests
-----

 - Extended ns_ip tests for corrected CIDR handling and IPv4/IPv6
   matching behavior.
 - Added regression coverage for IPv4-mapped IPv6 address handling.
 - Updated ADP include tests for argument propagation and nested include
   behavior.
 - Improved HTTP tests for platform-dependent connection failure behavior.
 - Updated configuration tests to match revised output and defaults.
 - Adjusted test names and expected results for consistency.


**********************************************************************
# NaviServer 5.0.4, released 2026-01-23
**********************************************************************

 28 files changed, 1771 insertions(+), 974 deletions(-)

Bug Fixes
---------

 - ADP:
   * Fixed ADP tag registration to strictly validate tag names.
     Invalid characters in start tags are now rejected, and end tags
     must exactly match the corresponding start tag.
   * Prevents malformed ADP registrations that previously could lead
     to runtime errors.

 - Cache:
   * Fixed synchronization between configured cache -maxsize and the
     effective cache size.
   * Ensured that changes via ns_cache_configure -maxsize are applied
     immediately to the underlying cache.
   * Corrected ns_cache_stats output to accurately reflect the
     configured cache memory budget.

 - Networking / HTTP:
   * Fixed handling of Docker container mappings when containers resolve
     to multiple IP addresses.
   * Ignored wildcard ("any") IP addresses when building HTTP/HTTPS
     server whitelists.
   * Avoided redundant IPv4 binds already covered by dual-stack IPv6
     wildcard binds.
   * Fixed optional ID parsing in "ns_http list" and "ns_http stats"
     (regression in NaviServer 5.0.0-5.0.3).

 - nscp:
   * Restored proper termination of the nscp command loop via the
     "exit" command.
   * Correctly enforced the allowLoopbackEmptyUser setting when enabled.

 - Core:
   * Fixed an overlap-accounting bug in ns_fseekchars affecting both
     small and large files.
   * Prevented truncation of disk-spooled multipart uploads.
   * Corrected condition checks in ns_internalredirect.
   * Fixed an off-by-one microsecond overflow in Ns_AdjTime() that could
     trigger fatal thread errors.
   * Prevented propagation of harmful negative timeout values in driver
     threads.


Compatibility and Platform Fixes
--------------------------------

 - Windows:
   * Fixed Tcl tempfile handling on Windows.
   * Resolved several MSVC build and runtime issues (buffer sizing,
     stack corruption, array handling).
   * Updated MSVC and MinGW build logic for improved reliability.

 - Tcl:
   * Improved forward compatibility with Tcl 9 by replacing uses of -1
     with TCL_INDEX_NONE.
   * Preserved Tcl 8.5 compatibility by skipping tests requiring newer
     Tcl features.

 - OpenSSL:
   * Hardened OCSP feature detection to avoid partial activation with
     incomplete OpenSSL 1.1.1 variants.
   * Enabled OCSP support only when building against OpenSSL 3 or newer.
   * Centralized OpenSSL feature detection for consistent cross-version
     behavior.

 - BSD Platforms:
   * Added explicit NetBSD linker rules and clarified pthread/math
     linkage across BSD variants.


Documentation Updates
---------------------

 - Clarified ADP registration semantics and calling conventions.
 - Improved cache documentation (memory budget vs. entry count and
   eviction behavior).
 - Fixed and clarified examples for IPv6 parsing, percent-encoding,
   and configuration files.
 - Improved documentation for ns_cond timeout semantics, ns_http
   callbacks and limits, ns_totp/ns_hotp, ns_ip inany, and NSCP
   configuration and security defaults.
 - Numerous typo fixes, wording improvements, and cross-reference
   cleanups.


Build System
------------

 - Replaced wget with curl for helper downloads to improve portability.
 - Fixed Makefile indentation issues that caused CI failures.
 - Added missing build variables and cleaned up deprecated build paths.
 - Improved compiler warning hygiene and attribute correctness.


Tests
-----

 - Extended regression coverage for ADP tag validation, cache maxsize
   reporting, multipart uploads (including MD5 verification),
   UTF-8 validation, ns_ip inany, and ns_internalredirect.
 - Improved test robustness across platforms (whitespace, collation,
   curl boundary differences).
 - Fixed cross-compilation and deprecated-test failures.


**********************************************************************
# NaviServer 5.0.3, released 2025-09-26
**********************************************************************

 8 files changed, 83 insertions(+), 70 deletions(-)

Bug Fixes:
----------

 - tls: Centralized OpenSSL feature detection and simplified
   build-time guards.  OpenSSL version and capability checks have been
   moved into a dedicated header (nsopenssl.h) and normalized to
   presence-style macros (HAVE_OPENSSL_*). This eliminates a mix of
   legacy macros and makes code paths for TLS features (such as OCSP,
   DH auto-parameters, and read-buffer support) consistent and easier
   to maintain. This fixes a bug introduced in 5.0.2. (commit 650f470)

Compatibility and Platform Fixes:
---------------------------------

  - build(make): Replaced wget with curl for downloading build
    helpers.  Network fetches for config.guess, config.sub, and
    ca-bundle.crt now use curl, which is more portable across
    platforms and already available in NaviServer's toolchain
    (e.g. for testing). (commit 336c91a)

Notes:
------

  This is a bug-fix and stability release addressing a regression in
  5.0.2 and improves portability.


**********************************************************************
# NaviServer 5.0.2, released 2025-09-23
**********************************************************************

 28 files changed, 316 insertions(+), 101 deletions(-)

Bug Fixes:
----------

 - ns_fseekchars: Fixed a buffer-overlap accounting bug that could
   lead to incorrect search results when reading across internal
   buffer boundaries.  Depending on file size and buffer
   configuration, both small and large files could be
   affected. (commit 39f89379)

 - ns_internalredirect: Corrected the logic condition in
   NsTclInternalRedirectObjCmd() that previously prevented redirects
   from executing. The connection requirement check now correctly
   proceeds only when NsConnRequire() succeeds.  Many thanks to Zoran
   Vasiljevic for identifying and fixing this bug.  (commit ddb4fd6f7)

 - nscp: Restored proper loop termination in EvalThread() via the stop
   variable. In NaviServer 5.0.0-5.0.1, the loop could only be
   terminated via Ctrl-D; it now exits cleanly when the Tcl exit
   command is issued.  (commit 82708261)

 - ns_cond wait: Clarified and fixed timeout handling logic - a zero
   timeout now behaves as an indefinite wait, matching long-standing
   but undocumented behavior. Ensures full backward
   compatibility. (commit aedfad86)

 - ns_conn flag definitions: Fixed overlapping bitmask assignment for
   NS_CONN_SOCK_WAITING to use a unique non-conflicting bit
   value. (commit cbb89147)

 - OpenSSL/OCSP: Enabled OCSP support only for OpenSSL 3+ to avoid
   partial or incomplete feature activation under certain OpenSSL 1.1.1
   variants.  (commit 90a08ddc)

Compatibility and Platform Fixes:
---------------------------------

 - Tcl 9 API compliance: Replaced deprecated -1 string length
   arguments with TCL_INDEX_NONE in multiple modules (nscgi, adpparse,
   conn, driver, info, set, nsproxy). Improves forward compatibility
   with Tcl 9. (commit 3f9fbad42)

 - NetBSD support: Added explicit build support and clarified
   pthread/math linkage rules for BSD variants (FreeBSD, OpenBSD,
   NetBSD). (commit 9adbeab9)

 - MSVC math header handling: Improved conditional inclusion of
   <math.h> for various MSVC versions. (commit 54835f6b)

Documentation Updates:
----------------------

 - ns_cond wait: Updated manpage to clearly describe timeout semantics
   (no timeout vs. zero vs. positive). (commit aedfad86)

 - ns_totp / ns_hotp: Improved documentation for TOTP/HOTP usage and
   examples.  (commit 55fe0cc0)

Build System:
-------------

 - OpenSSL detection: Simplified and corrected OCSP feature detection
   in m4/openssl.m4. (commit 90a08ddc)

Tests:
------

Added regression tests for:

 * ns_internalredirect correctness and redirect flow (commit a13e985f)
 * ns_fseekchars overlap handling (commit 3d1cd941)
 * multipart upload MD5 verification and boundary handling (commit 3d7ff1e5)

Notes:
------

  This is a bug-fix and stability release addressing several
  regressions introduced with NaviServer 5.0.0 and improving OpenSSL
  compatibility, Tcl 9 readiness, and platform portability.

  No configuration changes are required when upgrading from NaviServer
  5.0.1.


**********************************************************************
# NaviServer 5.0.1, released 2025-09-23
**********************************************************************

 33 files changed, 463 insertions(+), 129 deletions(-)

Bug Fixes:
----------

  - Prevented tail truncation of disk-spooled file uploads under
    certain boundary conditions.

  - Fixed potentially harmful negative timeout calculation in driver
    thread by ensuring safe default and assertions

  - Fixed incorrect return type in TLS context initialization error
    path (TCL_ERROR instead of NS_ERROR).

  - connchan: Fixed potential NULL dereferences with debug mode.

  - Strengthened UTF-8 validation in Ns_Valid_UTF8():
    * Added stricter checks for continuation bytes
    * Prevented overlong encodings and surrogate ranges
    * Improved diagnostic messages and error reporting

  - Corrected Windows/MSVC build issues:
    * Adjusted 'nargs' type in SetCreateObjCmd() to avoid stack
      corruption warnings
    * Fixed buffer size in _mktemp_s() usage
    * Made ns_mkdtemp() visible in Windows builds
    * Corrected Ns_SockConnectUnix() mistype in Windows build
    * Updated ns/interps/CGIinterps for Windows compatibility
    * Provided TCLSH_PROG for Makefile generation
    * Improved handling of EXEEXT and MINGW-specific defines

  - Fixed build system bugs:
    * Corrected use of tabs in Makefiles to avoid GNU make errors
    * Fixed cross-compilation test execution failures
    * Updated MSVC Makefiles for modern builds

  - Fixed test suite issues:
    * Skipped new tests requiring "lmap" when running under Tcl 8.5
    * Added comprehensive regression tests for UTF-8 validator
    * Adapted "ns_strcoll" tests for macOS Sequoia collation order changes

Documentation and Configuration:
--------------------------------

  - Clarified default values and meaning of "schedsperthread" and
    related scheduling parameters in sample configs and docs.

  - Minor corrections in comments and error messages for platform-specific
    builds (e.g., MINGW).

Notes:
------

  - This is a bug-fix only release for the 5.0 branch.
  - It contains selected backports from the head branch that improve
    robustness, portability (especially Windows/MSVC), and test coverage,
    but introduces o new features.


**********************************************************************
# NaviServer 5.0.0, released 2025-07-08
**********************************************************************

 520 files changed, 78805 insertions(+), 32992 deletions(-)

New Features:
-------------

Security Enhancements

  - Security by Default when NaviServer is used as an HTTP client (ns_http and ns_connchan)
    All HTTP client requests now validate the peer server certificate by default.
    * Introduced the -insecure flag to bypass validation in trusted scenarios.
    * Bundled a ca-bundle.crt with well-known root certificates for out-of-the-box verification support.

    * Fine-Grained Validation Management:
      + Configure validation exceptions in the httpclient section to allow specific
        certificate issues (e.g., self-signed certs) for defined IP ranges.
      + Define a directory for storing rejected certificates, enabling later review,
        manual trust decisions, or audit trails.
      + For details, consult the admin-config manual.

  - Certificate Management
    Added new commands:
    * ns_certctl list - List loaded certificates.
    * ns_certctl reload - Reload certificates at runtime.

  - Pluggable Authorization Framework
    * Introduced flexible, scriptable request- and user-level authorization:
    * Supports multiple authorization handlers ("authorities") with ordered evaluation.
    * Handlers can return continuation codes (TCL_OK, TCL_BREAK, TCL_RETURN)
      to control the authorization chain.
    * New Tcl commands:
      + ns_auth request - Evaluate configured request-level auth handlers.
      + ns_auth user - Evaluate user-level authorization logic.

  - Improved Reverse Proxy Trust Management
    * Define trusted upstream proxies via CIDR ranges.
    * Configurable handling of X-Forwarded-For chains, including:
      + Skipping non-routable addresses.
      + Alternative resolution strategies.
    * Improves accuracy and security of client IP logging (e.g., in access.log).
    * For implementation details, see commit ab23158ece.

  - Argon2 Password Hashing New command: ns_crypto::argon2
    Provides support for modern, secure password hashing.


User Interface and HTML Improvements
------------------------------------

  - Modernized Default Start Page
    * Redesigned layout with responsive and accessible design.
    * Added modal dialog for password updates.
    * Improved security guidance for publicly exposed installations.
    * Installer now fetches resources from GitHub (previously Bitbucket).
  - Dark Mode Support
    * Automatically respects system preferences via the prefers-color-scheme media query.
    * Supported across modern versions of Windows, macOS, iOS, and Android.
  - Consistent Visual Styling
    * Unified look and feel across:
      + Default start page
      + NaviServer documentation
      + nsstats module interface


Configuration and File Management
---------------------------------

  - Configuration via environment variables
    * Added ability to pull in environment variables with a certain prefix as
      configuration variables for configuration files (new command
      ns_configure_variables). This helps configuration significantly for
      container-based deployments, where ports etc. have to be adjusted on
      standardized configuration files.

  - New File Location Options
    * Unified log path resolution via logdir or serverdir.
    * Moved serverdir definition from fastpath to the top-level server section;
      it now acts as the root for both logdir and page directories.
    * Added bindir parameter for custom binary module and nsproxy worker locations.

  - Improved Log Configuration
    * Relative log file paths are now resolved consistently based on:
      + serverrootproc (for mass virtual hosting), or
      + serverdir.
    * Supports dynamic log file naming (e.g., using Host header) for per-vhost logging.
    * Log rotation now applies across multiple log targets.
  - Improved Section Parameter Updates
    * New -update flag for ns_section, allowing ns_param to overwrite previously
      defined values rather than appending.


Proxy Features
---------------

  - Reverse Proxy Integration
    * The reverse proxy module is now built into the NaviServer core.
    * Leverages improvements in ns_http, including:
      + Persistent connections
      + Streaming request handling
    * New features:
      + -use_target_host_header flag for ::revproxy::upstream to control Host header forwarding.
      + Configurable transport mechanism using either ns_http or ns_connchan.
      + Support for backend connections via Unix domain sockets.

  - Forward Proxy Implementation
    * Base implementation included, built on the same scalable architecture as the reverse proxy.
    * Full support for the HTTP CONNECT method:
      + Enables tunneling HTTPS connections through the proxy.
      + Eliminates the need for insecure plaintext fallbacks.


Additional Functional Improvements
----------------------------------

  - Case Insensitive ns_sets
    * Optionally define ns_set to be case insensitive.
      Many usages are per definition case insensitive (header fields,
      configuration values, SQL attribute names, ...).
      Has correctness and performance impacts.

  - Unix Domain Socket Support
    * Both ns_http and ns_connchan now support connections via Unix domain sockets.

  - Multibyte HTML Entity Support
    * ns_striphtml and ns_unquotehtml now correctly decode multibyte numeric HTML entities.

  - New Log Severities
    * Security - For security-related events.
    * Deprecated - For usage of deprecated features (e.g., API calls, parameters).

  - TclPro Debugger Support
    * Significantly improved integration with the TclPro debugger.
    * Resolved missing file references and corrected documentation.
    * See the ns_adp_debug manual for usage.

  - Tcl 9 Compatibility
    * Internal updates to support Tcl 9 features and constraints.
    * Support for Tcl command argument counts >2^31.

  - License Upgrade
    * Changed from MPL 1.1 + GPL to MPL 1.2.
    * Announced previously on the mailing list and Tcl forums.


Tcl API Changes
---------------

  - ns_cache
    * New option cachingmode: Accepts full or none to toggle caching behavior.

  - ns_configsection
    * New option -filter: Filters variables by unread, defaulted, or defaults.

  - ns_configure_variables
    * New command to pull in configuration variables from environment variables
      (for use in configuration files)

  - ns_conn
    * General enhancements:
      * ns_conn host, ns_conn port, ns_conn protocol: Now return appropriate
        values for all request types (not limited to forward proxy requests).
    * New subcommands:
      * ns_conn target: Returns the complete request target, including query parameters,
                        from the HTTP start line.
      * ns_conn fragment: Returns the fragment identifier (after #) if present.
      * ns_conn urldict: Parses the request URL into a Tcl dictionary for structured access.
      * ns_conn host: Supports an optional default value if the host is not determined.
      * ns_conn details: Returns a dictionary with driver-specific connection metadata.

  - ns_connchan
    * Security and diagnostics improvements:
      * ns_connchan debug: Set or query the debug level.
      * ns_connchan connect / ns_connchan open: Now accept additional security-related
        options: -cafile, -capath, -cert, -hostname, -insecure, -driver, and -unixsocket.
      * ns_connchan status: Added -server option for multi-server introspection.
      * ns_connchan write: Now performs buffered writes.
    * More detailed timeout handling

  - ns_driver
    * info, names, stats, and threads support the -server option to allow multi-server diagnostics.

  - ns_http
    * Connection handling and introspection:
      * Persistent HTTP connections supported via the keepalive option in httpclient configuration.
      * Introduced support for multiple task threads.
      * Streaming response support for incremental data handling (useful for large file transfers
        and LLM interaction).
      * Default timeout configuration for requests.
      * New callbacks: response_header_callback and response_data_callback.
      * Renamed -donecallback to -done_callback (old name deprecated).
      * Added support for informational HTTP status codes (e.g., 100 Continue).
      * New subcommands:
        + ns_http keepalives: Displays active persistent connections.
        + ns_http taskthreads: Provides insight into HTTP client threads.
      * Major internal refactoring of tclhttp.c for modularity and maintainability.

  - ns_ictl
    * getmodules: Now supports the -server option for per-server introspection.

  - ns_info
    * Added subcommands:
      + argv: Returns the original argument vector.
      + bindir: Returns the binary directory path.
      + buildinfo: Displays build-time config and version info.
      + logdir: Path to the log directory.
      + meminfo: Displays memory statistics (when using tcmalloc).

  - ns_ip
    * Added subcommands:
      + inany: Checks if an IP matches any configured address.
      + properties: Returns metadata about configured IPs.
      + public: Determines if an IP is publicly routable.
      + trusted: Checks if an IP is trusted.
      + valid: Validates IP syntax.
    * These enhancements supersede the need for ns_subnetmatch.

  - ns_issmallint
    * New command to check if a value is a valid small integer (replaces the old,
      now deprecated issmallint).

  - ns_logctl
    * New subcommand grep: Searches log files with pattern matching,
      stripping color codes and handling line continuations.

  - ns_register* Enhancements
    * All ns_register_* commands now support the -constraints option, enabling context-sensitive behavior.
    * New command: ns_register_auth allows registration of user- and request-level authorization handlers.

  - ns_server
    * New subcommands:
      + authprocs: Lists registered request/user auth procedures.
      + hosts: Lists registered hostnames for the server.
      + logdir: Returns the server log directory.
      + realm: returns or sets the realm of the server
      + serverdir: Returns the base directory for the virtual server
        (-effective returns the resolved runtime path).
      + vhostenabled: Returns a boolean indicating virtual hosting status.
    * ns_server mapped: New option -all returns a dict with handler and pool info.

  - ns_set
    * Case-insensitive support:
      + New -nocase flag for ns_set create and related operations.
      + Deprecated the i* subcommands (e.g., iget, ifind) in favor of unified interface.

    * Multi-valued key support:
      + -all option retrieves all values for a given key in ns_set and ns_config.

    * New subcommands:
      + format: Pretty-prints the set contents.
      + stats: Returns memory usage statistics.

    * delkey: Now returns a boolean success flag.

    * Internal improvements:
      + Refactored ns_set internals using dense storage for lower memory use and better cache locality.
      + Replaced deeply nested switch logic with modular, maintainable code.

  - ns_thread
    * Unified thread creation:
      + Use ns_thread create for all thread types.
      + Deprecated begin and begindetached to align with ns_cond, ns_mutex,
        and ns_sema usage.

  - ns_urlspace
    * Wildcard matching now supports path-segment-level matches (previously
      limited to leaf nodes).
    * Applied improved matching in nscgi to support directory-wide CGI mapping.
    * Renamed option -contextfilter to -constraints in ns_urlspace set/unset
      to match the new registration API.


Database Enhancements
---------------------
  - ns_db info: Returns a dictionary of metadata for a given DB handle.
  - ns_dbpooldescription: Renamed from the previous ns_pooldescription for consistent naming.
  - ns_db rowcount: Fixed in this release to return actual row counts.


New Utilities
-------------
  - ns_fseekchars: Efficiently scans a stream for a string (e.g., for multipart/form-data parsing).
  - ns_joinurl: Constructs well-formed URLs from path components.
  - ns_mkdtemp: Creates a unique temporary directory (POSIX-style mkdtemp()).
  - ns_parsehtml: Parses HTML fragments into a structured Tcl dict.
  - ns_parsemessage: Parses MIME-style messages (e.g., emails or HTTP headers).
  - ns_percentencode / ns_percentdecode: Replace deprecated ns_urlencode and ns_urldecode
    for robust URL-safe encoding/decoding.


Changes in Core Modules
-----------------------

nscgi
  - New command: ns_register_cgi for dynamic CGI handler registration (supports -noinherit, -path, etc.).
  - Supports unregistration via ns_unregister_op.
  - New environment variables: SCRIPT_FILENAME, REQUEST_URI.
  - Refactored to support major web apps (e.g., WordPress, Joomla).
  - See commit 36027b70215 for implementation details.

nscp
  - Integrated with new authorization system (e.g., via nsperm users).
  - New command nscp users: Lists registered users for nscp authentication.

nsperm
  - Acts as a pluggable authorization provider for request/user scopes.
  - New config parameter: allowLoopbackEmptyUser - permits unauthenticated loopback access when enabled.
  - Added support for setting default server start pages and nsstats.

nsproxy
  - New subcommand: ns_proxy workers-provides detailed runtime info on proxy worker processes.


Bug Fixes
---------

Stability and Crash Resolutions
-------------------------------

  - Addressed multiple potential crash scenarios:
    * Robust handling of HTTP CONNECT requests.
    * Fixed crashes caused by missing or empty argument lists in commands such as ns_filestat,
      ns_sockcallback, and ns_ictl oncleanup.
    * Prevented crash in ns_log when invoked with an empty message.
    * Resolved a 24-year-old bug in Ns_AdjTime() that could lead to fatal errors due to
      microsecond overflow in multithreaded environments.
    * Fixed crash in ns_conn copy when operating on empty content.
    * Prevented crash in ns_sema release with invalid semaphore counts.
    * Corrected off-by-one error in ns_adp_bind_args that could access uninitialized Tcl_Obj values.
    * Fixed crash in ns_inet_ntop due to unsafe memory operations with overlapping regions
      (notably on aarch64 with musl).
    * Resolved crash in Ns_SetIUpdateSz() caused by case mismatch in header keys with the legacy C API.
    * Fixed crash during nscp startup when the users section was not configured.
    * Prevented crash in debug mode when the Host: header could not be mapped to a virtual server
      and the driver was installed locally.
    * Avoided crash when launching nsd with -c and -t options and no home parameter defined.
    * Fixed crash during computation of ns_conn location when the network driver was not
      globally installed (global installation now recommended).
    * Fixed crash due to self-destructive header replacement when ns_conn outputheaders
      are passed via ns_respond ... -headers ...

Functional Correctness and Logic Fixes:
---------------------------------------

  - ns_conn status: Fixed issue where updated status codes were silently ignored.
  - ns_conn doneCallback: Ensured this callback is always invoked in ns_http.
  - nsv_dict get: Fixed a memory leak in value retrieval.
  - ns_conn peeraddr: Resolved race condition in pipelined requests that
    could yield incorrect peer addresses.
  - ns_cache_eval -force: Fixed race condition that could produce obsolete results.
  - ns_sema create: Corrected handling of initial count values (e.g., 1000).
  - ns_trim: Fixed spacing logic to trim only leading and trailing whitespace, preserving internal spacing.
  - ns_config -int: Corrected fallback behavior when invalid values are supplied,
    now correctly using documented defaults.
  - ns_sockcallback: Now gracefully handles missing arguments.
  - ns_socknread: Fixed inaccurate results for buffered connections.
  - ns_crypto::aead::encrypt/decrypt: Restored compatibility with OpenSSL 1.1.1.
  - Fixed incorrect parsing of encoded backslashes in URLs.
  - Ns_StrTrimRight(): Corrected UTF-8 handling in right-side string trimming.
  - Fixed ns_conn location when running behind a reverse proxy to always returns a value,
    even in broken configurations.

OpenSSL fixes
-------------
  - Added support for detecting and validating OCSP Must-Staple and AIA presence
    in certificates. Without that, NaviServer might crash, when OCSP is turned on,
    and NULL values are passed for AIA URLs (letsencrypt)
  - Introduced stable output buffers for send operations to support retries
    after SSL_ERROR_WANT_WRITE, preventing connection failures under high load.
  - Improved error handling in OpenSSL integration by draining the error stack via DrainErrorStack().

HTTP Client Fixes
-----------------
  - ns_http:
    * Reordered initialization in NsInitServer() to ensure submodules
      can access a fully configured server state.

HTML and ADP Parsing Fixes
--------------------------
  - ADP Parser:
    * Enhanced support for quoted > characters inside attribute values, aligning with modern HTML parsing rules.
  - return-notice handling:
    * Suppressed spurious error messages when fallback ADP templates are processed outside of a full ADP context.
  - ns_striphtml:
    * Fixed long-standing bug where adjacent HTML entities were incorrectly decoded;
      only the first entity was processed.

Logging and Diagnostics Fixes
-----------------------------
  - Fixed misleading log output when dynamically changing extended headers via
    ns_accesslog extendedheaders ....
  - Improved error messages when port binding fails due to conflicts with driver assignment.
  - Fixed off-by-one error in the virtual server port configuration logic.
  - Clarified or corrected multiple logging messages across modules for better diagnostics.

nscgi Module Fixes
-------------
  - Fixed file upload failures when uploads were internally spooled by NaviServer -
    previously returned 500 errors.
  - Corrected processing of CGI script exit codes not 0.
  - Fixed hostname and port reporting for SERVER_NAME.

Database Fixes
---------------
  - ns_db rowcount: Fixed regression where the row count logic was not invoked, rendering the command a no-op.

Build and Compatibility Fixes
  - Suppressed obsolete --enable-threads warning for Tcl versions where thread support is now enabled by default.
  - Fixed compilation failure with glibc 2.38+ due to PTHREAD_STACK_MIN becoming dynamic via sysconf().

General Cleanups
----------------
  - Fixed small memory leak triggered by serverrootproc reset.
  - Numerous minor typo corrections, comment clarifications, and small logic cleanups across modules.


C-Level Infrastructure, C API Enhancements, and Build System
-------------------------------------------------------------

Core Infrastructure Improvements
--------------------------------
  - Socket Layer Enhancements:
    * Added sendErrno field to the Sock structure to improve diagnostics and tracking of write errors.
  - Modernized Initialization:
    * Introduced NS_INIT_ONCE() macro for thread-safe one-time initialization,
      replacing legacy double-lock patterns.
  - Data Structure Utilities:
    * Added utility functions Ns_DListSaveString() and Ns_DListFreeElements()
      to simplify dynamic list management.
    * Replaced use of legacy Ns_DString functions with standard Tcl_DString,
      modernizing internal data handling.
  - Debugging Support:
    * Added NsHexPrint() for hex-dumping of byte sequences, aiding in
      low-level debugging and analysis.
  - Introspection Enhancements:
    * Introduced Ns_TclReturnCodeString() and Ns_ReturnCodeString() to
      convert internal return codes into readable strings, improving log clarity and diagnostics.
  - Code Quality and Performance:
    * Applied extensive internal refactorings to improve performance, cache locality,
      and maintainability across multiple subsystems.


C API Enhancements
------------------

  - General:
    * Added typedefs for Ns_AuthorizeRequestProc, Ns_AuthorizeUserProc,
      Ns_UrlSpaceMatchInfo, Ns_DriverConnInfoProc
    * Added enum for Ns_RequestType, Ns_UrlSpaceOp, Ns_DriverClientInitArg
    * Added API calls in ns.h: Ns_ConfigFilename, Ns_ConnTarget, Ns_UrlSpaceMatchInfo,
      Ns_ConnServPtr, Ns_DStringAppendSockState, Ns_RegisterFilter2, Ns_TaskQueueLength,
      Ns_TaskQueueName, Ns_TaskQueueRequests, Ns_ObjvTablePrint, Ns_InfoLogPath, Ns_LogPath,
      Ns_ServerLogDir, Ns_ServerRootProcEnabled, Ns_ServerLogGetFd, Ns_ServerLogCloseAll,
      Ns_ServerLogRollAll, Ns_GetServer, Ns_ServerName, Ns_SockSetSendErrno,
      Ns_SockGetSendErrno, Ns_SockGetSendRejected, Ns_SockGetSendCount, Ns_SockFlagAdd,
      Ns_SockFlagClear, Ns_SockSendBufsEx, Ns_SockConnectUnix, Ns_SockGetClientSockAddr,
      Ns_SockGetConfiguredSockAddr, Ns_SockaddrPublicIpAddress, Ns_SockaddrTrustedReverseProxy,
      Ns_SockaddrInAny, Ns_SockaddrAddToDictIpProperties, Ns_TclReturnCodeString, Ns_ReturnCodeString,
      Ns_TclInterpServPtr, Ns_LogDeprecatedParameter, Ns_RegisterFastUrl2File

    * Extended Ns_Request, Ns_TclCallback
    * Refactored Ns_ConnReturnMoved() and Ns_ConnReturnRedirect() to unify redirection logic.

  - Secure Communication and Validation:
    * Added fine-grained certificate validation APIs
    * Improved error stack draining for OpenSSL operations.

  - Extended C API for ns_connchan:
    * Introduced a minimal C-level API for connchan connections, enabling finer control
      over lower-level network operations.

  - Build Platform Compatibility:
    * Updated Windows build system to use NS_IMPORT in place of deprecated NS_EXTERN.
    * Avoided use of deprecated C functions such as mktemp() to improve portability and security.

Build System and Tooling
------------------------

  - Configuration and Sample Support:
    * Replaced hard-coded OS commands (ls, mv, ...) consistently with build variables
    * Replaced hard-coded OpenSSL binary references with the $(OPENSSL) build variable.
    * Enhanced log path and configuration variable handling to support more dynamic setups.

  - Test Infrastructure:
    * Extended regression and compatibility test coverage to validate edge cases
      and cross-platform behavior.

  - Build Metadata Introspection:
    * Added support for build-time introspection of environment settings,
      including allocator type (e.g., malloc), compiler version, and Tcl build info.

  - Optional Deprecation-Free Builds:
    * Introduced build flag NS_NO_DEPRECATED to exclude deprecated functions and
      APIs, mirroring Tcl's TCL_NO_DEPRECATED mechanism.

  - CI/CD Modernization:
    * Upgraded GitHub Actions workflows from version 3 to version 4 for
      improved performance and compatibility.

  - Sample Configuration Files:
    * Improved sample configurations (nsd-config and openacs-config) to
      use environment-specific settings via ns_configure_variables
    * prefer names http and https instead of nsock and nsssl inside sample
      configuration files to ease configuration for new users.


Documentation Updates
---------------------

  - Conducted a thorough review and restructuring of all documentation:
    * Tcl Command Documentation:
      + Ensured all implemented Tcl commands and their options are fully documented.
      + Removed documentation for obsolete or unimplemented commands.
      + Deprecated commands are no longer advertised in manuals or used in examples.
      + Introduced a dedicated section listing deprecated commands.
      + Enabled automated generation of a complete command reference.
    * Test Alignment:
      + Verified that every implemented Tcl command is covered by regression tests.
      + Ensured that all documented commands are also implemented and tested.

  - Standardized placeholder syntax across the documentation and syntax error messages
    (see commit ffbd32774db for details).

Manual Page Improvements
------------------------
  - nscgi: Significantly revised documentation and usage examples for clarity and completeness.
  - admin-config.man: Added a new section on "Customizing File Locations".
  - Added and updated sections covering:
    * Basic templating features.
    * Error handling mechanisms.
    * Recently introduced Tcl commands and options.

Visual and Structural Enhancements
----------------------------------
  - Updated diagrams and usage examples related to:
    * Request processing flow.
    * Reverse proxy (revproxy) behavior.

Additional Improvements
-----------------------
  - Numerous corrections to spelling, grammar, formatting, and internal linking
    throughout the documentation.

Deprecation Management Infrastructure
-------------------------------------
  - Introduced compiler warnings for usage of deprecated Ns_DString* functions
  - Added log severity level Deprecated to better surface deprecated usage at runtime
  - Documented all deprecated commands in a dedicated section of the command reference
  - Deprecated the use of manual double-checked locking for one-time initialization
    replaced by the NS_INIT_ONCE() macro for safer and cleaner initialization semantics


Deprecations
------------

Tcl-Level Command Deprecations
------------------------------

  - Deprecated the following Tcl commands:
    * ns_set print -> replaced by ns_set format
    * ns_checkurl and ns_requestauthorize -> replaced by ns_auth request
    * ns_thread begin -> replaced by ns_thread create
    * ns_thread begindetached -> replaced by ns_thread create -detached
    * ns_event -> replaced by ns_cond
    * ns_pooldescription -> replaced by ns_dbpooldescription
    * keyldel, keylget, keylkeys, keylset (from TclX) -> replaced by native dict functionality in Tcl
    * Legacy experimental functions (marked TBD for over 20 years) are now deprecated:
      + ns_browsermatch, ns_choosecharset, ns_cookiecharset, ns_formfieldcharset, ns_formvalueput,
        ns_paren, ns_tagelement, ns_tagelementset
    * Deprecated non-namespaced functions:
      + getformdata, issmallint
    * ns_parsetime: now officially deprecated (was internally marked "To be removed" for ~15 years)
    * ns_set_precision: deprecated in favor of standard Tcl idioms

Tcl-Level Option Deprecations
-----------------------------
  - Deprecated options:
    * -buffered in ns_connchan write
    * -donecallback in ns_http -> replaced by -done_callback (naming consistency)
    * -binary (previously used to indicate Tcl objects with binary data) -> replaced
      by -data, aligning with conventions where -binary is a boolean flag

C-Level API Deprecations
------------------------
  - Deprecated or removed C functions:
    * Ns_ObjvFlags() -> replaced by Ns_ObjvIndex() for option parsing (removed redundancy)
    * Ns_SockSendBufs2() -> replaced by Ns_SockSendBufsEx() which returns an additional errorCode
    * Ns_TclInitInterps() -> removed (marked as deprecated since 2005)
    * Deprecated internal usage of OpenSSL and Tcl functions that have been marked as deprecated upstream
    * All C functions previously marked as deprecated in source comments are now
      officially deprecated

Configuration Parameter Deprecations
------------------------------------
  - Global config parameters:
    * logroll: -> replaced by logrollonsignal (standardized log rotation behavior on SIGHUP)
    * serverlog: -> replaced by systemlog to reduce ambiguity between system and per-server logs

  - Section parameter changes:
    * serverdir in the fastpath section is now deprecated -> use serverdir in the main
      per-server section instead (reflecting its broader usage scope)


Changes in Extra Modules
------------------------
letsencrypt
  - Tcl9 compatibility changes

nsauthpam
  - Tcl9 compatibility changes
  - License upgrade

nscoap
  - Tcl9 compatibility changes
  - NaviServer 5 compatibility
  - License upgrade

nsdbbdb
  - Replaced deprecated Ns_DString operations
  - Support for LMDB

nsdbi
  - Removed calls to deprecated functions
  - Tcl9 compatibility changes

nsdbilite
  - Removed calls to deprecated functions

nsdbimy
  - Removed calls to deprecated functions

nsdbipg
  - Removed calls to deprecated functions

nsdbmysql
  - Removed calls to deprecated functions

nsdbpg
  - Tcl9 compatibility changes
  - NaviServer 5 compatibility
  - Removed calls to deprecated functions
  - License upgrade

nsdbsqlite
  - Fixed execution of DML queries.
  - Removed calls to deprecated functions
  - Pulled in new upstream version (3.47.2) of qlite3.c

nsdns
  - Removed calls to deprecated functions
  - Code cleanup

nsldap
  - Added support for LDAP URIs in pool configuration
  - Removed calls to deprecated functions
  - Removed unneeded compile macro
  - Fixed result setting of "connected" subcommand
  - Refactor nsldap Tcl command into modular subcommands
  - Tcl9 compatibility changes
  - Updated documentation

nsloopctl
  - Tcl9 compatibility changes
  - Minor code cleanup

nsmemcache
  - Removed calls to deprecated functions

nsoracle
  - Added experimental boolean configuration parameter convertEncoding:
    When this Boolean parameter is true, the connection is created with
    OCIEnvNlsCreate() instead of OCIEnvCreate(). OCIEnvNlsCreate was
    introduced with Oracle9 and is an enhanced version of OCIEnvCreate()
    which is used by default (legacy setting) or when ConvertEncoding is not true.
    This parameter performs on-the-fly conversions when connecting to a Latin1
    encoded database.
  - Removed calls to deprecated functions
  - Modernized configuration (range checks) and use Ns_ReturnCode when appropriate
  - Tcl9 compatibility changes

nsphp
  - Removed calls to deprecated functions

nsshell
  - Updated command list for command completion for NaviServer 5
  - Updated most JavaScript libraries

nssmtpd
  - Simplified configuration (provided defaults were possible)
  - Added support for providing mailserver password via userinfo in relayhost
  - Fixed multi-line response parsing
  - Tcl9 compatibility changes
  - NaviServer 5 compatibility
  - Removed calls to deprecated functions
  - Updated documentation
  - License upgrade

nssnmp
  - Removed calls to deprecated functions

nsstats
  - More detailed reports:
    * added list of loaded modules per server
    * added list of all registered domain names for a driver
    * added server log dir to per-server information
  - Refactored web UI (adjusted layout for NaviServer 4.99 and 5)
  - Added support for darkmode
  - Added support for nsperm module, when installed
  - Made parsing of http client log file more robust
  - License upgrade

nssyslogd
  - Removed calls to deprecated functions
  - NaviServer 5 compatibility

nstk
  - Tcl9 compatibility changes

nsudp
  - Tcl9 compatibility changes
  - NaviServer 5 compatibility
  - License upgrade

nswebpush
  - Tcl9 compatibility changes
  - Updated code for newer and more picky web servers
  - Fixed code for aes128gcm

revproxy
  - moved code to main repository

websocket
  - NaviServer 5 compatibility
  - Avoid deprecated messages for ns_conn write -buffered
  - Improved documentation
  - More detailed timeout handling

**********************************************************************
# NaviServer 4.99.33, released 2025-10-22
**********************************************************************

 12 files changed, 143 insertions(+), 42 deletions(-)

Bug Fixes:
----------

 - ns_fseekchars: Fixed an overlap-accounting bug that could produce
   incorrect results when searching across read-buffer boundaries.
   Earlier versions could fail on both very short and large files,
   depending on buffer size interaction.  (commit 0fee6574 )

 - ns_crypto::scrypt: Fixed argument-order inversion for -r and -p
   options in the Tcl command interface.  Versions between 4.99.20 (Jun
   2020) and 4.99.31 produced incorrect, non-RFC-compliant scrypt hashes.
   NaviServer 5 is unaffected.  (commit d204e225 )

 - ns_internalredirect: Fixed a bug a few years old, wherethe
   connection requirement check used the wrong condition, preventing
   redirects from being executed.  The issue was introduced in
   November 2023 (shortly after 4.99.19) and is now corrected.  Many
   thanks to Zoran Vasiljevic for identifying and fixing this bug.
   (commit bffb05b0 )

Documentation Updates:
----------------------

 - Clarified the behavior of optional timeout handling in ns_cond
   wait: explicitly documents that a zero timeout now behaves as an
   indefinite wait, preserving full backward compatibility.  (Manpage
   updated in [naviserver/ns_cond.man])

Tests:
------

 Added new regression tests for:
  * ns_internalredirect (functional coverage for redirect behavior) (commit b8b9d107)
  * ns_crypto::scrypt argument correctness and hash output validation (commit eb8f1ac7)

Notes:
------

  This is a stability and correctness release focusing exclusively on
  bug fixes and improved regression coverage.

  No configuration changes are required.


**********************************************************************
# NaviServer 4.99.32, released 2025-09-23
**********************************************************************

 7 files changed, 80 insertions(+), 17 deletions(-)

Bug Fixes:
----------

  - Fixed multipart/form-data parsing in 'ns_parseformfile': correct
    boundary/end calculations and copied byte count to prevent
    truncated or misaligned part reads under spooling.

  - Adjust OpenACS sample configuration file: set
    'nslog.checkforproxy' based on '$reverseproxymode' (was
    '$proxy_mode') to match revised reverse proxy naming. This bug
    affected mostly users which were using the example configution
    file without local adaptions.

  - Return correct Tcl error code in TLS context setup:
    Ns_TLS_CtxServerInit() now returns TCL_ERROR when the certificate
    parameter is missing (was NS_ERROR), aligning with Tcl
    conventions.

  - Make driver poll timeout robust: handle "no deadline" (TIME_T_MAX)
    with a safe default, round up sub-millisecond waits, and assert
    against negative timeouts to avoid indefinite waits.


Documentation Updates:
----------------------

  - Refresh README build instructions and man pages to reflect actual
    version numbers

  - Clarify 'ns_return' manpage: document that the headers argument
    accepts a setid and defaults to 'ns_conn outputheaders' when
    omitted.

  - Correct 'ns_set' examples to use 'ns_set create' (was 'ns_set new').

  - Revise 'ns_issmallint' description to reflect unsigned 16-bit range
    semantics instead of digit-count based description.

Tests:
------

  - Add multipart upload tests validating spooling behavior and file
    part sizes for small (2 KB) and larger (~16 KB) uploads.

  - Make 'ns_http.test' portable across platforms by introducing
    '$devnull' and '$contentfile' helpers.

  - Relax 'ns_strcoll' expectations (glob match) to accommodate macOS
    Sequoia 15.4 collation order changes, while preserving
    deterministic sorting under specified locales.

Notes:
------

  This is a bug-fix release for the 4.99 line (no new features) and
  includes select backports from 5.0 that improve robustness,
  documentation accuracy, and test portability. For Tcl9 compatibility
  please use NaviServer 5.*.


**********************************************************************
# NaviServer 4.99.31, released 2024-08-11
**********************************************************************

 71 files changed, 897 insertions(+), 303 deletions(-)

New Features:
-------------

  - Added auto-SNI support to "ns_http" and "ns_connchan open": When
    opening an TLS-connection to named target, the used hostname is
    automatically used as a default value for the SNI-host.  The
    automatically derived values has a lower priority than the
    parameter "-hostname" of "ns_http run" or "ns_connchan open".

    This change eases of use with cloud services and affects all
    packages using, e.g., "ns_http", including reverse proxies.

  - Introduced experimental command "ns_fseekchars": This changes
    Improves file-based parsing of multipart/form-data, supporting
    files larger than 4GB, reducing memory usage, and speeding up
    processing..


Bug Fixes:
----------

    - Fixed invalid memory reallocation of pool descriptors array
      [commit 7efaafe4].

    - Fixed potential issue for move operation with overlapping memory
      areas. This change is which was critical for ARM architecture
      when musl is used (Alpine Linux) [commit 20438ed4].

    - Fixed potential crash in "ns_conn copy" to handle cases where an
      incoming request contains no content [commit 79b8cb8a].


Changes in Sample Configuration Files:
--------------------------------------

    - Sample configuration file updates for handling container
      mappings and whitelisting domain names [commits ece849ac,
      9a102a97, 86a176ab].

    - Backported from NaviServer 5: Includes multiple changes to
      configuration files and scripts [commit 0d32e5ea].

Misc Improvements:
------------------

    - Improved forward compatibility to ease backports [commit ef8b4386].

    - Improved spelling and documentation across multiple files to
      enhance readability and understanding [multiple commits e.g.,
      a2cdaa10, 15253120].

    - Improved portability by not assuming that type "char" is the
      same as "unsigned char", important for compatibility with
      different architectures [commit 7635ef00].

    - Made testing more robust for docker images with partial IPv6
      setups to improve reliability in varied deployment environments
      [commit 516ca38c].

    - Removed misleading and unneeded "-encoding binary": This command
      was a no-op since many Tcl releases and was removed in Tcl9 at
      all. This change clarifies code usage [commit a36d15b1].


**********************************************************************
# NaviServer 4.99.30, released 2024-01-26
**********************************************************************

 35 files changed, 700 insertions(+), 333 deletions(-)

New Features:
-------------

  - Global Parameter "sockacceptlog" (Commit a8b5f33c):

    Introduced a new global parameter "sockacceptlog" to define a
    threshold for logging, when to inform the user about a high number
    of incoming connections in a single accept callback.

Bug Fixes:
----------

  - Compilation Issues (Commit 0b72baa7): Fixed compilation issues
    when compiled without OpenSSL or zlib support.

  - Meaningful End-Times on Connection Errors (Commit 929d55be):
    Ensured meaningful end-times are provided during connection
    errors in ns_http.

  - Rework of "rejectalreadyclosedconn" (Commit f0963834): Reworked
    the "rejectalreadyclosedconn" for safer operations and logging.

  - Shutdown Callbacks and Spoolers (Commit 0f0ea439): Change
    shutdown order to let shutdown callbacks use spoolers. This is
    beneficial for cluster mode in OpenACS, where other cluster
    nodes should be be informed about the shutdown of a node (Used
    by OpenACS).

Changes in Sample Configuration Files:
--------------------------------------

  - Oracle Startup Configurable (Commit 1ee7fef): Made startup
    configuration for Oracle databases adjustable in
    openacs-config.tcl.

  - Use Uppercase Memory Units (Commit 2f96dc62): Standardized
    memory units to uppercase in openacs-config.tcl.

  - Removed Custom Setting for "connsperthread" (Commit 823b68b2):
    Removed the custom setting for "connsperthread" in
    openacs-config.tcl to avoid misconceptions.

  - Backported nsd-config.tcl and openacs-config.tcl from main
    branch to improve maintainability

Misc Improvements:
------------------

  - Library Initialization After Command Line Processing (Commit
    fc3ee12b): Moved library initialization to occur after command
    line processing to avoid potential unexpected output.

  - Timeout Information in Warning Messages (Commit 12fe7805):
    Enhanced warning messages to include timeout value information.

  - Improved Robustness of Regression Rest (Commit bcc309716)

  - Compatibility Improvements:
    * Improved Forward Compatibility for Tcl9 (Commit d9e15fb6)
    * Improved Cross Compilation for certain ARM Processors in .m4
      setup (Commit e1071fcf)
    * Improved Include Path for macOS (Commit 120dcafce): Updated
      the include path for cppcheck under newer macOS versions.


**********************************************************************
# NaviServer 4.99.29, released 2023-11-01
**********************************************************************

 37 files changed, 261 insertions(+), 132 deletions(-)

New Features:
-------------
 - Eased configuration of simple setups
   * don't require to specify a "defaultserver" when a single
     server is in use.

   * reduce warnings for per-server network drivers. This is a not
     recommended but possible configuration, global network drivers
     should be used.

 - The configuration option "rejectalreadyclosedconn", which warns
   about attempts to send data to the web client at times, when the
   connection is not available anymore, is now applied on closed and
   detached connections. Before it was only applied on closed
   connections, causing potentially many warnings for legacy
   applications.

Bug Fixes:
----------

  - Fixed a potential memory leak introduced two releases ago (in
    4.99.27).

  - Fixed a potential compilation problem with glibc 2.38 or newer
    (released 31 Jul 2023)

  - Fixed reloading of certificates for mass virtual hosting

Code Maintenance:
-----------------

  - fixed typos
  - fixed enum/int conversion flagged by gcc13


Modules:
--------
The following list contains the most important changes:

 - module nsdbpg:
   fixed memory leak (see above).



**********************************************************************
# NaviServer 4.99.28, released 2023-09-06
**********************************************************************

 49 files changed, 851 insertions(+), 328 deletions(-)

New Features:
-------------
 - None

Bug Fixes:
----------

  - Fixed incorrect list quoting for "filter" in urlspace
    introspection. This lead to display problems, e.g. in the nsstats
    module.

  - Fixed naming Inconsistency: Unified the term "fastpath" across
    configuration, API-interface, and documentation.

  - Fixed potential crash in Ns_SetIUpdateSz(): Fixed a bug that could
    lead to a crash when updating the content-type header field with a
    lowercase field name via the old C API.

    Many thanks to Brian Fenton for reporting the problem and his help
    for debugging it.

Code Maintenance:
-----------------

  - New API Function Ns_PlainUrlPath: Checks if a given URL path is
    "plain," meaning it doesn't contain a query or fragment. Useful
    for data validation in configuration files and Tcl API calls.

  - Improved Validation when registering request handler. Previously,
    it was possible to register request handlers for paths containing
    query variables and fragments, which were never matched.

  - Added Missing "-server" Argument: The "-server" argument was added
    to ns_unregister_op and ns_unregister_url2file, allowing for more
    centralized management (e.g. from the nsstats module).

  - Added a more Portable Way of Printing NULL Pointer: Improved
    portability for printing NULL pointers across different compilers,
    which could lead to false positives in the regression test.

  - Extended and Simplified Test Cases: Several commits were made to
    improve and extend test cases across different modules and
    scenarios.

  - Improved and corrected documentation, including styling changes,
    bug fixes, and providing more detailed information.


Modules:
--------
The following list contains the most important changes:

 - Extending nsstats:

   * Introduced templating to improve style-ability
   * Provided a more ,odern GUI based on the CSS classes from w3schools
   * Added management of request handlers
   * Added management of url2file mappings

 - Rework of module nsdbbdb:
    * properly initializing mutex variables (many thanks to John Buckman)
    * support for LMDB (Lightning Memory-Mapped Database)
    * Improved configurability for Makefile
    * Modernization of C code (better following style guide)
    * Added debug support via Debug(bdb)

     Build nsdbbdb with Berkeley DB 6.2.32 (results in nsdbbdb.so)
        make DBINCLUDE=/opt/local/include/db62  DBLIB=/opt/local/lib/db62/

     Build nsdbbdb with LMDB (Lightning Memory-Mapped Database) (results in nsdblmdb.so)
        make LMDB=1 DBINCLUDE=/opt/local/include DBLIB=/opt/local/lib/


**********************************************************************
# NaviServer 4.99.27, released 2023-08-09
**********************************************************************

 46 files changed, 739 insertions(+), 172 deletions(-)

New Features:
-------------
 - None

Bug Fixes:
----------

 - Bug fix: fixed potential crash when fallbackCharset is not defined
   in the configuration file (using outdated configuration)

 - Bug fix for fastpath in connection with "ns_serverrootproc"

   Earlier versions of NaviServer initialized for fastpath the
   interpreter with the connection conditionally, and rather late.
   When "ns_serverrootproc" is configured, the interpreter with its
   linkage to the connection is needed very early in the request.  Now
   it is ensured, that the interpreted is registered for the
   connection when the callback is issued.

   NaviServer 5 will have more changes in this respect.

   Many thanks to Georg Lehner for reporting this bug and testing.

 - Fixed various spelling errors in source code and documentation

 - Documentation:
    * fixed documentation bugs
    * modernized examples

 - Ease debugging, how values for "ns_conn location" are determined

Configuration Files:
--------------------

- Added sample section for charset mapping to sample-config.tcl

Modules:
--------
The following list contains just bug fixes, new features will
be documented with NaviServer 5.0.

 - nsdbpg:
    * Fixed potential crash in Tcl, when Database contains UTF-8
      characters invalid to Tcl 8.6. Crash was observed in
      "string tolower $var".
    * Fixed potential crash, when bind variables are passed via
      explicit "-bind" option, but variable binding was missing

 - nsoracle:
    * Reduced verbosity: For debug messages of the driver
      implementation, use again "Debug" severity to avoid too much
      verbosity, when looking for slow queries ("Debug(sql)" severity
      of nsdb).


**********************************************************************
# NaviServer 4.99.26, released 2023-06-16
**********************************************************************

 18 files changed, 109 insertions(+), 64 deletions(-)

New Features:
-------------
 - None

Bug Fixes:
----------

 - Bug fix: don't update the value of an ns_set entry using the
   identical string.

   Since the update of an ns_set entry requires a free operation of
   the old memory and a copy operation of the new value, in case the
   pointers are identical, the new value might be freed in the first
   step, leading to an invalid value. This condition can happen only
   from the C level API.  Unfortunately, this happened with the sample
   configuration file for OpenACS.

 - Increase portability for older compilers and windows.
   NaviServer 4.99.* uses now same idiom for NS_BITELEMENTS
   as in NaviServer 5

 - improved error message on socket errors (reported unknown error
   before)

Configuration Files:
--------------------
 - Modernize recommended cipher lists in OpenSSL configuration
   files

**********************************************************************
# NaviServer 4.99.25, released 2023-05-01
**********************************************************************

 132 files changed, 3957 insertions(+), 2068 deletions(-)

New Features:
-------------

 - Added meta-information to configuration values

   NaviServer can now report, what configuration values provided in
   the configuration file were actually used, what their default
   values are, and whether these values were specified or not (using
   the default values). With this information, administration
   (e.g. migration) becomes easier. The NaviServer module "nsstats"
   shows this meta information via the web interface.

   This functionality is provided via the new option "-filter" for the
   command "ns_configsection ... section". When the "-filter" option
   is used, different kinds of information about the parameters is
   returned from the specified section.

    "-filter unread":

        Returns the parameters, which were set during configuration (i.e.,
        in the configuration file) but which were not read in the startup
        phase of the server. This option is useful to determine
        e.g. typographical errors of specified parameter names.

    "-filter defaulted":

        Returns the parameters, from which the default values were read
        (i.e., which were not explicitly set)

    "-filter defaults":

        Returns the defaults of the parameter. This is useful for
        asting the actual values with the default values for
        Parameters, e.g. in a web based interface.

 - ns_set reform (per default deactivated in 4.99, but activated in 5.*)

   The classical implementation for ns_sets uses separately malloced
   storage for every attribute name and attribute value. So, e.g., for
   1000 ns_sets with 20 members each, this means 1,000*20*2 = 40,000
   malloc/free operations, e.g., for a single db query! Although the
   malloc implementations have improved over the years, these will
   require many lock operations, especially under load, where many
   threads might perform many concurrent malloc operations. One other
   consequence is that the allocated memory will be scattered over
   address space, which has bad implications for CPU caching.

   The new implementation uses for one "ns_set" a single Tcl_DString
   keeping all attribute names and attribute values. This reduces the
   malloc operations and improves memory locality, such that cache
   hits will improve.

   One caveat of this change is that modules using "ns_set" have to be
   recompiled, since the full C-level data structure of the "ns_set"
   is exposed. Therefore, adding a member causes a binary
   incompatibility. One other potential problem is that C-level
   modules using the Ns_Set* API have to make sure that long-living
   string values are copied (this was necessary before as well, but
   was in many cases no problem, when the "ns_sets" were seldom
   updated).

   For high compatibility, this feature is deactivated per default in
   the 4.99.* series and can be activated by setting the compile-time
   C macro "NS_SET_DSTRING".



API changes:
------------

   API extensions:
    - Provide a new interface ending with *Sz to provide string sizes.
      This reduces the need of strlen() operations.
      * Ns_SetCreateSz()
      * Ns_SetIUpdateSz()
      * Ns_SetPutSz()
      * Ns_SetPutValueSz()
      * Ns_SetUpdateSz()

    - New API calls for "ns_set" reform
      * Ns_SetClearValues(): clear the values for all keys
      * Ns_SetDataPrealloc(): creating ns_sets with preallocated values
        to avoid resize operations
      * NsSetResize()
      * NsHeaderSetGet()

    - Ns_ConfigSet(const char *section, const char *key, const char *name)
      The last argument is new and allows one to create named sets
      (previously, all such sets were unnamed)

    - NsHexPrint(): Print the potentially binary content of a buffer
      in human-readable form.

    - Ns_RelativeTime(Ns_Time *relTimePtr, Ns_Time *timePtr)
      This call implements the inverse operation of Ns_AbsoluteTime(),
      and is used mostly to make debug messages eye-friendly.


Performance Improvements:
-------------------------

 - Replaced malloc operation per log entry by thread local variable in
   system log implementation.

 - When NaviServer 4.99.25 is compiled with NS_SET_DSTRING supportm
   the following preliminary performance results were measured from
   the "ns_set" reform (see above).  The tests were performed on
   openacs.org (Xeon Gold 6226R CPU @ 2.90GHz, 32 cores,
   hyper-threading enabled). The test executes the SQL query

        select * from acs_objects limit 1000

   100 times in sequence. This test is run in 1 to 30 concurrent
   threads. With 30 threads, 3mio tuples are retrieved, and 72 mio
   malloc/free operations are needed alone for the retrieved values.

   Before (classical ns_set with many mallocs):

        threads 1 total 4606.787 ms avg 3285.25 ms
        threads 5 total 4595.358 ms avg 3493.07 ms
        threads 10 total 4804.193 ms avg 3755.93 ms
        threads 20 total 6279.524 ms avg 4569.16 ms
        threads 30 total 8966.427 ms avg 6618.58 ms

   After reform (using common Tcl_DString per tuple):

        threads 1 total 4524.645 ms avg 3242.54 ms
        threads 5 total 4251.266 ms avg 3450.09 ms
        threads 10 total 4656.795 ms avg 3665.31 ms
        threads 20 total 5934.105 ms avg 4671.38 ms
        threads 30 total 7384.591 ms avg 5642.76 ms

   To summarize, the improvement increases under higher load (with
   more parallel threads). E.g., with 30 threads, the total time
   improved by 17%.... leading also to a smaller RSS. These tests were
   not performed under "clinical" conditions.

   The new Tcl API call "ns_set size" can be used to pre-allocate
   larger ns_sets, such that the usual Tcl_DString growing policy does
   not kick in, reducing further realloc() operations.


Bug Fixes:
----------

 - Fixed potential crash in "ns_accesslog extendedheaders XXXX".
   Setting extended headers via configuration file was correct, but
   changing it dynamically via "ns_accesslog extendedheaders .." was
   broken. (Issue https://sourceforge.net/p/naviserver/bugs/91/)

 - "ns_conn location": Fixed potential race condition

    It was possible that "ns_conn location" could return inconsistent
    results in a single request, when the underlying sockPtr was
    aggressively reused. Now, the value of the location member is
    copied to the connection structure instead of being shared with
    the socket structure (as before).

 - "ns_cache_eval -force": Fixed potential race condition

    There was a problem with "ns_cache_eval -force", where the system
    relied on the existence of a pre-existing entry, but in case the
    entry was flushed in the meantime problems a crash might have
    happened. Now the value during the "-force" call is cleared exactly
    like in the case of an unset operation. The null-value operations
    are already protected until these are finished in various places
    in the code.

 - "ns_socknread": Fix potentially wrong result for buffered channels

 - Bug fixes for problems showing up under MS Windows:

    * Make sure that the output variable of Ns_ObjvIndex() is always an
      integer. Previously, the output variable was in two places a
      character variable, causing crashes under MS Windows.

    * Handle incompatibility in setlocale() under MS Windows.  Under
      MS Windows, later calls to setlocale() overwrite the string
      returned by former calls. So, it is necessary to copy of the
      returned string of a setlocale() call under MS Windows.

    * Handling linking problems: MS Windows requires explicit handling
      when importing symbols from .dll files (Ns_LogSqlDebug,
      NS_intTypePtr)

    * Pass error codes from low-level function SockRecv() and
      SockSend() via variables.  This change makes sure the real error
      code (immediately after the I/O operation) is passed to the
      caller to avoid missed error cases and weird error message
      (e.g. under windows).


 - Bug fixes for ADP parser:

    * Support for greater than sign ">" inside attribute values.

      Previously, NaviServer determined the terminating end-of-tag
      character as literally the first greater than sign, no matter if
      this was used as attribute values between single or double
      quotes.

      The new version supports such values, since the "Living Standard
      of HTML" [1] allows the use of less than "<" and greater than
      ">" signs inside attribute values as long these are between
      single or double quotes.  The guide [2] just recommends using
      character escapes for "<", ">" and "&".

      [1] https://html.spec.whatwg.org/multipage/syntax.html#syntax-attribute-value
      [2] https://www.w3.org/International/questions/qa-escapes

      This problem was reported by Wolfgang Winkler

    * Clear ADP flags in case of errors (this error was present for
      many years)

      Previously, The following ADP page could lead to a full
      breakdown of the server, since the error states of the server
      were never cleared, and subsequent requests served be the same
      interpreter could lead to the old error states.

      Many thanks to Oleg Oleinick for reporting and the great test
      cases.

 - Provide better HTTP status code for early errors: When the driver
   terminates already a request, it might be the case that the error
   flags were not read out. In such cases, we provide now more
   specific status codes rather than 400.

 - ns_http:

   * Improved robustness with domain names resolving against many IP
     addresses: When a domain name is resolved against many IP
     addresses, and all these IP addresses block (connect returns "in
     progress") then the old code might have looped infinitely. Now
     the code respects the provided timeout (default set to 5s) per
     resolved IP address.

     Many thanks to Joe Oldak for pointing out the problem and
     leading us to the solution.

   * Fixed timeout handling during TLS handshake: This problem could
     appear, when the TCP connection to a server succeeded quickly,
     but the TLS handshake was taking a long time, without a raising
     a timeout exception, although the timeout time has expired.

 - Set the default server before the init-scripts is called to make it
   accessible from there

 - Provide compatibility between in-memory and file-based form-data
   handling for invalid characters: Since the file based
   implementation uses a fallback-charset of iso8859-1 when parsing
   form data in POST requests (in order to be able to extract
   "_charset_" data), the in-memory based variant does now the
   same. The decision of which parser is used is taken based on the
   size of the form data.... and should therefore be consistent.

 - nscp: Fixed problem, when the nscp module is activated but no
   "users" section is specified. Many thanks to Andrew Piskorski for
   reporting the problem.

 - Security Improvement: Added protection against sneaking in fake
   NAME.tmpfile entries into form fields, when performing file upload
   operations.


Documentation improvements:
---------------------------

 - Improved the following man pages:

       doc/src/manual/adp-overview.man
       doc/src/manual/tcl-lib-nstrace.man
       doc/src/naviserver/commandlist.man
       doc/src/naviserver/ns_adp.man
       doc/src/naviserver/ns_adp_ctl.man
       doc/src/naviserver/ns_config.man
       doc/src/naviserver/ns_conn.man
       doc/src/naviserver/ns_connchan.man
       doc/src/naviserver/ns_cookie.man
       doc/src/naviserver/ns_crypto.man
       doc/src/naviserver/ns_http.man
       doc/src/naviserver/ns_ictl.man
       doc/src/naviserver/ns_locationproc.man
       doc/src/naviserver/ns_parsehostport.man
       doc/src/naviserver/ns_return.man
       doc/src/naviserver/ns_set.man
       doc/src/naviserver/ns_setprivileges.man


Configuration Files:
--------------------

 - New feature for the sample configuration file openacs-config.tcl

   The following variables (with prefix oacs_) can be taken from the
   shell variables. This makes it easier to run similar variants of
   NaviServer instances from a single configuration file, while
   providing variables from the command line. This is e.g. useful for
   Docker or cluster setups.

       CookieNamespace
       bindir
       cachingmode
       db_host
       db_name
       db_port
       db_user
       homedir
       hostname
       httpport
       httpsport
       ipaddress
       logroot
       nscpport
       server
       serverroot
       smtpdport

   One can use e.g.the following command to change some ports and the
   log file during startup

    oacs_httpport=8000 oacs_httpsport=8443 oacs_smtpdport=2526 \
        oacs_logroot=/var/www/XXXX/log-node1/ \
        /usr/local/ns/bin/nsd -t /var/www/XXXX/etc/openacs-config.tcl ...

   - further updates for openacs-config.tcl:
      * Added sample nssmtpd configuration
      * Added placeholder for ClusterSecret
      * Reflect recent Oracle requirements (tested with Oracle 19c)
      * Added documentation for "StaticCSP", "CookieNamespace",
        "NsShutdownWithNonZeroExitCode", "LogIncludeUserId"

   - Updated all sample configuration files


Code Changes:
-------------

 - Added and updated predefined MIME types based on
    https://www.iana.org/assignments/media-types/media-types.xhtml

 - Added compile time macro NS_VERBOSE_MALLOC to identify frequent
   *alloc operations

 - Print version of zlib during startup

 - OpenSSL maintenance:

    * Improved robustness for OCSP with OpenSSL 3.*

      The previous version crashed with OpenSSL 3.*, when OCSP was
      tried on self-signed certificates. Aside of the fact that OCSP
      does not make sense for self-signed certificates, the server
      should not crash in such situations.

    * Fixed ns_crypto::aead::encrypt/decrypt test under OpenSSL 1.1.1
      (as shipped per default, e.g. on Ubuntu 18.04.4)

      In short, the problem was that with this version of OpenSSL,
      setting empty additional authenticated data (AAD) behaved
      differently from other versions, namely it was clearing
      incorrectly (forgetting) the information that the initialization
      vector (IV) was already set. An upgrade of OpenSSL fixed the
      problem. However, with these changes, also the stock version of
      OpenSSL can be used. As a byproduct, better error messages are
      now produced, the code received more cleanup (e.g. explicit
      initialization, etc.)


 - Automated testing:

    * Setup if Bitbucket + GitHub pipelines for automated regression
      testing with multiple versions of components

      For NaviServer 4.99 the current setup performs tests with gcc-10
      + gcc-11, Tcl 8.6.13 + 8.7a5, NSF 2.4,0 + 2.4.0, tDOM 0.9.1 +
      0.9.3, extra modules: nsdbpg nsdbi nsdbipg nsudp nscoap nssmtpd.

      https://github.com/nm-wu/naviserver-mirror/actions

    * Improved robustness of regression test when running with the
      docker networking setup

    * Force nonzero exit code when regression test fails

    * Added parameter "-timeout" to call of regression test cases
      Previously, the timeout was hard-wired to 3 seconds. One can now
      call a test with e.g. "nstest::http -timeout 1s ... GET ..."

    * adp_compress.test: removed trailing newline to ease
      cross-platform regression tests

    * Prefer standard Tcl test constraint "macOrUnix" over own solution

    * Extended regression tests with more test cases

 - Code management:
    * Changed name of branch from "master" to "main"

 - Code Cleanup
     * Improved type cleanness
     * Removed deprecated calls to "sprintf"
     * Improved portability for Tcl 8.7* (handling of binary data)

 - Improved comments, fixed typos


Changes in NaviServer Modules:
==============================

 39 files changed, 9658 insertions(+), 1781 deletions(-)

General:
  Adjust to necessary API changes in NaviServer (contains as well
  support for the forthcoming release of NaviServer 5)


nsdbpg:
-------

  - new pg-driver specific command: ns_pg_prepare /sql/

    Return a dict building a prepared statement for the passed-in SQL
    statement. The dict contains the keys "sql" and "args". The
    function is used by e.g. OpenACS to generate prepared statements
    from SQL commands with bind variables.

  - Raise exception when a value for a bind variable contains a NUL character.
    This value is explicitly forbidden in text strings passed to PostgreSQL.

  - Let "ns_pg" report available subcommands even when handle is not
    specified.  This makes the command compatible with the "icanuse"
    feature in OpenACS.


nsstats:
--------

  - HTTP client log analysis:
     * Provide charts for performance (using highcharts via CDN)
     * Provide charts on request frequency (using highcharts via CDN)
     * Provide a summary table for HTTP client requests
     * Improved robustness against invalid URLs (containing unescaped
       spaces)
     * Added support for selection of different HTTP client log files
       via web interface

  - "Process" page:
      * Added percentage of request distribution over connection pools
      * Added information about the connected client
      * Added more detailed version information

  - Added cache configuration to output when looking at a single cache

  - Improved "log file" analysis
    * Automated stripping of color codes

    * Added filter option. The filter can be used to grep for (ID)
      strings in both the system and access logs, providing a summary
      for the traces of a request in the access log and system log on
      a single place.

  - Added default and usage information to "Config Parameters" page


nsoracle:
---------

  - Fixed bug when streaming LOB content to connection. The old code
    did not distinguish between binary and non-binary content.  This
    bug was discussed in
    https://openacs.org/forums/message-view?message_id=5693661

    Bumped version number to 2.9

- switched to plain Debug handling for debugging the driver

    The handling of Ns_LogSqlDebug is performed inside nsdb, including
    also the printout of (long) SQL statements. Previously, the driver
    was too chatty when Debug(sql) was turned on.

  - Added support for output columns of type SQLT_TIMESTAMP or SQLT_TIMESTAMP_TZ

    This change fixes a bug, where SQL queries of the form

         SELECT TO_TIMESTAMP(sysdate) FROM dual

    lead to errors for the form:

         Database operation "getrow" failed (exception 1406, "nsoracle.c:3659:Ns_OracleGetRow:
         error in OCIStmtFetch(): ORA-01406: fetched column value was truncated

    The driver needs for several output types special rules, where the
    timestamp cases were not supported so far. It is also recommended
    to set the according environment variables specifying the output
    format in the configuration server of NaviServer, such as e.g.

        set ::env(NLS_TIMESTAMP_FORMAT) "YYYY-MM-DD HH24:MI:SS.FF6"
        set ::env(NLS_TIMESTAMP_TZ_FORMAT) "YYYY-MM-DD HH24:MI:SS.FF6 TZH:TZM"

    For testing in you local Oracle installation, you might test the
    output formats (and the required sizes with the following snippet
    for sqlplus:

       COLUMN localtimestamp format a40
       COLUMN systimestamp format a40
       COLUMN ts_bytes format a80

       alter session set nls_timestamp_format='YYYY-MM-DD HH24:MI:SS.FF6';
       select localtimestamp, length(localtimestamp), dump(localtimestamp) ts_bytes from dual;

       alter session set nls_timestamp_tz_format='YYYY-MM-DD HH24:MI:SS.FF6 TZH:TZM';
       select systimestamp, length(systimestamp), dump(systimestamp) ts_bytes from dual;

       alter session set nls_timestamp_tz_format='YYYY-MM-DD HH24:MI:SS.FF6 TZR';
       select systimestamp, length(systimestamp), dump(systimestamp) ts_bytes from dual;


letsencrypt:
------------

  - Added option to produce certificates with ECDSA:

    Prior to this change, all certificates were using RSA keys.
    Since a while, keys based on elliptic curves became the preference
    of letsencrypt.


nsshell:
--------

   - Fixed a bug in "ns_conn" emulation, when the "kernel" was not correctly identified

**********************************************************************
# NaviServer 4.99.24, released 2022-06-14
**********************************************************************

 77 files changed, 3242 insertions(+), 1100 deletions(-)

New Features:

 - Improved security

   * Added protection against certain attacks in ns_dbquotevalue

     Due to the corrected conversion to external UTF-8 in db-output,
     new potential attack vectors appeared that were protected earlier
     via the Tcl-internal 'modified UTF-8'. E.g., the binary null
     character is stored as an overlong (two-byte) encoding of null
     (0xc0 0x80), so that an actual (embedded) null byte (0x00) never
     appears in the string. Due to the conversion, the internal
     representation is translated back to the binary null
     character. Embedded null byte characters can lead to
     non-terminated string literals via ns_dbquotevalue.

     In the updated version of NaviServer, ns_dbquotevalue raises an
     exception when this occurs. Therefore, the function can be used
     as well as an input checker (together with "try").

   * Raise an exception when trying to use "ns_urldecode" to
     produce invalid UTF-8

     Background: several (external) functions expect valid UTF-8 to be
     passed in and crash if this is not the case. One such example is
     tDOM. These nasty byte sequences are used more intensively by
     vulnerability scanners.

     Therefore, ns_urldecode raises now an exception, when it tries to
     convert to invalid UTF-8. It is still possible to use
     ns_urldecode to convert to other charsets.

        ns_urldecode -charset iso8859-1 -part path "/mot%C3or"

     When urldecode() is called internally and would produce invalid
     UTF-8, it truncates the string (and writes a warning to the
     system log).

     Note that the new fallback charset feature might avoid such
     exceptions (see below).

 - Fallback charsets

   In case, a conversion to UTF-8 fails due to invalid byte sequences,
   one can now provide a fallback charset for a second attempt of
   decoding this data. This feature is useful for websites that
   have to deal with requests containing invalid (form) data, typically
   from legacy applications.

   The fallback charset can be provided as optional parameter
   "-fallbackcharset" for the command "ns_getform", "ns_parsequery"
   and "ns_urldecode":

        ns_getform ?-fallbackcharset fallbackcharset? ?charset?
        ns_parsequery ?-charset charset? ?-fallbackcharset fallbackcharset? ?--? querystring
        ns_urldecode ?-charset charset? ?-fallbackcharset fallbackcharset? ?-part part? ?--? string

   In case, the parameter is not specified, it can be also be provided
   to the form-processing commands "ns_getform" and "ns_parsequery" via
   configuration variables:

     * per-server configuration parameter "formFallbackCharset"
       (in the section "ns/server/$server"), or as

     * global server configuration parameter "formFallbackCharset"
       (in the section "ns/parameters").

   The highest precedence has the optional parameter, followed by the
   per-server configuration parameter and the global configuration
   parameter.


 - Provide a hint when cache-entry is too large for caching

   Background: the size of the entry is typically determined after the
   execution of a potentially expensive query. During the eval of the
   command, the cache entry is locked and forces a
   serialization. However, this means that in these cases the
   situation is worse than without a cache, where some queries can be
   executed in parallel. We faced the situation of an expected
   slowdown of the server with many "create entry collision", where
   due to application matters, an entry was becoming too large. This
   situation is not easy to debug, especially in stress
   situations. The log message would have helped a log to identify the
   cause.

 - Added support for multibyte numeric entities

   This change supports conversion of numeric entities representing
   multibyte characters into HTML in "ns_striphtml" and
   "ns_unquotehtml". Technically, the numeric entities represent
   Unicode code points, which are transformed into UTF-8
   serialization.  Every entity represents a single code point; The
   values can be provided in decimal or hexadecimal notation. Before
   this change, only single byte numeric entities were
   supported. ASCII control characters (decimal 0-31) are ignored as
   before.

 - New and extended commands:

   * ns_unquotehtml /text/

     This command is the inverse operation of "ns_quotehtml". It
     replaces the named and numeric entities in the provided string
     with the native values. The command is similar to "ns_striphtml",
     but "ns_striphtml" removes as well other HTML markup which might
     not be desired in all cases.

     This change fixes as well a bug with numeric entities (the old
     code assumed, these are starting directly with a number after the
     ampersand) and it adds support for numeric entities with
     hexadecimal values (so far with the same value range as for
     decimal numeric entities).

   * ns_subnetmatch /subnet/ /ipaddr/

     Determine, if a provided IP address (IPv4 or IPv6) is included in
     a subnet specification, which is provided in CIDR notation. The
     command makes internal NaviServer functionality available at the
     Tcl level.  The regression test was extended to cover the
     functionality.

     The command ns_subnetmatch validates the provided subnet
     specification (IPv4 or IPv6 address followed by slash and number
     of significant bits) and the provided IP address and tests whether
     the IP address is in the implied range. The command returns a
     boolean value as the result. When comparing an IPv4 and IPv6
     address/CIDR specification or vice versa, the result is always
     false.

     The function can be use when e.g. restricting access to certain
     functionality to some subnets. The function can be used as well
     to check, whether an IP address is an IPv4 or IPv6 address.

      Examples:
        % ns_subnetmatch 137.208.0.0/16 137.208.116.31
        1

        % ns_subnetmatch 137.208.0.0/16 112.207.16.33
        0

        % ns_subnetmatch 2001:628:404:74::31/64 [ns_conn peeraddr]
        ...

        # Is IP address a valid IPv6 address?
        % ns_subnetmatch ::/0 $ip

        # Is IP address a valid IPv4 address?
        % ns_subnetmatch 0.0.0.0/0 $ip

   * ns_connchan: Added new subcommand "ns_connchan connect"

     "ns_connchan connect" is similar to "ns_connchan open", except
     that it does not send an HTTP request (HTTP method, URL, and
     header fields) but just opens the connection. It can be used for
     some non-HTTP communication over TCP and TLS over the ns_connchan
     infrastructure.

   * ns_parseheader, Ns_ParseHeader(): return the field
     number (index) of the parsed entry

     Previously, there was no explicit feedback, what field of an
     "ns_set" has been parsed by "ns_parseheader". Now, in success
     cases, the function returns the index of the new/modified
     entry. This function made it possible to generalize and simplify
     the Tcl-level parsing of "multipart/form-data"
     significantly. Additionally, a new optional argument "-prefix"
     was added. When specified, it adds the specified prefix to the
     key.

   * ns_setcookie, ns_deletecookie

     Mozilla and Chrome changed the default value for SameSite of
     cookies from "none" to "lax" in February and Aug 2020. Cookies
     that explicitly set SameSite=None must also set the "Secure"
     attribute.

     In order to mirror this change of policy in NaviServer and to
     reduce necessary code changes, the default behavior for setting
     or deleting cookie is now samesite "lax" (when "-samesite" is not
     explicitly specified).  When trying to set a cookie with
     "-samesite none" without the "-secure" flag, a warning is
     generated, and the "-samesite lax" is assumed, since major
     browsers announced that these will reject these cookies soon.


API changes:

 - ns_getform, ns_parsequery, and ns_urldecode

   New optional parameter "-fallbackcharset". See above for details.

- ns_parsequery: added option "-charset" and raise exception on failure

   The new option "-charset" can be used to add a charset for the
   result encoding of the passed-in HTTP query.

   In case the charset is UTF8 (default on most platforms), and the
   content is invalid UTF-8, an exception is raised (similar to
   ns_urldecode). This can be addressed by parameter
   "-fallbackcharset" (See above for details).

 - ns_deletecookie: added support "-samesite" flag for ns_deletecookie.

   Since "ns_deletecookie" sets internally a cookie, some browsers
   might ignore in the future certain cookie requests (e.g. when
   "-samesite" is not used or set to "none" on non-secure connections).

 - ns_trim enhancements:
   The new option "-prefix ..." can be used to strip a string
   (such as ">> ") from every line starting with it.

 - Potential incompatibilities
    * "ns_urldecode" and "ns_getform" will raise an exception
      when invalid UTF-8 data is tried to be interpreted as UTF-8
      and no fallback charset is provided. Invalid UTF-8 data
      causes trouble with external components such as
      Tdom or databases and opens vulnerability vectors.


Performance Improvements:

 - Improve "cachingmode none"

    "ns_cache_eval" works as follows:
     1) create a temporary cache entry for the key
     2) lock the cache-key (to avoid multiple parallel executions)
     3) execute the query
     4) store the result for the entry on success
     5) unlock the cache-key

    Previously, "cachingmode none" was simply avoiding to store the cached
    values (step 4), but was serializing calls for a cache key as in
    default caching modes. This was leading easily to cache entry collisions.

    Now, "cachingmode none" is avoiding all steps 1..5 (therefore
    no serialization and no cache collisions).

    See also: https://openacs.org/forums/message-view?message_id=5665480

Bug Fixes:

  - Improved robustness of "ns_parseurl" for handling query parameters
    and fragments for partial URLs

    * fix over-eager collecting of URL components in tail
    * extended regression test

  - Fixed Ns_ResetFileVec NOT to invalidate residual Ns_FileVec
    buffer.q (caused problems under Windows).

  - ns_striphtml: Fixed probably very old bug for markup immediately
    after an entity

    This bug fix handles cases, where e.g. two entities are in a text
    right next to each other, like e.g. in the string
    "hello&lt;&gt;world". The old code was correctly decoding the
    first entity, but output the second one literally.

  - Fixed compilation for C++, which was introduced in 4.99.23
    to avoid usage of reserved C identifiers

    Many thanks to Brendan Graves for reporting the problem.

  - Added missing named entities "apos" and "quote". These have been
    missing since ages.

  - Provide an error message when the configured locale is not
    installed on the host.

    This change causes NaviServer to abort, when the configured locale
    is not installed on the host. Typically, this locale is e.g. used
    by "ns_strcoll" for determining the default collating order. The
    configuration file for the regression testing sets the environment
    variable LANG to "en_US.UTF-8". This means that for running the
    stock regression test, this locale must be installed on the
    system. Before this change, NaviServer could crash at runtime when
    trying to access the default locale (as e.g. in "ns_strcoll")

  - Added support for "_charset_" field for default charset in
    multipart/form-data (RFC 7578, section 4.6)

    RFC 7578 (July 2015) defines an optional "_charset_" entry in the
    form (typically provided as hidden form field) to specify the
    charset of text entries. This is now supported as well by
    NaviServer. This is apparently a seldom used feature.

Documentation improvements:
---------------------------

 - Improved the following man pages:

       doc/src/manual/admin-install.man
       doc/src/naviserver/ns_conn.man
       doc/src/naviserver/ns_connchan.man
       doc/src/naviserver/ns_cookie.man
       doc/src/naviserver/ns_crypto.man
       doc/src/naviserver/ns_getform.man
       doc/src/naviserver/ns_http.man
       doc/src/naviserver/ns_httptime.man
       doc/src/naviserver/ns_log.man
       doc/src/naviserver/ns_parseheader.man
       doc/src/naviserver/ns_parsequery.man
       doc/src/naviserver/ns_parseurl.man
       doc/src/naviserver/ns_rlimit.man
       doc/src/naviserver/ns_urldecode.man
       doc/src/naviserver/ns_urlencode.man
       doc/src/naviserver/ns_valid_utf8.man
       doc/src/naviserver/textutil-cmds.man
       nsdb/doc/mann/ns_db.man


Configuration Changes:
----------------------

 - Updated OpenACS sample configuration file
    * reflect recent Oracle (tested with Oracle 19c)

    * added documentation for "StaticCSP", "CookieNamespace",
      "NsShutdownWithNonZeroExitCode", "LogIncludeUserId"


Code Changes:
-------------

 - Set Tcl error code "NS_INVALID_UTF8" for errors due to invalid UTF-8

 - Changed Tcl error code "NSCACHE" to "NS_CACHE". Now all
   NaviServer-specific error codes start with the prefix "NS_".

 - Extended regression test

 - Improve Tcl version compatibility

   * Removed -DTCL_NO_DEPRECATED from default CFLAGS to cope with
     recent deprecation in Tcl 8.7a5

 - Code Cleanup
     . Do not declare reserved C identifiers
     . Improved type cleanness
     . Refactored file-based multipart form parser to make logic
       explicit (Tcl code)

 - Improved comments, fixed typos

 - Marked "ns_set_precision" as deprecated, since there is no
   reason why not setting the Tcl variable ::tcl_precision directly.

 - Don't hard-wire port for HTTPS testing to 8443

   The setup code looks now for a free port for HTTPS connections
   starting with 8443, and remembers the free port in the
   configuration value "tls_listenport" and "tls_listenurl". This is
   now fully analogous to the setup of the plain HTTP testing (setting
   "listenport" and "listenurl")

 - Silence warning with recent versions of gcc when certain values of
   _FORTIFY_SOURCE/-Wstringop-overflow are set.


Changes in NaviServer Modules:
==============================

 22 files changed, 8447 insertions(+), 1429 deletions(-)

 - general: Updated obsolete ChangeLog files and
   replaced these by automatically generated ones.

nsdbpg:
-------

 - Raise exception when a value for a bind variable contains a NUL
   character. This value is explicitly forbidden in text strings
   passed to PostgreSQL.

 - Let "ns_pg" report available subcommands even when handle is not
   specified.  This makes the command compatible with the "icanuse"
   feature in OpenACS.


nsoracle:
---------
 - Added support for output columns of type SQLT_TIMESTAMP or SQLT_TIMESTAMP_TZ

   This change fixes a bug, where SQL queries of the form

         SELECT TO_TIMESTAMP(sysdate) FROM dual

   lead to errors for the form:

         Database operation "getrow" failed (exception 1406, "nsoracle.c:3659:Ns_OracleGetRow:
         error in OCIStmtFetch(): ORA-01406: fetched column value was truncated

   The driver needs for several output types special rules, where the
   timestamp cases were not supported so far. It is also recommended
   to set the according environment variables specifying the output
   format in the configuration server of NaviServer, such as e.g.

        set ::env(NLS_TIMESTAMP_FORMAT) "YYYY-MM-DD HH24:MI:SS.FF6"
        set ::env(NLS_TIMESTAMP_TZ_FORMAT) "YYYY-MM-DD HH24:MI:SS.FF6 TZH:TZM"

   For testing in you local Oracle installation, you might test the
   output formats (and the required sizes with the following snippet
   for sqlplus:

       COLUMN localtimestamp format a40
       COLUMN systimestamp format a40
       COLUMN ts_bytes format a80

       alter session set nls_timestamp_format='YYYY-MM-DD HH24:MI:SS.FF6';
       select localtimestamp, length(localtimestamp), dump(localtimestamp) ts_bytes from dual;

       alter session set nls_timestamp_tz_format='YYYY-MM-DD HH24:MI:SS.FF6 TZH:TZM';
       select systimestamp, length(systimestamp), dump(systimestamp) ts_bytes from dual;

       alter session set nls_timestamp_tz_format='YYYY-MM-DD HH24:MI:SS.FF6 TZR';
       select systimestamp, length(systimestamp), dump(systimestamp) ts_bytes from dual;

 - Code cleanup, ensure silent compilation with standard compiler settings
 - Improved spelling

ECDSA
letsencrypt:
------------
 - Added option to produce certificates with ECDSA

   Prior to this change, all certificates were using RSA keys. Since a
   while, keys based on elliptic curves became the preference of
   letsencrypt.

 - Improved spelling


**********************************************************************
# NaviServer 4.99.23, released 2021-12-29
**********************************************************************

 70 files changed, 1431 insertions(+), 566 deletions(-)

New Features:

 - Improved hash algorithms for improved security

   The new version supports SCRAM (Salted Challenge Response
   Authentication Mechanism), which is one of the newer recommended
   password hash algorithms to replace the classic salted SHA1
   approaches. The classical hash algorithms become easier to attack
   via high-performance hashing hardware (GPUs).  NaviServer supports
   now SCRYPT and SCRAM (when compiled with more recent versions of
   OpenSSL; SCRYPT requires at least OpenSSL 3.0. SCRAM requires OpenSSL 1.1)

   The actual hash function of SCRAM is PBKDF2 [RFC2898] with HMAC as
   the pseudorandom function (PRF) and with dkLen == output length of
   HMAC == output length of the digest function.

   Here is an example of using pbkdf2_hmac for the hash function of
   SCRAM-sha-256. RFC 7677 recommends to use 15K iterations for PBKDF2:

      ::ns_crypto::pbkdf2_hmac \
               -digest sha256 \
               -iterations 15000 \
               -secret $password \
               -salt $salt]

   OpenACS supports already switching to from salted SHA1 to SCAM (or
   SCRYPT) via configuration variable.


 - Better Unicode support, including emojis requiring 4-byte UTF-8 characters.

   Earlier versions of NaviServer and the nsdb* database drivers
   assumed in a few places that Tcl-internal UTF-8 is also valid UTF-8
   for external sources, which is often, but not always true. Now, the
   proper export functions are everywhere called.

   The new code was tested with Emojis up to Unicode 13 (many thanks
   to Wolfgang Winkler)

   This change affects as well the database driver module "nsdbpg".

 - ns_trim enhancements:
   The new option "-prefix ..." can be used to strip a string
   (such as ">> ") from every line starting with it.

 - extended time unit support (added "w" for weeks and "y" for years)

 - Added an experimental global parameter "nocache" to ease to
   experiment with horizontal scaling. As a consequence, "ns_cache
   eval" becomes a dummy operation.

 - Added an experimental command "ns_baseunit"

      ns_baseunit ?-size size? ?-time time?

   Convert from memory units or from time units to its base value
   using the NaviServer internal converters, which are used the same
   way for various commands.  The base unit for a memory size is a
   byte, for a time value a second). This command is necessary to
   provide Tcl-level commands calculating with these units to support
   uniform interfaces (e.g., calculating cache partition sizes base on
   values such as 2MB).

   Either "-size" or "-time" has to be specified.

      % ns_baseunit -size 10KB
      10240

      ns_baseunit -time 2.5h
      9000

 - Added an experimental command "ns_strcoll"

       ns_strcoll ?-locale locale? string1 string2"

   This command compares lexicographically string1 with string2
   according to the current locale collation and returns an integer
   greater than, equal to, or less than 0, depending on whether
   string1 is greater than, equal to, or less than string2. The
   command is necessary in cases, where e.g., the sorting order from
   the database (normally based on local collation) is different from
   default Tcl sorting order to provide a uniform interface with the same
   sorting orders. The name is derived from the baseline POSIX
   function call.

   The command is suitable for usage in the lsort command:

      % set l {Bor Bar Bär}
      % lsort -command ns_strcoll $l
      Bar Bär Bor

      % lsort $l
      Bar Bor Bär

   Note that the output of the command depends on the correct
   installation of locales on the host. Furthermore, the output of the
   command varies depending on the C library's implementation, which
   might differ for some locales/charsets between platforms.

Performance Improvements:

 - Increase scalability on DB operations by reducing DB pool locks

   On high load servers, the total number of locks and busy locks on
   the DB pools might become quite high. The new code caches these
   statistics in the handles (which are per thread, requiring no
   locks) and transfers the aggregated values on handle closes or
   statistics calls.

 - Set default for "concurrentinterpcreate" to "true" for Tcl 8.6 or
   newer. Versions up to at least Tcl 8.5 are known to crash in case
   two threads create interpreters at the same time. These crashes
   were hard to reproduce, but serializing interpreter creation
   helped. Since all our major servers are running for several years
   without problems with this parameter turned on the default is now
   set to "true", when NaviServer is compiled with Tcl 8.6 or newer.


Bug Fixes:
 - Fixed memory leak in "nsv_dict get" operations.


Documentation improvements:
---------------------------

 - Improved the following man pages:

        doc/src/manual/admin-tuning.man
        doc/src/naviserver/commandlist.man
        doc/src/naviserver/ns_adp_include.man
        doc/src/naviserver/ns_baseunit.man
        doc/src/naviserver/ns_cache.man
        doc/src/naviserver/ns_charsets.man
        doc/src/naviserver/ns_choosecharset.man
        doc/src/naviserver/ns_connchan.man
        doc/src/naviserver/ns_cookie.man
        doc/src/naviserver/ns_cookiecharset.man
        doc/src/naviserver/ns_crypto.man
        doc/src/naviserver/ns_encodingforcharset.man
        doc/src/naviserver/ns_encodingfortype.man
        doc/src/naviserver/ns_formfieldcharset.man
        doc/src/naviserver/ns_ictl.man
        doc/src/naviserver/ns_job.man
        doc/src/naviserver/ns_register.man
        doc/src/naviserver/ns_schedule.man
        doc/src/naviserver/ns_setformencoding.man
        doc/src/naviserver/ns_shutdown.man
        doc/src/naviserver/ns_sleep.man
        doc/src/naviserver/ns_sockcallback.man
        doc/src/naviserver/ns_sockopen.man
        doc/src/naviserver/ns_strcoll.man
        doc/src/naviserver/ns_time.man
        doc/src/naviserver/ns_urlcharset.man
        doc/src/naviserver/ns_valid_utf8.man
        doc/src/naviserver/textutil-cmds.man


Configuration Changes:
----------------------

 -  Ease configuration via environment variables

    This feature is useful to manage many NaviServer instances with
    mostly identical configurations without having to provide multiple
    configuration files (e.g. for Docker setups, or clusters).

    The sample configuration for of OpenACS (openacs-config.tcl)
    contains now a Tcl dictionary with default values:

      set defaultConfig {
         hostname   localhost
         ipaddress  127.0.0.1
         httpport   8000
         httpsport  ""
         server     "openacs"
         serverroot /var/www/$server
         logroot    $serverroot/log/
         homedir    /usr/local/ns
         bindir     $homedir/bin
         db_name    $server
         db_user    $server
         db_host    localhost
         db_port    ""
     }

    These configuration values (keys of the dict) can be overridden by
    environment variables prefixed with "oacs_" followed by the
    parameter name. One can change the default port specified in the
    configuration file for plain HTTP connections by e.g., providing it
    via environment variables:

        oacs_httpport=8101 /usr/local/ns/bin/nsd -i -t ....



Code Changes:
-------------
 - Extended regression test

 - Code Cleanup
     . Do not declare reserved C identifiers

 - Improved comments, fixed typos

 - Marked "ns_set_precision" as deprecated, since there is no
   reason why not setting the Tcl variable ::tcl_precision directly.


Changes in NaviServer Modules:
==============================

 8 files changed, 697 insertions(+), 283 deletions(-)


nsdbpg:
-------

 - Extended added support for UTF-8 including emojis (see above)

 - Added "ns_pg pid /handle/" to return the current backend PID
   without SQL parsing.  This command is about 100x faster than using
   "select pg_backend_pid()" and can be used e.g. for deploying
   prepared statements.

 - Some code cleanup and modernization

 - Added minimal documentation of ns_pg* API in README file

 - Bumped version number to 2.6

nsstats:
--------

 - improved handling of fractional seconds
 - added summary line with total savings to cache statistics
   (to estimate consequences of eliminating this cache)
 - improve bread-crums for "mapped" server URLs
 - added user interface for unmapping URLs from connection pools

nsodbc:
-------

 - adjust code with current prototypes
 - fix warnings from static checkers

nsshell:
--------

 - Improved source code documentation
 - Updated PRISM.JS libraries links, to prevent X-Content-Type-Options errors

letsencrypt:
------------

 - Removed obtaining the intermediate cross-signed certificate, since this does not seem
   to be required anymore
 - Improved source code documentation


**********************************************************************
# NaviServer 4.99.22, released 2021-08-25
**********************************************************************

 93 files changed, 4216 insertions(+), 1465 deletions(-)

New Features:
-------------

 - Added support for macOS machines with the M1 processor.

 - ns_http improvements:
   . Added proxy handling for [ns_http]
   . Added handling of charsets in ns_http get requests (for non-binary MIME types)

 - Extended default mime-types:
   . Added "jpeg/xl" to the default MIME types (specified in IANA provisional list)

 - Better handling with invalid UTF-8 (also relevant for security reasons)
   . new function "ns_valid_utf8" to check whether a byte-array contains
     a valid UTF-8 byte sequence

   . Check internally the validity of UTF-8 and complain in the system
     log when invalid characters are encountered. Note that Tcl
     transforms sometimes invalid UTF-8 into valid UTF-8 (e.g., URL
     /x%c3.) such that the exact analysis of potential attacks can
     become complex.

   . Proper encoded URLs contain just a subset of 7-bit US ASCII. The
     general problem of handling UTF-8 in request headers is actually
     quite complex and spread over several RFCs. The current HTTP
     specification (RFC 7230) states that "Parsing an HTTP message as
     a stream of Unicode characters, without regard for the specific
     encoding, creates security vulnerabilities due to the varying
     ways that string processing libraries handle invalid multibyte
     character sequences that contain the octet LF (%x0A)." ... older
     RFCs allowed explicitly ISO8859-1.  However, all recent browsers
     code properly encode UTF-8 in the URLs.  So, in theory, a server
     could reject uncoded "binary" data, and assume this data is
     coming from hacking attacks. However, this change just adds a
     warning for these cases.

   . UTF-8 validity checking is performed for URLs in percent-encoded
     and in non-encoded form

 - "ns_parseurl" reform: make URL conformant with RFC 3986

    Previously, the parsing of URLs as performed by "ns_parseurl" was
    more driven by heuristics than by standards. The new version
    parses now URLs according to RFC 3986 (checking as well for valid
    characters in user-defined URL components when the new option
    "-strict" is used). Most internal usages of Ns_HttpParseHost() are
    non-strict to provide good backwards compatibility.  The function
    now parses as well the userinfo in the authority. (authority =
    [userinfo "@"] host [":" port]).

 - Added command: "ns_parsehostport ?-strict? string"

   This command implements a subset of "ns_parseurl" by just trying to
   parse the provided string into "host" and "port" (when
   available). The command handles also the IP literal convention as
   specified in RFC 3986 for parsing IPv6 addresses with ports.

 - Added automated reloading of server certificates when SIGHUP is
   received. While in previous version it was necessary to restart the
   server, when certificates were renewed (e.g., via letsencrypt), the
   new version reloads certificates when it receives a SIGHUP signal.


Bug Fixes:
----------

 - Make sure to nul-terminate IPv4 portion in V4MAPPED addresses.

 - Fixed a potential race condition on peer and proxy IP address,
   where on e.g., pipelined requests the request structure is already
   reused in a new request, while the old connection is used for
   logging. This could result in incorrect peer addresses in the
   access.log

 - More precise execution of scheduled procs

   Background: previously, the scheduling of repeated scheduled procs
   was based on the last finish time. This has the consequence that
   the execution time will drift away more and more from a starting
   time, depending on the runtime of certain jobs. If one has e.g., a
   service that should run every minute, some of these minutes might
   be skipped by the cumulative drift on a long running server. New
   repeated scheduled procs on the original scheduled time rather than
   on last finish time.

 - Fixed Ns_StrTrimRight() to avoid damaging of UTF-8 characters

   Background: Up to now, NaviServer was using "CHARTYPE(space, c)" to
   determine, which characters can be trimmed at the end of a string.
   Unfortunately, there exists characters, which are classified as
   "space", but which can be trailing bytes with different semantics
   in multibyte UTF-8 characters (e.g., 0x85). When these bytes are
   stripped the result are invalid UTF-8 characters.

 - Added support for handling potentially negative time values when
   Ns_GetTime() is non-monotonous

   Background: The time of Ns_GetTime() is determined by
   gettimeofday() is therefore potentially affected by discontinuous
   jumps in the system time (e.g., if the system administrator
   manually changes the system time).

 - nsproxy: Disambiguate the name of the helper command with the name of the module

   NaviServer could get confused between the helper command "nsproxy"
   and the shared object of the module (called nsproxy.so). Since for
   module-loading, the suffix is optional (to support multi-platform
   config files), there as a potential confusion. The helper command
   is now called "nsproxy-helper".

 - Fixed list of charsets as returned by "ns_charsets".

   Previously, "ns_charsets" returned just the mapped charsets (where
   the name of the charset as defined in Tcl and by IANA differs). So
   e.g., "utf8" was not reported back. Now, the full is reported
   back. Additionally, more recent mappings were added.

 - Bugfix for "ns_http connect": Linux sometimes returned error (false positive)

   Sometimes "ns_http run SOMEHOST:PORT" returned under Linux an error
   of the form "can't connect to SOMEHOST port PORT: operation now in
   progress".  This problem could have occurred on connections to hosts
   where the DNS entries have multiple IP addresses associated. This
   error only showed up on the first connection attempt (e.g., after a
   server restart, or on no connections to this host for e.g., a few
   hours), all later attempts with identical parameters worked without
   problems. It turned out that sometimes - while working through the
   associated IP addresses - the call "getsockopt(sock, SOL_SOCKET,
   SO_ERROR, ...)"  retrieved errno 113 <No route to host> from the
   socket, maybe related with routing table lookup.

 - Improved log messages concerning limit of number of open files

 - Improved handling of running out of memory when creating threads
   from Tcl

 - Fixed potential race condition in logging during shutdown

 - Fix potential bug in openssl.m4 (could check for files on a wrong path)


Documentation improvements:
---------------------------

 - Improved the following man pages

        doc/src/manual/admin-config.man
        doc/src/manual/admin-maintenance.man
        doc/src/manual/admin-tuning.man
        doc/src/manual/c-driverdb.man
        doc/src/manual/main-history.man
        doc/src/naviserver/commandlist.man
        doc/src/naviserver/ns_cache.man
        doc/src/naviserver/ns_conn.man
        doc/src/naviserver/ns_crypto.man
        doc/src/naviserver/ns_getcontent.man
        doc/src/naviserver/ns_http.man
        doc/src/naviserver/ns_locationproc.man
        doc/src/naviserver/ns_log.man
        doc/src/naviserver/ns_parseurl.man
        doc/src/naviserver/ns_schedule.man
        doc/src/naviserver/ns_sendmail.man
        doc/src/naviserver/ns_urlspace.man
        doc/src/naviserver/ns_write.man
        nsssl/doc/mann/nsssl.man

 - Added examples for "ns_getcontent" to the manual pages

 - Improved sample configuration files:

   . Added a section for the sample config files how to use the
     letsencrypt NaviServer module
   . Updated cipher configurations as recommended by Mozilla in
     sample configuration files.



Code Changes:
-------------
 - Improved naming of functions
 - OpenSSL: aligned code with current snapshot of OpenSSL 3.0* (3.0.0-beta3-dev)
 - Aligned stubbed functions with Linux prototypes (use "restrict" keyword)

 - Extended regression test
    . Improved setup in tests for testing with private keys
    . Added testing for application/json with UTF-8 charset vis ns_http
    . Fixed handling of ns_hostbyaddr under macOS
    . Added 90 additional tests

 - Code Cleanup
    . Improved security by reducing usage of "ns_mktemp":
      use on the Tcl level "file tempfile ..." (introduced in Tcl 8.6)
      instead of "ns_mktemp" whenever possible.
    . Do not require to have tcllib package "try" installed when using
      Tcl 8.6 or newer
    . Use also in test cases reentrant version of localtime()
    . Reduced (harmless) data races
    . Fixed issued found by facebook infer 1.1.0
    - Avoided passing NULL after the last typed argument to a variadic function

 - Added ability to pass "CFLAGS_OPTIMIZE=..." to "make"
   (eases build specific optimization)

 - Improved comments, fixed typos


**********************************************************************
# NaviServer 4.99.21, released 2021-04-09
**********************************************************************

 64 files changed, 939 insertions(+), 536 deletions(-)

New Features:
-------------

 - Logging improvements: Added parameter "logsec" and "logthread" for
   section "ns/parameter" to make logging of full timestamps and
   thread info optional. This gives more control to a developer to
   shorten the log entries e.g. on development instances by excluding
   certain values.

 - Made "ns_http ... -decompress ... "obsolete in favor of new option
   "-raw".  This fixes as well a crash.


Bug Fixes:
----------

 - Fixed computation of "location" of a request for cases where the
   network driver is not installed globally. The value of [ns_conn
   location] (and the redirect target) is often, but not always
   determined by the host header field as used for virtual servers.

 - Fixed handling of sendBodyLength in ns_http

 - Fixed handling of user-ids in nscp.

 - Fixed potential segmentation violation in debug output, when (a) the
   network driver is installed locally, and (b) the content of host
   header field cannot be located in virtual server map (fallback to
   validation via driver data).

 - Fixed potential segmentation violation when nsd is called with '-c'
   and '-t' and the config file contains no "home" parameter in the
   config file. The fix simplifies the logic, and performs same
   configuration of nsconf.home whenever "-c" is used in the command
   line.

 - Increase sysadmin-friendliness of OCSP handling in error cases: In
   case OCSP (Online Certificate Status Protocol) is activated and the
   connection to the AIA-server is blocked, do not reject all traffic
   but behave like in a configuration without having OCSP activated,
   and complain the system log.  Background: Sometimes requests to the
   let's encrypt AIA server seems to be blocked by
   firewalls. Previously, in such situations, all traffic was
   blocked.

 - Relax bailing out on malloc(0), since at least the OpenSSL 3a*
   versions use this frequently on certain configurations. Calls of
   malloc(0) are essentially useless and dangerous, but we cannot
   avoid these.

Performance improvements:
-------------------------

 - Added support for TCP_NODELAY for https sockets via configuration
   option "nodelay" in the nsssl driver section. For whatever reasons,
   NaviServer handled so far this option. The option can reduce the
   time of connection calls via https (clearly measurable in benchmark
   setups).


Documentation improvements:
---------------------------

 - improved the following man pages

        doc/src/manual/admin-config.man
        doc/src/manual/admin-tuning.man
        doc/src/manual/main-history.man
        doc/src/naviserver/ns_http.man
        doc/src/naviserver/ns_http.man
        doc/src/naviserver/ns_write.man
        nsdb/doc/mann/ns_db.man

Configuration Changes:
----------------------

 - New options "logsec" and "logthread" for section "ns/parameter"
   (see above)


Code Changes:
-------------
 - Extended regression test to cover e.g. the error cases from above.

 - Code Cleanup
    . Removed obsolete and deprecated functions ctime_r()
      and asctime_r() in favor of strftime().

    . Removed calls to deprecated Tcl functions

    - Don't pass (implementation-defined) NULL as last argument of a
      variadic function.

    - Usual cleanup, such as reduced implicit type conversions,
      removed useless casts, removed dead assignments

 - Improve comments, fixed typos


**********************************************************************
# NaviServer 4.99.20, released 2021-01-17
**********************************************************************

 380 files changed, 27639 insertions(+), 12103 deletions(-)

New Features:
-------------

 - Ns_Time reform

   * Support for time units:
     . arguments of functions accepting time durations can be provided
       now with a time unit suffix (such as ms, s, m, d). These values
       can be written e.g. as 1.5ms, 3h and the like.
     . units can be used as configuration values wherever appropriate
     . time values wherever appropriate in documentation
     . commands using Ns_ObjvTime can be specified now with time units
     . This change is fully backward compatible for all commands
       and configuration options accepting seconds, which was normally the case.
     . All sample configuration files have been updated with time units

     . nsproxy: The only exception to the precious sentence is nsproxy,
       where durations we specified in earlier releases as
       milliseconds. This is a POTENTIAL INCOMPATIBILITY with previous
       versions. These parameters are
        * config parameters of the nsproxy module
          "evaltimeout", "gettimeout", "idletimeout",
          "recvtimeout", "sendtimeout", "waittimeout"
        * ns_proxy get: changed "-timeout" parameter to time unit value
        * ns_proxy wait: changed optional "timeout" parameter to time unit value

    * Change granularity from seconds to Ns_Time (internally and in Tcl API)
      . Added proper handling of negative values in Ns_Time (was
        broken/not implemented)
      . Upgraded scheduling machinery from seconds to Ns_Time values
      . Extended Ns_Time arithmetic (Ns_DiffTime()) to handle positive
        and negative Ns_Time values
      . Extended regression test for ns_time significantly
      . Ns_After(), Ns_ScheduleProc(), Ns_ScheduleProcEx(): change
        argument from int secs to Ns_Time
      . Marked Ns_ScheduleProc() as deprecated, Ns_ScheduleProcEx()
        should be used instead.
      . ns_schedule_proc, ns_after: support time specs with time units
        (instead of only full seconds)
      . Ns_TimeToMilliseconds(): new API call for converting positive
        and negative Ns_Time values to ms
      . Ns_DStringAppendTime(): format times in a more compact form (no
        trailing zeros)
      . Use consistently Ns_TimeToMilliseconds() to convert Ns_Time to ms
      . Ns_ObjvTimeRange, Ns_CheckTimeRange(): support to specify time
        ranges in argument handling
      . Trim trailing zeros after comma point when printing Ns_Time,
        represent as int when possible
      . "ns_info scheduled" returns now timestamps in sub-second
        resolution (with a second faction).  By this, the runtime of the
        scheduled procedure can be determined on the sub-second level.
        (potential incompatibility)
      . Added handling of "schedmaxelapsed" on the sub-second level.

 - HTTP client request logging

   NaviServer can now optionally write a logfile for outgoing HTTP
   requests initiated via "ns_http". This is important for webservers
   that are dependent on other web services for the healthiness and
   performance. The logfile is similar to the access.log and suitable
   for automated analysis. Previously, NaviServer was "blind" on that
   data. Now it is easier to provide data about the performance of
   external services (e.g. cloud services such as authentication, Google
   Firebase Cloud Messaging, Office 365, ...)

   To activate HTTP client request logging, a new config-file section
   "ns/server/$server/httpclient" was created where logroll, logrollfmt
   and the other usual logging parameter can be specified.

  - New command line option for NaviServer: "-T"

    When this option is used, NaviServer just checks the configuration
    file (specified as usual by "-t") for syntax errors.  This option
    should be used on production sites to reduce the downtime of a
    server in case of typos.

 - Added support for "100 CONTINUE"

   This feature is in HTTP since a very long time, but not widely
   supported although useful (best support is currently in curl). When
   the client sends "Expect: 100-continue", the server can check the
   header fields and provide an early feedback, whether it is useful to
   transmit the full body. This way, e.g. content which is too large can
   be rejected quickly.

 - Improved server liveliness under high load (improved and configurable
   handling of connection queue overrun)

   When NaviServer processes an HTTP request, it is received (head and
   body) and associated with a connection thread pool. If the thread
   pool has a thread free, the request is directly assigned to this
   thread. Otherwise, the request is added to a queue of the connection
   pool, waiting for a connection thread.  Since the queue has a limited
   size (limited by "maxconnections"), this queue might overrun. In this
   situation, the received request is added to a waiting list. Here is,
   where the behavior is now improved.

    1) previously, as soon as there were entries in the waiting list, no
       more fresh requests were accepted by the driver (just working on
       waiting requests). While this behavior is sensible if only one
       connection pool is available, it causes a blocking behavior in
       cases, when a single connection pool overruns but others could
       continue. Now, more fresh requests are still accepted in this
       situation.

    2) In addition, it is now possible to configure the overrun behavior
       via two pool parameters:
       a) pool parameter "rejectoverrun": when set to true, NaviServer sends on
          queue overruns an error "503 service unavailable". The overflowing
          request is not added to the waiting list.
       b) when (a) is set, it is possible to specify parameter "retryafter"
          with a time interval to add reply header field "Retry-After" to the
          503 response. (see https://tools.ietf.org/html/rfc7231#section-7.1.3)

   When "rejectoverrun" is false (default) then behavior is similar to
   before, accept the server does not fully block. The request is kept in
   the waiting list, which is checked, whenever a request finishes. For
   the client, there is no need to resubmit the request, which will be
   proceed eventually. Technically, this means an arbitrary large queue.

   When "rejectoverrun" is true, then the request causing the overrun is
   rejected, and will have to be resubmitted by the client (maybe
   automatically, when "Retry-After" is specified. However, the client
   support for "Retry-After" is rather bad.

   For busy sites, "rejectoverrun" is probably the better behavior,
   since no background queuing in the waiting list is performed. For
   now, we keep the old behavior as default for better backwards
   compatibility.  The default might change in the future.

 - General support for running NaviServer behind a reverse proxy server

   This change provides general support for running NaviServer behind a
   reverse proxy.  Previously, the support was rather punctual (e.g. for
   nslog). Reverse proxy mode is activated by setting the global
   parameter (in section "ns/parameters") named "reverseproxymode" to
   true (default false).

   Current limitation: In the current implementation, NaviServer supports
   only the "X-Forwarded-For" header field, which is supported by most
   proxy servers, treating the first provided IP-address as the client
   IP address (see https://en.wikipedia.org/wiki/X-Forwarded-For). The
   newer "Forwarded" header field is currently not supported.

   In the reverse proxy mode, the client address is taken as forwarded
   by the reverse proxy. This has the following consequences:

   * Reported IP address by the following commands.

          ns_conn peeraddr
          ns_server all|running
          ns_writer list
          ns_connchan list

   * Reported IP address in the access.log

   * Context filters (used e.g. for mapping requests to pools)

     In reverse proxy mode, all IP-address specific context filters
     refer to the x-forwarded-for addresses. This makes it possible to
     use context filters (of URLspace commands) based on IP-addresses
     (IPv4, IPv6, with masks) also behind reverse proxy
     servers. Previously the IP-based mapping was just possible when no
     reverse proxy was in use.

 - Allow a single driver to listen on multiple ports:

   This new feature simplifies setups, where a single server is
   listening on multiple ports using the same driver. Previously, it was
   necessary to define separate drivers for such cases, which need
   different names but which are often configured identically.  Together
   with the change introduced in 4.99.19 (support for multiple listen
   addresses) this means that when multiple addresses and multiple ports
   are specified for a single driver, it will listen on the cross
   product of all combinations. The maximum number of listening ports of
   a driver is limited by a compile time constant to
   MAX_LISTEN_ADDR_PER_DRIVER (per default 16).

   To use this feature, specify in the configuration file for "port" in
   the network driver section a space separated list of multiple
   ports. This change is fully backwards compatible, old configuration
   files will continue to work.

 - SSL/TLS improvements:

   * Support for OCSP Stapling

     . NaviServer obtains and provides information about the validity
       of the used certificates. For proving this information, the
       server performs two level of caching: in-memory caching and
       disk caching. When the server receives the first TLS request
       with OCSP stapling turned on, it checks for an already
       retrieved OCSP response. The disk cache file is saved in the
       "log" directory of the server and uses the serial number of the
       certificate to be checked as filename with ".der" as
       extension. When the disk cache file does not exist, an
       http/https request is made to the server issuing the servers
       certificate as defined by the Authority Information Access
       (AIA) Extension. The names of the file and the http/https
       request for the OCSP response can be obtained from the system
       log of the server

     . OCSP Stapling can be turned on in the configuration files (see
       sample configuration files)

     . OCSP Stapling requires OpenSSL 1.1.0 or newer

  * Support for server-side SNI (Server Name Indication (SNI)

     Server-side SNI can be used to use different certificates for
     virtual hosts. In addition to the top-level certificate, different
     certificates can be defined per virtual server (below: srv2). The
     certificate will be registered for all alternate names specified
     for the server.

     In addition to the certificate, also all other OpenSSL specific
     parameters (ciphers, protocols, ...) will be loaded form the same
     place as the certificate. The following example shows the setup for
     two virtual servers "srv1" and "srv2", where the first one is the
     default server.

        ns_section ns/modules {
          # ...
          ns_param        nsssl           ${bindir}/nsssl.so
        }
        ns_section ns/module/nsssl {
          # ...
          ns_param   defaultserver   srv1
          ns_param   certificate     /usr/local/ns/modules/nsssl/srv1.pem
        }
        ns_section "ns/module/nsssl/servers" {
           ns_param   srv1            test.org
           ns_param   srv1            www.test.org
           ns_param   srv2            someotherhost.org
        }
        ns_section "ns/server/srv2/module/nsssl" {
          # ...
          ns_param   certificate     /usr/local/ns/modules/nsssl/srv2.pem
          ns_param   ciphersuites    TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256
        }

     SNI support includes OCSP, DH ephemeral key exchange, reuse of SSLcontexts.


   * Support for OpenSSL "ciphersuites" (TLSv1.3 feature)

   * Support for client-side SNI: new parameter "hostname" for
     "ns_connchan open"

   * Support for removing TLSv1.0, TLSv1.1, TLSv1.2, and TLSv1.3 via
     configuration file


 - ns_http:

    * Clear separation of "-timeout" and "-expire":
       . "-timeout" is used for single communication acts (e.g. connect, read write)
       . "-expire" is used for limiting the full duration of the
         request (also useful for slow read/write attacks).

      Scripts already using the -timeout will most probably not see
      any change unless they are handling huge up/downloads. In such
      cases we will now continue with the request, instead of
      terminating it in the middle.

    * added "-binary" flag to transmit data binary and perform no
      automatic encoding transformations.

 - moved code repository on BitBucket from mercurial to git.
   * adjusted documentation
   * adjusted build system (Makefiles)



 - Logging improvements:

   * New log severity "Debug(timeout)" to force NaviServer to write an entry to the
     systemlog, whenever a timeout occurs. Therefore, the command

        ns_logctl severity Debug(timeout) on

     can be used to debug cases, where NaviServer runs into HTTP status code 503
     (Service Unavailable).

   * Logging of commands with high latency:

     Provide a consistent interface and naming convention for logging
     slow commands for nsproxy, ns_jobs, scheduled procedures and SQL
     (nsdb drivers).

     . nsproxy and nsjobs have a new configuration option "logminduration"

       This configuration option specifies a time-limit for logging
       (long) eval operations to the system log (similar to
       "logminduration" in the database drivers). Set it to a high value
       to avoid logging (e.g. 1d). The default is 1s.

     . scheduled procedures:
       Changed "schedmaxelapsed" to "schedlogminduration" for consistency.
       This is a potential incompatibility for old configurations.


 - New commands:

   * "nsv_dict":

      The new command "nsv_dict" provides thread-safe support for
      setting, getting, updating, and unsetting dict values in nsv
      array.

      Motivation: Some larger OpenACS installations have currently more
      than 1 mio (!) nsv arrays, which comes mostly from creating nsv
      arrays per packages. Most of these arrays have only a few keys
      with very short values. The number of arrays can be greatly
      reduced by supporting complex values (dictionaries), similar to
      REDIS hash values.

      . "nsv_dict" supports nested dicts like in Tcl

      . The following dict commands:

          nsv_dict append  array key dictkey dictvalue:0..n
          nsv_dict exists  array key dictkey:1..n
          nsv_dict get     array key dictkey:0..n
          nsv_dict getdef  array key dictkey:0..n default
          nsv_dict incr    array key dictkey ?increment?
          nsv_dict keys    array key ?pattern?
          nsv_dict lappend array key dictkey dictvalue:0..n
          nsv_dict set     array key dictkey:1..n dictvalue
          nsv_dict size    array key
          nsv_dict unset   array key dictkey:1..n

     . added 41 test cases in regression test for nsv_dict

   * "ns_dbquotelist": similar to "ns_dbquotevalue", but provides
     quoting for Tcl lists.

   * "ns_trim": multiline trim command:
      ns_trim ?-subst? ?-delimiter delimiter? text


 - New features for existing commands/subcommands

   * New subcommands "keys" and "values" for "ns_set":

        "ns_set keys /setId/ ?pattern?"
        "ns_set values /setId/ ?pattern?"

     The commands are similar to the Tcl command "dict keys" and "dict
     values" and can reduce the necessity for loops.

   * Form processing:

      . "ns_getformfile": return a list of filenames when "multiple"
        attribute is provided in the input field and multiple files are
        submitted

      . Decouple content-type processing from HTTP methods:

        Previously, parsing of form data in these two formats happened
        only on POST requests. However, several REST services use often
        also PUT with form data and distinguish POST and PUT methods
        mostly by "add item to a collection" (POST) and process single
        item (PUT) but not by their content-type processing. This change
        eases implementation of REST services.

      . Perform more strict parsing based on "ns_parsefieldvalue" and
        "ns_parseheader" in file-based form parser (for spooled
        content).  Previously, there was a bug with the regexp-based
        parsing, when e.g. a filename of and upload file contained
        e.g. a semicolon.

   * "ns_conn":
      . new subcommand "headerlength"
      . "ns_conn auth" returns now Information about "Bearer"
        authentication (RFC 6750) when applicable, used e.g. in OAuth2
      . "ns_conn peeraddr": New flag "-source" for specifying detailed
        information about the peer, especially useful in combination
        with reverse proxy mode; allowed values are "configured",
        "direct", "forwarded".

   * "ns_cookie": Support explicit setting of "same-site=none"

     In previous version of browsers, no explicit setting
     of the samesite flag was exactly the same as explicit setting.
     Since some browsers switched to a default of "lax", explicit
     setting became necessary.

   * "ns_dbquotevalue": provided a C implementation; was scripted
     before.

   * "ns_connchan":
      . Added option "-server" to "ns_connchan close" to be able
        to cleaning stale handles of every server.

      . Added C-level WebSocket support and buffered output handling.
        The new code is about 200x faster than the Tcl version
        (especially when bytewise XORs are needed), simpler to use (no
        Tcl-leval handling of incomplete frames, split frames, remaining
        leftover from partial writes) and more complete (handling of
        segmented WebSocket messages).

      . "ns_connchan read -websocket ....": returns a dict containing
        the WebSocket data (including payload, WebSocket status bits,
        buffering state, etc.; see documentation and NaviServer
        websocket module for details)

      . "ns_connchan write -buffered ..." handles partial writes via an
        internal buffer (Tcl developer has just to take care about
        writable callbacks when necessary)

      . "ns_connchan wsencode ...": WebSocket frame generation, returns
        binary data based on input parameters suitable for sending on a
        WebSocket channel.

      . "ns_connchan status ..." returns a dict containing the buffering
        status of a channel.

   * "ns_urelencode": added one more option "oauth1" for the "-part"
     argument. The "oauth1" encoding is defined in RFC 5849 Section 3.6
     for the construction of the signature base string and the
     "Authorization" header field.

   * "ns_ictl":
      . "ns_ictl trace idle ...": new tracetype "idle", which fires,
        when a connection thread is idle for the threadtimeout period,
        but minthreads is already reached, and the thread won't
        terminate.

      . "ns_ictl maxconcurrentupdates ?max?": Configuration option
        for specifying the maximum number of concurrent updates
        for interpreter reloads (when epoch increases, e.g. reloads
        on OpenACS).

        Background: For large (say 50-100 connection threads) and busy
        sites (sustained 800 requests per second) with large
        blueprints (e.g. OpenACS) blueprint updates can cause delays
        when all these operations are concurrently performed. The
        blueprint updates happen when the epoch is incremented
        (e.g. in OpenACS: reloads of packages).  A too high number of
        concurrent blueprint updates cases (a) delays in request
        processing (b) increased update times per thread (e.g. up to
        10 seconds). As a consequence, queueing will happen.  This new
        option limits the number of concurrent updates (e.g. to 10)
        leading to smooth operations in such situations. When the
        maximum number of concurrent blueprints is reached, the pending
        updates are delayed until the limit is sufficiently low. By
        default, the value is unlimited.

   * Improved statistics:
     . "ns_server stats" returns now as well dropped requests from queue
       overruns.

     . "ns_info locks": report number of read and write operations for
       rwlocks.

     . "ns_proxy stats": report also the number of running worker
        processes.

   * "ns_getcsv":
     . provide compatibility with RFC 4180
     . accept multi-line input
     . handle quotes in quotes and empty elements
     . optionally stripping unquoted elements (not covered by RFC)

     . optional support for a different quote character (option
       "-quotechar"). Although RFC 4180 specifies double quotes as
       quoting chars, sometimes also different quoting characters,
       which can be now successfully decoded.

   * "ns_parseurl": Support for fragment parsing.  When provided URL
     contains a tail element, this is now parsed info a "query" and/or
     "fragment" component in the result. Previously, the query and
     fragment part was included in the "tail" element.

   * Improved thread naming for log-files: previously, it was not clear,
     from which server some output of the "main" thread originated.
     The new version adds always a server name specific suffix.

   * "ns_driver info": return also "port" and "defaultport"




Bug Fixes:
----------

 - Improved support for newer versions of OpenSSL (handling of
   SSL_R_UNEXPECTED_EOF_WHILE_READING)

 - ns_cache: Base cache size calculation on the full size of a
   cache entry.

   In previous versions, the cache size calculation was based only on
   the value size, leaving the size of the key and the size of the
   overhead (size of cache entry, about 126 bytes on a 64-bit machine)
   aside. This is misleading, when the cache value
   size is 0 bytes (just using the cache key as a flag), leaving admins
   wondering about the memory consumption.

 - Report to log file, when ns_ictl traces are not executed. Previously,
   these were silently ignored (e.g. in some error cases).

 - Fixed a bug with PUT methods, when query-parameters were passed in
   addition to the put content.  Previously, these parameters were only
   available via [ns_queryget ...] when the content file was not
   spooled.

 - Fixed bug for custom error pages for HTTP methods other than GET
   (Custom error handles are defined as before via redirect sections):
    * Always use GET in the redirection not the original HTTP method.
      When e.g. "PUT /somepage" is requested, where no PUT handler
      but a custom error page /405.tcl, the previous code tried a
      PUT /405.tcl, leading the same error. Now, the error
      page us delivered like with a GET request.
    * Provided a hint as a warning, where NaviServer searches
      for non-existing pages.
    * Extended regression test: cover HEAD requests for existing
      and non-existing pages, and various forms of redirects.

 - Fixed issue with tDOM as noted by Maksym Zinchenko on the
   naviserver developer list:

   A recent change of tDOM 0.9.2 introduced a namespace local command
   "namespace" which was picked up by the blueprint generator
   incorrectly instead of the global ::namespace command.  As a fix, all
   "namespace" invocations in the blueprint generator were replaced by
   "::namespace" to avoid considering invocation context for every
   occurrence.

 - Fixed potential abortion of regression test runs under macOS:

   Under macOS, tests runs were sometimes abruptly ended with a
   broken pipe signal. The call "NsBlockSignal(NS_SIGPIPE);" does
   not avoid these signals. So, we ignore bluntly all such
   signals by using "NsBlockSignal(NS_SIGPIPE);"

 - Fixed charset handling for spooled requests.

 - Fixed several cases of invalid chunked data (potential buffer
   overflows).

 - Don't swallow errors in braced config sections in the configuration file.

 - Fixed a potential crash, when certain configuration section were missing,
   but code tried to obtain configuration values from such sections.

 - Blueprint generation:
    * Fixed bug with interp aliases defined without fully qualified
      namespace path
    * Improve robustness when "rename" is used (when source exists and
      target does not exist)

 - Support calling "ns_conn status" (with the argument setting the HTTP
   return status) in traces (without open connection).

 - Make code more robust in case Tcl and NaviServer were compiled
   with different memory allocators. The mix if memory allocators
   could crash NaviServer.

 - Race Conditions:
    * Fixed several race conditions in "ns_http"
    * Fixed race conditions in "ns_connchan list" and "ns_connchan create"

 - Use time_t for secs in Ns_Time, since long is just 32-bit on 64-bit
   windows, but time_t is 64 bits.

 - "ns_writefp": fixed to act as advertised (read to end of file when no
   length is provided)

 - "ns_sendmail": Convert leading "." in message bodies to ".." as
    required by RFC 5321 section 4.5.2

 - "ns_cache" transactions: in certain situations, where during
    concurrent entry creates, and one of the create attempts failed and
    the other succeeded, and the one of the cache transitions is rolled
    back, updates could lead to an error.

 - "ns_connchan": Fixed registry of connchans from all servers to the
    default server (not the best scalable solution, but useful as long
    we have only one "socks" thread (for more details see:
    https://sourceforge.net/p/naviserver/mailman/message/37179476/)

 - Fixed a 20-year-old time bomb in HTTP time parsing. Server was rejecting
   to parse HTTP time strings for 2021.


Performance improvements:
-------------------------

  - nsv_lappend:

    The old implementation showed a linear slowdown for nsv_lappend
    operations depending on the number of elements in the list. The
    new implementation avoids frequent string to list and vice versa
    operations by using Tcl_DStrings. It is essentially independent on
    the number of elements in the nsv.  For a list with 10K elements,
    the performance improvement is about a factor of 400.

    Test:
       nsv_set d 1 1
       time {nsv_lappend d 1 1} 10000

    OLD:
       403.7255 microseconds per iteration

    NEW:
       0.860547 microseconds per iteration

   This change makes it possible to use the OpenACS developer support
   on busy sites (before, this led to a quick standstill).

  - nsv_append:

    The performance gain is much less than with nsv_lappend (see
    previous commit), but still noticeable (about 35% faster, 10K
    ns_append operations went from 0.94 microseconds to 0.62

  - Locking:
    * Reduced mutex-locked regions in driver.

    * Use ptrhreads interface for Ns_RWLock* when available

      So far, Ns_RWLock* used an implementation based on mutexes and
      cond vars. This implementation has the advantage of being
      portable. However, since on all *nix platforms, NaviServer uses
      the pthread library, using the POSIX rwlock implementation poses
      no additional dependency.

      Performance comparison fur using mutex/old rwlocks/pthread rwlocks
      on ns_urlspace;

            macOS (8 cores) rwlock (POSIX)  0.3105    2,27 %
                            rwlock (ns)     11.5263  84,23 %
                            mutex (ns)      13.6839 100,00 %

            Linux (6 cores) rwlock (POSIX)  0.6081   43,38 %
                            rwlock (ns)     3.6259  258,66 %
                            mutex (ns)      1.4018  100,00 %

      This data shows that the POSIX rwlocks implementation
      (pthread_rwlock_rdlock etc.)  is always better than the classical
      NaviServer rwlock implementation, and that significant
      improvements can be achieved by using rwlocks. A more detailed
      performance comparison was provided on the developer mailing list.

      This change introduces:
      a) Ns_RWLock* based on pthreads when available
      b) switch to recommended configure setup for pthreads (AX_PTHREAD)
      c) New API call: Ns_RWLockSetName2() modeled after Ns_MutexSetName2()
      d) New API call: Ns_RWLockList() modeld after Ns_MutexList()
         (removed dependency of rwlocks to mutex statistics)

   * Support rwlocks for nsvs:

     Per default, rwlocks are used for all nsv* commands.  The default
     behavior can be altered by setting the configuration variable
     "nsvrwlocks" to false in the section ns/server/${server}/tcl of
     the configuration file.

     This change can lead to improved scalability especially on
     multi-core machines since in read cases, the variables can be
     accessd unblocked for parallel executions. In most applications nsv
     are typically more often read than written rwlocks offer better
     scalability for large sites.

     The following table compares the busy locks with mutex operations vs
     the number of busy locks with rwlocks for openacs.org:

       With mutex (24h)
                                    locks   busy
       nsv:3:openacs.org    27      4.71M   1.3K
       nsv:6:openacs.org    24      4.88M   1.03K
       nsv:2:openacs.org    28      3.37M   784
       nsv:7:openacs.org    23      9.11M   755
       nsv:5:openacs.org    25      2.88M   460

       With rwlocks (24h)
       nsv:7:openacs.org    1       7.22M   0
       nsv:6:openacs.org    2       3.92M   143
       nsv:3:openacs.org    5       3.31M   1
       nsv:2:openacs.org    6       2.23M   16
       nsv:5:openacs.org    3       2.16M   0

     On more busy sites, the improved scalability is much higher.

   * rwlocks are better in cases, where the number of readers is
     significantly higher than the number of writers.  So, it has to
     be carefully considered in which cases rwlocks should be
     preferred.  The new version uses rwlocks for nsv, ns_connchan,
     filters and tcl.cache (rwlocks for nsv and filters can be
     deactivated via configuration file). Earlier version used
     rwlocks already for adp tags, epoch handling and permissions.

 - Avoid multiple library initializations for OpenSSL 1.1.0 or newer.


Documentation improvements:
---------------------------

 - Update references to Tcl website (replace http://tcl.tk by
   https://core.tcl-lang.org)

 - Added hints about required OpenSSL version to man pages

 - Made manual pages more consistent
 - Consistent indentation of program examples in documentation
 - Made source code documentation more consistent

 - Improved source code documentation (provide more details, remove
   obsolete comments)

 - Removed deprecated man pages
 - Removed obsolete sections in manual pages
 - Follow the recommended spelling convention of the Linux documentation
   project
 - Improved spelling, typesetting, and cross references
 - Reduced technical jargon
 - Made code listings in documentation more consistent (e.g. indenting)
 - Added missing commands in command list (overview page)
 - Updated listing of deprecated commands and suggested alternatives
 - Replaced several "slave process" by "child process"

 - 161 manual pages were updated since the last release


Configuration Changes:
----------------------

 - New configuration options:

    * Section "ns/parameters"

      . "reverseproxymode": Activate reverse proxy mode.  The former
         configuration parameter of "nslog" named "checkforproxy" is
         obsolete now.
      . "joblogminduration": report jobs taking longer in systemlog
      . "schedlogminduration": report scheduled jobs taking longer in systemlog

    * Section "ns/server/${server}"

      . "rejectoverrun": when true send 503 when queue overruns;
         default "false"
      . "retryafter": time for Retry-After in 503 cases

    * Section "ns/server/${server}"
      . "filterrwlocks": use RWlocks for filters (default: true)

    * Section "ns/server/${server}/tcl"
      . "nsvrwlocks": use RWlocks for nsv (default: true)

    * Section "ns/server/$server/httpclient"
      . "logging": (default: off)
      . "logfile": name of http client logfile
      . "logrollfmt": format appended to log filename
      . "logmaxbackup": max number of backup log files (default: 10)
      . "logroll": perform automatic rolling (default: true)
      . "logrollonsignal": (default: false)
      . "logrollhour": specify at which hour to roll (default: 0)

 - Sample configurations:

    * Added values with time units where appropriate
    * Added new values mentioned above with short comments

    * For multi-server configuration files: use always the first (and
      not the last) server as default server.

    * openacs-config.tcl:
    * sample-config.tcl:

       . fixed config parameter: use "dnscachetimeout" instead of "keepwaittimeout"
         (name was changed in NaviServer ages ago, but change was not
         reflected in config files

   * nsd-config.tcl:

   * win32/test/nsd.tcl
     modernized test config file

   * nsproxy: Changed term "maxslaves" to "maxworkers" (the old term
     is deprecated)


Code Changes:
-------------

 - Fixed potential access to an out-of-scope stack variable.
 - Added more declarations for PURE and CONST functions
 - Replaced usage of reserved identifier [cert-dcl37-c,cert-dcl51-cpp]
 - Replaced sscanf() by strtol*() to increase code-safety
 - Improved structure packing

 - Marked "ns_adp_mime" explicitly as deprecated, and provide deprecated
   messages for it.  The command was deprecated more than 10 years ago,
   ns_adp_mimetype should be used

 - Added mime types for "heif" and "heic" which have become a preferred
   image type for iOS and macOS.

 - Regressions testing:

   * Reduced usages of old-style nstest::http-0.9 (socket and not
     ns_http-based tests)

   * Make test more robust concerning CRLF results (Windows)

   * Extended tests:
     367 tests were added since the last release
     (changes in 38 test files)

 - Improved logging:
    * Added metering for long wait times of Ns_CsEnter locks
      (e.g. Ns_MasterLock)
    * Added concurrency level to log message of interp updates
    * Added warnings, when an NsTclRequestProc or an ADP request runs
      into a timeout.

    * Reduced time sensitivity on time when rolling log files_ Rolling
      log files happens often at midnight, using often a day
      precision. When e.g. a scheduled procedure the time when this
      function is called might be slightly after the scheduled time,
      which might lead to a day jump. The problem aggravates, when
      multiple log files are rotated.  The new code identifies day wraps
      and uses in such cases the earlier day.

 - Improved portability:
   * Improved compatibility with the forthcoming OpenSSL 3.0
   * Improved compatibility with various versions of LibreSSL
   * Improved Windows (MSVC) compatibility
     . Simplified Makefile.win32 for nmake
     . Fixed thread exit result handling for 64-bit Windows
     . Fixed thread handle access
     . Fixed default temp directory for windows
     . Turned on OpenSSL by default
     . Minimal support for running regression tests under windows
     . Fixed windows size incompatibility for range requests (64-bit
       Windows uses a 32-bit sized offset type off_t)
     . Fixed ns_sockselect for 64-bit windows installations
     . Fixes for cross-compiling for Windows 64-bit (using gcc/mingw)
   * Use consequently NS_EAGAIN (can be used in *nix and Windows)
   * Fixed potential problem with GNUC_PURE for older version of gcc
   * Removed dependency of tests from an explicit "/tmp" directory
   * Fixed regression test warnings with older versions of curl for IPv6 addresses
   * Fixed m4 configuration for "crypt_r" (broken since many years)
   * Compiled with macOS 10.14.6, Ubuntu 20.04, Fedora Core 32, OpenBSD
     6.8 (LibreSSL 3.1.1), FreeBSD 12.2

 - More OpenSSL changes:

   * Reactivate CRYPTO_set_mem_functions() for OpenSSL 1.1.0 or newer
     (interface om OpenSSL has changed)

   * Switched to SSL_CTX_set_dh_auto() from low-level functions: In
     newer versions of OpenSSL, all low-level DH* functions were
     deprecated.


 - Build-system
   * Compute version tag from git similarly like to the mercurial version.

 - improved support for MS windows
   * Windows math.h does not include round(), add simple implementation.

 - Added cross-platform function ns_localtime_r (localtime with
   user-provided storage): The previously defined function
   ns_localtime() uses a single per-thread local storage, so, it was not
   possible to have in one thread two time buffers with different
   values.



- Improved error code handling on driver receive operations

   Previously, higher level of API calls were not able to access
   reliably the error information detected on the lower-level (async
   I/O-based or OpenSSL based) driver operations. This made it
   impossible to provide good error messages e.g. in "ns_connchan" and
   we could not provide error processing based on Tcl error
   codes. Furthermore, the new interface works for POSIX errnos and
   OpenSSL errors and improves the situation (currently just for driver
   read operations).

   * Ns_Sock* based setting of Tcl error codes:

       NsSockSetRecvErrorCode(const Sock *sockPtr, Tcl_Interp *interp)

     Set the Tcl error code in the interpreter based on the
     information provided by Sock* (actually by recvErrno); the
     function works for OpenSSL and plain POSIX style error codes.

   * Setting Tcl error codes for POSIX errno:

        Ns_PosixSetErrorCode(Tcl_Interp *interp, int errorNum)

     Set the Tcl error code in the interpreter based on the POSIX
     errorNum and return the error message.

   * Setting Tcl error codes for OpenSSL error values

       Ns_SSLSetErrorCode(Tcl_Interp *interp, unsigned long sslERRcode)

     Set the Tcl error code in the interpreter based on the OpenSSL
     error value and return the error message.

   * Return the last error from a socket.

        Ns_SockErrorCode(Tcl_Interp *interp, NS_SOCKET sock)

     The function Ns_SockErrorCode() returns the last error from a
     socket. When the provided interp is not NULL it sets the Tcl error
     code based on the error code.


Modules:
--------
 18 files changed, 1858 insertions(+), 1195 deletions(-)

nsdb:
  * Added support for time units for nsdb LogMinDuration

nsdbpg:
  * Force bindvars to start with alnum or underscore (otherwise,
    surprises with e.g. lines ending with a colon might arise).
  * Align spelling with LDP recommendations.
  * Avoid shadowing of symbol "bind".

nssmtpd:

  * Escape all leading dots according to RFC 5321 section 4.5.2 in mail bodies
  * Fixed check, if relay host announced STARTTLS
  * Provide compatibility for versions before 4.99.19, when NS_FALL_THROUGH was not defined yet
  * Subsecond time resolution (Handled interface changes in post 4.99.19)
  * Support for 'ciphersuites' and 'protocols' parameters of 'Ns_TLS_CtxServerCreate'
  * I/O overhaul
   - Replaced select() call by poll() to ensure scalability
   - Pushed handling of EAGAIN etc. to the lowest level
   - Removed one layer of partial write handling
   - Replaced huge send buffer attempts, since these seem to be rejected sometimes
   - Improved robustness (never go into an infinite retry loop)
   - Handle potential "resource is not available" while sending SMTP data
  * Improved cleanness of compilation
  * Improved documentation
  * Align spelling with LDP
  * Code cleanup (C and Tcl code)
  * Extended regression test

nsdns:
  * Code Cleanup
    - Added NS_EXPORT to Ns_ModuleInit
    - Improved cleanness of compilation

nsudp:
   * Minor code cleanup (type cleanness, documentation)

nsphp:
   * Adjust to changed parameter types in PHP 7
   * Improved cleanness of compilation
   * Improved documentation
   * Brought test environment in sync with naviserver

nsstats:
   * Improved XSS protection for potentially user supplied strings
   * Improved statistics:
     - Added calculated maximum number of reqs/pool
     - Added "maxconnections" to the per-pool statistics,
       since it determines the queue length
     - Improved nsproxy output in "process" page (include seconds,
       don't truncate everything to 0 digits after the dot)
     - Added write-percentage for RWLock in lock statistics
     - Add statistics for dropped requests (queue overruns)
     - Added nsv usage statistics
   * Added web-interface for toggling between raw and human centric values
   * Aligned with fractional seconds interface in NaviServer 4.99.20
   * Improve help messages

nsoracle:

   * Changed the include order to avoid bad interactions between oci.h and zlib.
     with the previous include order, we run with recent oracle versions (19.5) into
        /usr/include/zlib.h:1677:4: error: unknown type name "off64_t"
     on 64-bit Linux systems (centos 7)

  * Added ORA_CFLAGS to allow developers to pass arbitrary include and library flags.
    Background: for some (newer?) version of the oracle client library,
    ORACLE_HOME (see README) seems to be gone.

  * Changes to build nsoracle on Windows with new Makefile.win32 file.
  * Improved cleanness of compilation

websocket:
  * Major rewrite, using C-level implementing in ns_connchan

    This version make uses of the new C-level support for WebSockets.
    The new version is several orders of magnitudes faster than the
    previous version, it is more robust (C-level handling of
    partial read and write operations) and it is more complete
    than previous versions (handling segmented messages).

  * Added deprecated function ::ws::build_msg for providing
    better backward compatibility
  * Provide name for mutex lock to ease tracing of long locks
  * Added client-side SNI (requires NaviServer 4.99.20)
  * Added simple WebSocket client interface

revproxy:
  * Improved exception handling (use try interface)
  * Preserve existing X-Forwarded-For IPs in cases where nsproxy is
    itself behind a proxy or load balancer
  * Switch to "ns_connchan write -buffered" to simplify leftover
    management for partial writes (requires NaviServer 4.99.20)
  * Fixed bug fix for potential stale handles
  * Code cleanup
    - Fine-tuning logging messages
    - Breaking overlong lines, reduce verbosity

letsencrypt:
  * Minor changes in documentation

nsldap:
  * Fixed result setting of "connected" subcommand
  * Updated modules interface to usual conventions
  * Added config parameter "schema" to specify other schemata
  * Improved documentation in README file
  * Reduced number of deprecated calls

nsshell:
  * Added HTML-escaping on results of Tcl commands before these are
    displayed in the shell.


**********************************************************************
# NaviServer 4.99.19, released 2020-01-06
**********************************************************************

 247 files changed, 19527 insertions(+), 8275 deletions(-)

New Features:
-------------

 - Bandwidth management: limit download rate to a maximum (specified
   in kilobytes per second)

   On servers with bad internet connections, it is possible that a few
   eager downloaders can use up all available bandwidth.  NaviServer
   allows now admins and developers to specify the maximum outgoing
   bandwidth per connection or the total rate per connection pool. The
   rate limit can be specified per connection (highest weight) or per
   connection thread pool (second highest weight) or per network
   driver. The rate limitation is only active, when writer threads are
   used. Per default, the rate limitation is turned off (value 0).

   By using this option together with the context filters, one can now
   define e.g. a pool for bots and limit the bandwidth for all bots.

   The query the per-connection limit, ns_conn has a new option:
      ns_conn ratelimit ?limit?
   Introspecton "ns_writer list" returns the current
   transfer rates per writer job.

   Configuration option for connection pools:
      ns_param connectionratelimit ...
      ns_param poolratelimit ...
   Configuration option for network drivers:
      ns_param writerratelimit ...

   Commands for changing the rate limits dynamically:
       ns_server ?-server s? ?-pool p? connectionratelimit ?value?
       ns_server ?-server s? ?-pool p? poolratelimit ?value?


 - Context filter for urlspace:

   NaviServer's urlspace trie data structure used for various purposes
   such as registering methods/URL pairs for procs or for mapping of
   requests to connection thread pools. The classical trie mapping for
   e.g. "GET /foo/bar/*.html" is based on method + path + string match
   pattern, where the last part "*.html" is used as a "filter".

   The new version of NaviServer allows in addition to the string
   based glob pattern so-called "context filter", which includes the
   IP-address or header fields in the matching process. The context
   filters are applied after the classical urlspace processing, such
   that the behavior is fully backwards compatible. The context
   filters are kept in a stable order (IP before header-based filters,
   specific before less specific) such that the behavior is not order
   dependent.

   The new feature can be used map e.g. bots or certain IP ranges to
   the specified connection pools. When connection pools named "bots"
   and "local" are defined, one can use the following mapping commands
   to map incoming requests to the specified pools. Examples for
   adding urlspace mappings at runtime:

         ns_server -pool bots map "GET /* {user-agent *bot*}"
         ns_server -pool bots map "GET /* {user-agent *crawl*}"
         ns_server -pool bots map "GET /* {user-agent *baidu*}"
         ns_server -pool bots map "GET /* {X-NS-ip 2a03:2880::/29}"

         ns_server -pool local map "GET /* {X-NS-ip 127.0.0.1}"
         ns_server -pool local map "GET /* {X-NS-ip 137.208.1.0/16}"

   Note that arbitrary header fields can be used for the mapping,
   containing potentially some glob style match characters. The
   special header field "X-NS-ip" denotes IP based filters, which can
   be provided fully qualified or in CIDR notation (denoting
   significant bits) for IPv4 and IPv6.


 - Allow a single driver to listen on multiple IP addresses:

   This feature greatly simplifies setups, where a single server is
   listening on multiple IP addresses (e.g. IPv4 and
   IPv6). Previously, it was necessary to define separate drivers for
   these, which need different names but which are often
   configured identically.  Furthermore, when the address is omitted,
   the server performs a lookup from the hostname to determine the IP
   address. Previously, it used the first one, now it can work with
   all returned addresses.

   To use this feature, simply specify the configure values of
   "address" as a Tcl list containing multiple IP addresses. The
   change is fully backwards compatible, old configuration files will
   continue to work.


 - Added support for sending of multiple file chunks in a
   single connection:

      ns_writer submitfiles /list of filespecs/

   Every "filespec" is a dict which must contain a "filename" element
   and can contain additionally an "-offset" and/or a "-size" element.

      ns_writer submitfiles {{filename /tmp/f1} {filename /tmp/f2 -offset 10}}

   This function is e.g. useful for video streaming applications,
   where multiple video file chunks should be transferred (sometimes)
   concatenated in a single chunk. Therefore, this function avoids the
   necessity to concatenate these files in advance (causing increased
   latency and disk usage).


 - Added per-server "extraheaders". These extra headers fields are
   merged with the following precedence (the earlier ones have more
   weight)
     1) application specific headers
     2) per-server extra headers
     3) per-driver extra headers

   This change makes it possible to provide in the config files
   defaults, which can be overwritten by certain pages in the
   applications. Furthermore, one can e.g. common header fields to all
   requests of a virtual server (e.g.  Strict-Transport-Security, ...)


 - Logging improvements:

   * Support separate access logs for requests sent via
     different drivers.

     The nslog module accepts now an additional parameter named
     "driver".  This option can be used to produce different access
     logs for requests submitted via different drivers to sort out
     e.g. local server talk.  Per default, every request is
     logged. When a value is provided for "driver", only
     requests are logged in this log file when these come from a
     driver matching the provided glob pattern.

   * log-file sanitizer:
     When data entered into a log file contains special characters
     (e.g.  end line characters), these could alter the appearance of
     content within the log file. Single entries may appear as
     multiple entries.  Attackers may leverage log forging to insert
     fake entries to that obfuscate malicious acts, or these can
     confuse log-file analyzers to avoid analysis.

     The new global parameter "sanitizelogfiles" can control this
     behavior (values 0: none, 1: full, 2: human-friendly; default:
     2);

   * Additional debugging flag "Debug(access)": When activated, entries
     of the access log are mirrored in the system log
     (error.log). This option eases tracking the end of requests in
     the system log.

   * Additional debugging flag "Debug(writer)" for debugging of writer.

   * Provided access to request AND reply header fields via
     "extendedheaders" specification (in "ns_accesslog" and "nslog"
     configuration section):

     It is now optionally possible to specify the header fields in the
     provided "extendedheaders" list with a prefix "request:" or
     "response:" to denote request and reply header fields. In case,
     no tag is provided, field names are interpreted as request header
     fields (like before). The change is fully backwards compatible,


  - ns_set:

    * Added sucommand "ns_set imerge", a is the case insignificant
      version of "ns_set merge". This option is useful especially for
      working with header fields.

    * Added subcommand "ns_set iupdate": this command is the case
      insensitive counterpart of "ns_set update".

    * Fixed "nsv_set a b" when neither a key nor the array exists.

 - ns_http:
   * Revamp of ns_http and related supportive code.
   * Added chunked-encoding parser
   * Tcl channel support for body (PUT, POST) and for result.
     This makes it possible to use e.g. reflected Tcl channels
     in "ns_http".
     New Options for "ns_http run"
       - ?-body_size size?
       - ?-body_chan chan?
       - ?-outputfile fn?
       - ?-outputchan chan?
   * "ns_http run" is now the preferred interface
     (rather than "queue" + "wait")
   * Deprecated output variables of "ns_http wait" (since everything
     is included in the resulting dict)


 - New commands:

   * ns_asynclogfile:
     Facility for thread-safe writing async
     log files of various kinds using the AsyncWriterThread.
     Usage example:
        # ... at startup
        set fd [ns_asynclogfile open /tmp/test.log]
        # ... during run
        ns_asynclogfile write $fd hello\n
        # ... at shutdown
        ns_asynclogfile close $fd

   * ns_parsefieldvalue:

     This function parses the provided field value (from an HTTP
     request or reply header field) into its parts and returns these
     in the form of a list of Tcl dicts or a single Tcl dict depending
     on parameters. The syntax of the contents of these header fields
     is specified in RFC 7230 section 3.2.6.

 - New features for existing commands/subcommands

    * Binary reform: Some NaviServer commands accepted previously
      implicitly binary or non-binary input, some commands used
      the flag "-binary" to denote the differences (e.g. ns_return).
      For a more uniform and expectable behavior binary input the
      explicit option "-binary" flag to the following commands:

        ns_base64decode
        ns_base64encode
        ns_base64urldecode
        ns_base64urlencode
        ns_md5
        ns_sha1
        ns_uudecode
        ns_uuencode
        ns_crypto::aead::decrypt string (for "-key", "-aad", "-iv", "input")
        ns_crypto::aead::encrypt string (for "-key", "-aad", "-iv", "input")
        ns_crypto::eckey import ("-string")
        ns_crypto::eckey sharedsecret ("pubkey")
        ns_crypto::hmac add (for "message")
        ns_crypto::hmac new (for "key")
        ns_crypto::hmac string (for "key", "message")
        ns_crypto::md add (for "message")
        ns_crypto::md hkdf (for "-salt" "-secret" "-info")
        ns_crypto::md string (for "message")
        ns_crypto::md vapidsign (for "message")
        ns_crypto::scrypt (for "-salt" "-secret")

    Note that this option is not fully backward compatible. Early
    versions of "ns_sha1" were expecting always non-binary input, some
    new version assumed binary input. The new version is now more
    compatible with AOLserver and older NaviServer versions.

    * "ns_server threads" reports now how often a thread of this pool
      was started.  This statistic can help to identify
      installations, where threads are started and stopped in a too
      eager fashion.
    * "ns_server.... stats": added "sendbodysize" and "replybodysize"
      to the dict of the per-pool statistics.
    * "ns_server ... connectionratelimit ?value?": Query or set
       the default per-connection rate limit.
    * "ns_server ... poolratelimit ?value?": Query or set
       the pool connection rate limit.
    * "ns_writer list" returns now the current transferrates per
      writer job.

    * "ns_writer submitfile -offset X -size Y" and "ns_writer size X"
      accept now memory units, the option ?-driver driver? was added
      to the "ns_writer" subcommands "size", and "streaming"
      (defaulting to the current driver).

      One can now write
           ns_writer size 150KB
       instead of
           ns_writer size nssock [expr 150*1024]

Bug Fixes:
----------

  - Blueprint serializer: moved serialized objects in the blueprint
    after the namespace imports and ensemble recreators since
    constructors can call functions depending on it.

  - Include *xml* and *json* in non-binary MIME types. Note that
    there is no exact definition, what MIME types are exactly.

  - nslog:
    * Abort in error situation with an error message instead of crashing
    * Added server name in log entries to make it easier to distinguish
      messages per-server during boot up

  - Range requests:
    * Fixed potential problem with too many non-contiguous byte ranges
    * Don't silently ignore invalid syntax of range requests

  - Improved handling of already closed connections (data delivery was
    already delegated to writer threads, but driver still wants to
    return data directly; this could happen in error situations)

  - connchan:
    * Fixed potential invalid reads in (error) cases, where
      LogConnchanDebug is enabled and the callback is deleted during a
      Tcl_Eval().
    * Fixed potential problem, where call to Tcl_Eval() might clean
      structures used in the callback handler

  - Made sure, memory allocated by Tcl is returned by Tcl (important,
    when NaviServer is compiled with -DSYSTEM_MALLOC)

  - Fixed Tcl argument parsing of "ns_roll", "ns_fmttime",
    "nsv_bucket" and "ns_critsec eval".

  - Fixed bug in "nsv_set -default" overwriting pre-existing values

  - Fixed potential crashes in (desperate) error situations, where the
    connection was already closed.

  - Fixed leaking temporary file, when writerstraming is activated and
    streaming HTML output is used. This bug could appear, when
    "writerstreaming" is turned on in the config file (default off).
    See also: https://sourceforge.net/p/naviserver/mailman/naviserver-
        devel/thread/dd508519-1262-bd91-288a-fa30a7634224%40digital-
        concepts.com/#msg36794472

  - Made table used for enumeration values for Ns_ObjvIndex static.
    Background: This is a fix for a tricky Tcl_Obj sharing bug
    triggered by the usage of C-level IndexObjs based on volatile
    tables. Consider the following example:

       proc foo {x} {
          return [bar -value x ...]
       }

    The Tcl_Obj "x" is shared as name of argument and as a value of
    the non-positional parameter "-value". When bar
    (e.g. C-implemented) uses Tcl_GetIndexFromObj*() to lookup "x" in
    a table of options, which is volatile, the involved Tcl_Obj will
    be converted to an indexObj.

    On a call with wrong number of arguments( e.g."foo 1 2 3"), Tcl
    will try to give a nice error message, saying that "foo x" can be
    called only with one argument. When printing argument "x", it sees
    that "x" is an indexObj, and for these kinds of objects, "x" might
    be an abbreviated version of a full name. Since the table behind
    the indexObj is in the case above volatile, a crash might happen.

  - Added API call Ns_SockInErrorState() since SSL_shutdown() must not
    be called if a previous fatal error has occurred on a connection
    i.e. if SSL_get_error() has returned SSL_ERROR_SYSCALL or
    SSL_ERROR_SSL.

  - Provided local buffers for OpenSSL ERR_error_string handling to
    avoid potential race conditions (OpenSSL keeps otherwise error
    messages in static memory).

  - Crypto support:
    * New feature: scrypt Password-Based Key Derivation Function (RFC 7914)

      The scrypt function is a modern replacement for crypt and bcrypt
      and derives secret keys from a secret string. It is based on
      memory-hard functions, which offer added protection against
      attacks using custom hardware and GPU arrays.

      The function requires the compilation of NaviServer against
      OpenSSL 3.0 or newer (not yet released)

      Example from RFC 7914:
        % ::ns_crypto::scrypt -secret "password" -salt NaCl -n 1024 -r 8 -p 16
        fdbabe1c9d3472007856e7190d01e9fe7c6ad7cbc8237830e77376634b373162
        2eaf30d92e22a3886ff109279d9830dac727afb94a83ee6d8360cbdfa2cc0640

     * "ns_md" and "ns_hmac": added flag "-encoding"

     * Added options "-passphrase" to all "ns_crypto" commands
       accepting a PEM file. In principle, every PEM file can be
       protected by a pass phrase.

     * Signing and verifying signatures: "::ns_crypto::md string" can
       be used for signing and verifying of cryptgraphic signatures:

        % set sig [::ns_crypto::md string \
                     -digest sha1 \
                     -encoding binary \
                     -sign /usr/local/src/naviserver/myprivate.pem \
                     "abcdefghijklmnopqrstuxvwxyz\n"]

        % set vfy [::ns_crypto::md string \
                     -digest sha1 \
                     -verify /usr/local/src/naviserver/myprivate.pem \
                     -signature $sig \
                     "abcdefghijklmnopqrstuxvwxyz\n"]


Documentation improvements:
---------------------------

 - Improved cross references between man pages
 - Added documentation to undocumented flags
 - Added more example
 - Improved spelling

 - The following 48 man pages were updated since the last release:

        admin-db.man, admin-install.man, admin-maintenance.man,
        admin-tuning.man, commandlist.man, ns_adp.man, ns_adp_ctl.man,
        ns_adp_info.man, ns_adp_parse.man, ns_asynclogfile.man,
        ns_base64.man, ns_conn.man, ns_connchan.man, ns_crypt.man,
        ns_crypto.man, ns_driver.man, ns_filestat.man, ns_hmac.man,
        ns_hotp.man, ns_http.man, ns_job.man, ns_locationproc.man,
        ns_log.man, ns_md.man, ns_md5.man, ns_parsefieldvalue.man,
        ns_parseheader.man, ns_parseurl.man, ns_rand.man,
        ns_register.man, ns_return.man, ns_server.man, ns_set.man,
        ns_sha1.man, ns_sls.man, ns_sockcallback.man,
        ns_sockselect.man, ns_tmpnam.man, ns_totp.man,
        ns_urlspace.man, ns_uudecode.man, ns_uuencode.man,
        ns_writer.man, nsv.man, returnstatus-cmds.man,
        tcl-lib-file.man, tcl-libraries.man, tcl-overview.man


Configuration Changes:
----------------------

 - Output warning to system log, when NaviServer was compiled without
   zlib support, but the config file request compression.  Before, the
   compress enable request was silently ignored, giving no hint, why
   compression attempts of a developer were ignored.

 - Sample configurations:

    * Documented usage of connection pools in sample config files.

    * Added sample entries for new features (e.g. rate limits, log
      file sanitizer)

    * openacs-config.tcl:

       . Changed driver installation to "global" in sample configuration
         file. This change makes it easier for site admins to add
         further servers (e.g. for virtual hosting).

       . Simplified sample config file by using multiple IP addresses
         per driver

   * nsd-config.tcl:

       . Changed driver installation to "global" in sample configuration
         file. This change makes it easier for site admins to add


Code Changes:
-------------

 - Improved scalability: provided different mutex locks variables per
   urlspace IDs.

 - Improved range checking for Ns_ObjvInt, Ns_ObjvLong, Ns_ObjvWideInt
   and MemUnits:

   * built-in range checkingsupport for objv parser: This eases
     specification of the C API, makes accepted ranges clear and
     provides consistent error messages. These change fixes several
     potential crashes, when e.g.  passed-in values are used as
     array-indices (crash on negative numbers) or where the values
     were casted to unsigned types (very high unsigned values,
     potential memory alloc problems).

    * Fixed all cases, where Tcl_GetIntFromObj(), Tcl_GetLongFromObj,
      and Tcl_GetWideintFromObj was used without a range check.

 - Argument parser: skip processing of optional arguments when the
   number of provided arguments is equal to the number of required
   parameters.

   Background: This change allows a fully backward compatible version
   of e.g. "ns_md5 $foo", no matter what the value of "$foo" is,
   although the new version of "ns_md5" has now a "-binary" option.


 - Refactored low-level socket I/O:
   * All driver operations are now strictly nonblocking
   * Use same infrastructure for all network I/O operations
     (driver, connchan, ns_http, ...)
   * Rewritten socketfile/sendfile handling (including *BSD support)
   * Improved handling of closed and detached channels, e.g.delegated
     to writers (new macros NS_CONN_REQUIRE_CONNECTED,
     NS_CONN_REQUIRE_OPEN, NS_CONN_REQUIRE_CONFIGURED,
     NS_CONN_REQUIRE_ALL)
   * Improved protection for SIGPIPE signals.

 - New API infrastructure: Ns_DList

   The Ns_DList is similar to Tcl_DString, but operates on pointers
   instead of characters. Like Tcl_DString, Ns_DList pre-allocates
   some data and extends it when necessary. Ns_DList structures are
   especially useful alternative to linked lists, when usually data
   is added to the end. Since the data is kept as a dense
   (potentially growing) array, the memory locality is much better
   than with linked lists, resulting in better CPU cache hit rates.

 - Distinguish between Ns_NormalizePath() and Ns_NormalizeUrl(),
   where the first is for the filesystem and the latter for URLs.
   Previously, both cases were handled identically.

  - Function pointer handling:
    * Created a Tcl hash type for function pointers, since ANSI/ISO C
      forbids casting/comparison of data and function pointers. The
      new type is used whenever a hash lookup is performed for a
      function pointer.
    * Fixed all other occurrences of such comparisons.

 - Regressions testing:
   * Removed false positive
   * Switch to testing via ns_http in regression tests
     (this makes it as well possible for testing https connections)
   * Extended tests:
     + Added regression tests for "ns_rand"
     + Added nsssl tests
     + Added automatic certificate generation for test-server

    * The following 35 tests were added or extended since the last release

        adp.test, encoding.test, http.test, http_byteranges.test,
        http_chunked.test, http_keep.test, https.test, misc.test,
        ns_adp_compress.test, ns_base64.test, ns_cache.test,
        ns_conn.test, ns_conn_host.test, ns_crypto.test,
        ns_driver.test, ns_hashpath.test, ns_hostbyaddr.test,
        ns_info.test, ns_limits.test, ns_md5.test, ns_nsv.test,
        ns_pagepath.test, ns_parsefieldvalue.test, ns_proxy.test,
        ns_reflow_text.test, ns_schedule.test, ns_server.test,
        ns_serverpath.test, ns_set.test, ns_sha1.test,
        ns_urlencode.test, ns_urlspace.test, ns_uuencode.test,
        ns_writer.test, tclconnio.test, tclresp.test

 - Improved portability:
   * improved compatibility with LibreSSL (2.7 and 2.9)
   * Windows changes (Many thanks to Andrew Piskorski):
     + Fixed Ns_LogRoll() to work on Windows.
     + WSASend receives as 5th argument flags, but not a pointer to flags.
     + Improved makefiles
     + Updated _MSC_VER version numbers to include Visual Studio 2019
     + Added macro NS_INLINE to achieve higher portability with (older?)
       Microsoft compilers.

 - Added warnings about potential misconfiguration of NaviServer "tcllib"
   setting (Tcl written NaviServer modules)

 - Marked compatibility wrappers Ns_SetThreadServer() and
   Ns_SetThreadServer() explicitly as deprecated. Use
   Ns_ThreadSetName() and Ns_ThreadGetName() instead.

 - Build-system
   * Added -DSYSTEM_MALLOC to default compile flags.
   * Added nsssl to the default test target.
   * Require RSA keys of size 2048: newer versions of OpenSSL refuse to work
     with RSA keys of size 1024.
   * Improved alignment with Tcl's current .m4 file to get rid of
     "-prebind" deprecated message under macOS.
   * Improved handling of posix thread library for FreeBSD and OpenBSD

 - Use native thread_local storage for log handling when available
   (experimental).

 - Improved type cleanness for function pointers
 - Improved code locality
 - Improved error messages
 - Improved structure packing
 - Reduced variable scopes
 - Added missing "extern" declarations
 - Aligned function prototypes
 - Dropped potentially dangerous call to alloca()
 - Added typedefs for commonly used functions
 - Reduce potential dangling pointer dereferences
 - Aligned names of arguments in prototype with function definition
 - Introduced use attribute-based approach for denoting
   fall through in case statements
 - Added more declarations for PURE and CONST functions
 - Improved configurability for clang-tidy
 - Fixed macro name-clash with PostgreSQL
 - Improved spelling



Modules:
--------
 24 files changed, 1638 insertions(+), 2395 deletions(-)

nsdbpg:
- Fixed loading when multiple servers are used
- C Code cleanup (reduced warnings)

nsdbmysql:
- Fixed compatibility with current versions of NaviServer
- C Code cleanup (reduced warnings, improved spelling)

nssmtpd:
- Removed deprecated calls
- fix compilation with TCL_NO_DEPRECATED
- C Code cleanup (reduced implicit conversions, improved spelling)

nsdns:
- C Code cleanup (reduced warnings)

nsudp:
- Made code compilable with TCL_NO_DEPRECATED
- C Code cleanup (reduced warnings, improved spelling)

nszlib:
- Made code compile cleanly

nsimap:
- C Code cleanup (improved spelling)

nsphp:
- Upgraded module to PHP 7
- Fixed memory leaks
- extended regression test
- C Code cleanup (improved spelling)
- This is a major overhaul of nsphp, which makes it possible to use
  PHP 7 (tested with PHP 7.3.5). PHP 5 reached it EOL by jan 2019. PHP
  7 has substantial changes e.g. in memory and thread management
  compared to PHP 5, several interfaces and API calls have changed,
  such that it is not possible to compile the new version of nsphp
  with still PHP 5. In case, someone wants to use nsphp with PHP 5,
  please checkout versions before this commit from the repository.

nsstats:
- Added link to process page from mecurial hash to version
  details on Bitbucket
- Included "ns_driver info" in the reported values
- Include number of started thread per pools in reported statistics

nsdbi:
- C Code cleanup (don't shadow variables, clean compilation, improved spelling)

nsdbipg:
- C Code cleanup (clean compilation, improved spelling)

nsoracle:
- C Code cleanup (clean compilation)

nswebsocket:
- Compatibility with Tcl 8.7, which has no "identity" encoding anymore
- fixed startup messages
- C Code cleanup (improved spelling)

revproxy:
- Support for request cancellation via url_rewrite_callback (when it
  returns an empty URL)
- Don't raise error on ECONNRESET during spooling
- Improved logging
- Improved documentation
- Made channelCleanup more robust

letsencrypt:
- Major overhaul of the letsencrypt module to support ACME v2

  ACME (the Automated Certificate Management Environment, [1]) is the
  protocol used for certificate management on letsencrypt.org. The API
  version v was released on 2016 but was updated in 2018 by ACME v2,
  is not backwards compatible with v1. Letsencrypt announced in march
  2018 to drop the support of ACME v1 in several steps:

   - Nov 2019: End of account registrations via ACME v1
   - Jun 2020: End of new domain registrations via ACME v1
   - Jun 2021: EOL ACME v1 certificate issuing

  The new version is based on its crypto requirements solely on
  OpenSSL, it uses the NaviServer builtins and as well the "openssl"
  binary (the usage of tcllib pki was dropped). To avoid potential
  troubles, use this with a recent version of NaviServer (currently
  the tip version form BitBucket) or with NaviServer 4.99.19 when this
  is released.
- Improved logging and documentation
- Add documentation for obtaining multi-domain attributes (SAN).

nswebpush:
 - Added parameter "dopadding" to improve compatibility with Firefox on
   Android. It does not support padding. Many thanks to Wolfgang
   Winkler for reporting.
 - Added compatibility with current version of NaviServer
 - Always use binary format for appending (it does not seem necessary
   here, but it is used for consistency)
 - Code cleanup (improved spelling)

nsladp:
 - Adapted changes from Malte Sussdorf for the AOLserver version
   (from before 2008)
   https://www.mail-	archive.com/aolserver@listserv.aol.com/msg12073.html
  - Added compile flag to force LDAP v3
  - Rebind with original credentials after bind auth try
  - Incorporated changes from Andreas Parschalk (Univ. Innsbruck)
    including better documentation
  - Provided clean compilation on recent versions of NaviServer and Tcl

**********************************************************************
# NaviServer 4.99.18, released 2019-02-24
**********************************************************************

 133 files changed, 3314 insertions(+), 2106 deletions(-)


New Features:
-------------

 - Added ability to provide memory sizes via memory units (kB, MB, GB,
   KiB, MiB, GiB) in the configuration files and commands. We follow
   the approach taken by e.g. PostgreSQL and use 1024 as
   multiplicator, which is e.g. useful for buffer sizes. All memory
   sizes in the config files can be specified in memory
   units. Currently, the only commands supporting memory units are
   ns_cache_create, ns_cache_configure and ns_http. The configuration
   based on integers without memory units continues to work.


 - Portable config files (windows compatibility)

   Rationale: unixoid platforms use traditionally ".so" as extension
   of binary modules, no matter what "info sharedlibextension" is. On
   macOS, the sharedlibextension returns ".dylib", while the module is
   named ".so". Under windows, it seems that the extension of the module
   has to be ".dll", so we can't write portable config
   files without extra effort.

   The new code tries now first to load the library as specified for
   backward compatibility (maybe containing a file extension). When
   this fails, it tries to append either ".so" in unixoid platforms or
   ".dll" under windows.


 - New API call: ns_db currenthandles

   Return information about handles currently allocated to the thread
   performing this call. The result contains a dict with the pools,
   from which handles were allocated, the names of the handles and
   their "active" state (a handle is active between a "ns_db select"
   and the last "ns_db getrow" statement). If no handles are allocated
   by this thread, empty is returned.

   For example, a possible result is "main {nsdb0 1} subquery {nsdb1
   0}" indicating that the current thread has allocated handles from
   pool "main" and "subquery", but the handle from pool "main" (i.e.
   "nsdb0") is currently active (during a select).

   This feature requires Tcl 8.5 or newer.


 - More security features: SameSite support for cookies

   The command ns_setcookie supports now the flag "-samesite" with
   permissible values "strict|lax|none". When the flag is set it
   prevents the browser from sending this cookie along with cross-site
   requests to mitigate cross site scripting attacks. Permissible
   values are [term strict], [term lax], or [term none]
   (default). While the value [term strict] prevents sending the
   cookie to the target site in all cross-site browsing context, the
   value of [term lax] allows sending the cookie when the user clicks
   on regular links. For details, see
   https://www.owasp.org/index.php/SameSite

   The "SameSite" cookie flag is not yet part of an RFC, but most major
   browsers support it. Browsers that do not support it, ignore the flag
   silently (see https://caniuse.com/#search=samesite).

   Although most cookies should probably use the flags, in order to
   provide backward compatibility, the flag can't be activated by
   default on all cookies.


 - Better entries in server log for scheduled procedures.

   With this change, one can determine exactly, which scheduled thread
   was executing an instance of which scheduled procedure. Similarly
   as for connection threads, one can now distinguish, whether two
   log-entries are from the same instance of a scheduled proc or from
   different ones.

 - nsdb stats: Return as well number of currently connected DB connections.


Performance Improvements:
-------------------------

  - nsproxy: Fixed block in reaper thread that led to excessive time
    spent in the main reaper loop, thus blocking the whole proxy
    interface. This change improves concurrency and reduces potentially long
    locks of the full nsproxy machinery.


Bug Fixes:
----------

  - Improved combability with Tcl 8.5
    * make sure package "try" is used in regression test cases where needed

  - ns_http
    * Fixed potential problem with partial writes on HTTP requests
      with large bodies (e.g. POST of larger files)

    * Aligned implementation with documentation (if "wait" operation has no
      timeout, use timeout of queue operation)

    * Improved client connect() operations with half-configured IPv6
      installations.
      This change addresses especially a problem, where
      IPv6 is activated on a server, but it cannot be used to connect
      to the outside world.  In these situations, connect operations to
      hosts with domain names having both IPv4 and IPv6 addresses
      would fail, although IPv4 connections are possible. In this
      cases, one should actually either deactivate IPv6 on the machine
      or probably deactivate IPv6 name lookups in bind (option "-4",
      filter-aaaa-on-v4 yes;). With the new features, such configurations
      should not be necessary anymore. This change fixes also a
      memory and socket leak in this situation.

  - Cache transactions: make "ns_cache flush $cache" behave like
    "ns_cache_flush -glob $cache *" on "ns_cache_transaction_rollback".
    Previously, when the full cache was flushed, the rollback was not
    performed properly.

  - tcl_crypto:
    Align code with documentation (provide a default for option "-digest")

  - nscgi:
    Fixed potential memory leak

  - ns_sourceproc: fix deprecated function in cases in error cases,
    make clear in documentation that ns_register_procns_register_tcl
    is the preferred approach (many thanks to Russell Sorensen for
    reporting)

  - tcl/nstrace.tcl: undo change introduced with 4.99.17 to exclude
    content of ::tcl namespace since this causes problems with Tcl 8.5
    (problems with clock or "package require try" when executed during
    initial load phase.

  - Ns_VarUnset(): Deleting the entire nsv array when last value is
    deleted (many thanks to Andrew Piskorski).


Documentation improvements:
---------------------------

   - All documentation: use memory units when appropriate

   - doc/src/naviserver/ns_job.man: aligned documentation with
     implementation; use itemized list for describing entries in the
     result lists.

   - doc/src/manual/admin-maintenance.man:
     Improved sample service file

   - nsssl/doc/mann/nsssl.man:
     Improved sample service file

   - doc/src/naviserver/ns_log.man
     Added sample configuration for configuring logging behavior

   - doc/src/naviserver/ns_register.man,
     doc/src/naviserver/ns_shortcut_filter.man: provide links (and
     hints) between "ns_shortcut_filter" and "ns_register_filter"

   - Rework man pages for scheduled procedures: group all
     related information into a single man page and improve
     cross referencing, fix broken example code.

   - doc/src/naviserver/ns_job.man:
     Fix wrong argument order in example command.

   - Made markup in documentation more consistent
        doc/src/naviserver/commandlist.man,
        doc/src/naviserver/ns_adp_ctl.man, doc/src/naviserver/ns_cond.man,
        doc/src/naviserver/ns_critsec.man, doc/src/naviserver/ns_env.man,
        doc/src/naviserver/ns_event.man, doc/src/naviserver/ns_info.man,
        doc/src/naviserver/ns_rwlock.man, doc/src/naviserver/ns_sema.man,
        doc/src/naviserver/ns_writer.man, nslog/doc/mann/ns_accesslog.man

   - Various improvements on several other man pages:
   - Removed man page for non-existing command "ns_cookietime"


Tcl API Changes:
----------------

  - Mark ns_cancel explicitly as deprecated, before its use was just
    discouraged by the man page. Use ns_unschedule_proc instead.


Configuration Changes:
----------------------

  - Turn off Nagle algorithm (parameter nodelay) per default
    since this leads in current Linux systems to bad performance
    (e.g. seeing with Apache bench ~40ms per request latency
    when keepalive is used). The default is now set to false
    in the C code as well in nsd-config.tcl and openacs-config.tcl

  - New parameter "logusecdiff": include time difference since last
    log entry with microsecond (usec) resolution. This option is useful
    for determine latencies with minimal effort.

  - All sample config files:
    * Remove file extensions for binary modules
    * Improved documentation

  - sample-config.tcl:
    * Added sample for DNS configuration
    * Added sample server log configuration

  - openacs-config.tcl:
    * Deactivated SSLv3 by default
    * Adjusted comments to values from source code
    * Add sorting to use always pick the library with the highest
      version number


Code Changes:
-------------

  - Regressions testing:
    * Removed false positive
    * Extended tests: http.test, ns_striphtml.test, ns_cache.test
    * Replaced deprecated "ns_adp_eval" in test by "ns_adp_parse"


  - Improved portability:
    * fixed compilation issues for versions of OpenSSL before 1.0.2
    * Windows changes (Many thanks to Andrew Piskorski):
      + Fixed compilation issues with nsssl under windows
      + Improved makefiles
      + use "I64u" or "I32u" instead of c99 conventions, since
        these seem to be broken in many (all?) MSC versions.

  - Reduced code security smells: add *CLOEXEC to file descriptor open
    operation. This fixes no real issue (forks are very limited in
    nsd), but silences static analyzers.

  - Replaced UTF-8 string literals by hexadecimal-escape-sequences to
    avoid potential encoding limitations from older compilers

  - Improved code locality
  - Removed unused macro
  - Adding more declarations for PURE and CONST functions
  - Eased live of static analysis programs
  - Added "const" declarations, made symbol table static
  - Reduced variable scopes
  - Reduced dead assignments
  - Reduce assignments in expressions


Modules:
--------

 - nsstats:
   * Added information about spooler threads to "process" page
   * Added running ns_jobs to the "process" page
   * Added running scheduled procedures to the "process" page
   * Improved HTML layout of configparams

 - nsloopctl:
   * Fixed compilation with current versions


**********************************************************************
# NaviServer 4.99.17, released 2018-11-04
**********************************************************************

 421 files changed, 17805 insertions(+), 10275 deletions(-)

New Features:
-------------

  - Added brotli support for delivering static content
    ---------------------------------------------------
    The brotli compression format (RFC 7932) achieves better results for
    compression for typical web content compared to e.g. gzip and is
    supported by most current browsers. The definition of static
    content delivery is exactly the same for "brotli" as for static
    "gzip" content.

    New configuration options for ns/fastpath:
    * "brotli_static": should static brotli delivery be checked?
    * "brotli_refresh": should outdated brotli compressed files be refreshed?
    * "brotli_cmd": OS-level command with options used for brotli compression

  - "ns_conn" additions:
    * New subcommand "ns_conn acceptedcompression" to return accepted
      compressions for the current connection (gzip or brotli)

    * New subcommands "ns_conn currentaddr" and "ns_conn currentport"
      to refer to the address and port of the currently open server side
      of the socket.


  - New feature for GDPR: add mask IP addresses optionally in access log
    --------------------------------------------------------------------
    This feature is similar to "anonip" IP anonymizer of the Swiss
    privacy foundation): When this feature is activated, all IP
    addresses are masked in the log file, such that the host-specific
    (= person- specific) information is masked out and the IP-address
    does not match a particular individual anymore. Still, with the
    masking turned on, reverse DNS lookup and/or geolocation is
    possible.

    The option can be configured via the following parameters in the
    ".../module/nslog" section of the config file of NaviServer:
     * "masklogaddr": boolean value to turn feature on/off (default off)
     * "maskipv4": mask for IPv4 addresses (default 255.255.255.0)
     * "maskipv6": mask for IPv6 addresses (default ff:ff:ff:ff::)


  - New atomic "nsv_set" commands/options
    -------------------------------------

    * Obtain (old) value from nsv ARRAY and set it to a new value set foo

        set foo [nsv_set -reset ARRAY KEY NEWVALUE]

      After the operation, ARRAY(KEY) has a new value.
      The operation is similar to "nsv_set ARRAY KEY NEWVALUE",
      but the variant with "-reset" returns the old value.
      Similar to GETSET in REDIS.

   * Obtain a value from nsv ARRAY and unset it (no new value is provided).

        set foo [nsv_set -reset ARRAY KEY]

     The operations returns the old value of ARRAY(KEY) or empty, if
     it does not exist.  After the operation, the ARRAY(KEY) is unset.

   * Set a default value for a nsv ARRAY

        nsv_set -default ARRAY KEY DEFAULTVALUE

      Do nothing when ARRAY(KEY) has already a value.
      Return an error, when DEFAULTVALUE is not provided.
      Similar to SETNX in REDIS.


  - Extended functionality of "ns_http"
    -----------------------------------

    * Changed return value for "ns_http run" and "ns_http wait".
      Now the commands return attribute value pairs (Tcl dict).
      Previously, the commands returned different results,
      depending on the options

      - "ns_http run" returned the name of the queued command (which
        was completely useless, this the queued command was already
        terminated)
      - "ns_http wait" returned sometimes the body of the reply (when
        the reply was not spooled) or empty (spooled) or "1", when the
        option "-R" was specified

      Now the result is always a dict containing "status" (HTTP status
      code), "time" (elapsed time), "headers" (ns_set of the reply
      header fields, and either the "body" (reply body) or "file" (the
      name of the spooled file). The values in the dict might mirror
      the result of other (optional) output variables, which continue
      to work.

      Since the results were irregular and not documented in the man
      pages, the backward compatibility should be high. Also, the
      regression test of NaviServer was not effected by this change.


    * Support for asynchronous "ns_http" tasks:

      When the new flag "-donecallback" is provided, then a "ns_http"
      task is started in the background and does not require an
      "ns_http wait" anymore. Instead, when it finishes it executes
      the provided donecallback which receives as additional arguments
      the Tcl result (in form of an integer) and the result dict,
      returned otherwise from e.g. "ns_http run".

      As a consequence, requests of the form
         ns_http queue … -donecallback …
      differ from client requests without the callback
      in the following points:

      a) the command does not return a handle for "ns_http wait"
      b) The command is not automatically cleaned up (canceled)
         at the end of a connection requests
      c) Typically, donecallbacks are executed in a different
         thread than it was started.

      Some more options, which were previously only valid on
      "ns_http wait" (such as e.g. spoolsize) are now valid
      for "ns_http queue" as well.

      The new flag allows a developer to start many requests in
      parallel without having to start many threads or complex
      synchronization tasks.

    * New option "-body_file" for "ns_http wait" (similar to "ns_http
      queue" which can be used to specify a filename for the
      downloaded content)

    * New option "-outputfile" to "ns_http run" and "ns_http wait":
      by specifying the option "-outputfile" the received file will be
      always written to the disk, no matter how large it is.

    * New subcommand "ns_http stats": returns a dict (flat list of
      attributes and values). The list contains "task", "url",
      "requestlength", "sent", "replylength" and "received".


  - Support resolving a hostname against multiple IP addresses
    ----------------------------------------------------------

    * In case, one domain name has multiple IP addresses registered,
      previous versions of NaviServer tried only the first returned
      address and returned an error, when this failed. This happened
      when using client functions (e.g. ns_http).

    * hostnames with multiple IP addresses are nowadays quite common,
      e.g. "localhost" having an IPv4 and an IPv6 address registered. In
      previous versions, when e.g. localhost has as first address the IPv6
      address, but IPv6 was not active, it returned an error.

    * resolving against IP addresses continues to work as always.


  - Extended crypto functionality
    -----------------------------

     * Added HMAC-based Extract-and-Expand Key Derivation Function (HKDF)
          ::ns_crypto::md hkdf -digest sha256 ....
       (requires OpenSSL 1.1.0 or newer)

     * Added support for elliptic curve cryptography
        . ns_crypto::eckey import ?-string string? ?-encoding encoding?
        . ns_crypto::eckey priv ?-pem pem? ?-encoding encoding?
        . ns_crypto::eckey pub ?-pem pem? ?-encoding encoding?
        . ns_crypto::eckey sharedsecret ?-pem pem? ?-encoding encoding? pubkey
        . ns_crypto::eckey generate ?-name name? ?-pem pem?

     * Added support for getting an arbitrary number of random bytes
       based on crypto support on OpenSSL:
        . ns_crypto::randombytes ?-encoding encoding? bytes

     * Added support for Authenticated Encryption with Associated Data
       (AEAD) scheme, which provides confidentiality, integrity, and authenticity.

        . ns_crypto::aead::encrypt string ?-aad aad? ?-cipher cipher? ?-encoding encoding? ?-iv iv? ?-key key? input"
        . ns_crypto::aead::decrypt string ?-aad aad? ?-cipher cipher? ?-encoding encoding? ?-iv iv? ?-key key? ?-tag tag? input"

     * Added "-encoding hex|base64url|base64" option for output encoding
        for the crypto functions. Previously, all these functions returned the
        result in "hex" format. If the option is not specified, the result
        is the same as before (hex). The encoding option was added to the
        following functions:
        - ns_crypto::hmac string
        - ns_crypto::hmac get
        - ns_crypto::md string
        - ns_crypto::md get
        - ns_crypto::md vapidsign
        - ns_crypto::enc


  - "ns_connchan" improvements
    --------------------------

    * Callback suspension: a Tcl socket callback function might now
      return the value "2" to flag that the callback will be
      suspended, but it keeps the socket open. Previously, the Tcl
      callback could return just "0" (callback is cancelled, socket is
      closed) or "1" (continue callback handling, keep socket open).
      This can be used to suspend callback handling on bottlenecks and
      continue later, when situation improves.

    * "ns_connchan write": The function returns now the number of
      bytes sent, which might be less than the length of the data to
      be sent.

    * "ns_connchan list": the function returns now two more fields per
      entry: a) cmd name of the callback (eases debugging, when
      callbacks are changed dynamically) b) conditions used for
      registering the callback.

    * The "ns_connchan" callbacks are now listed via the nsstats
      interface as well (with proper callback info).


  - Added Possibility to add per-server "initcmds" to config file
    -------------------------------------------------------------

    This new feature provides an easy means to add command which
    should be executed after server initialization into a configuration
    files. By using the "initcmds" one can start multiple instances
    of NaviServer differing just in the initialization command
    by providing different config files. The "initcmds" approach
    has the advantage over e.g. "ns_atserverstart" that it is
    executed in a state when the server is fully initialized.

    #
    # Parameters of the "tcl" section of the server "myserver"
    #
    ns_section ns/server/myserver/tcl {
      ns_param initcmds {
        ns_log notice "=== Hello World from server: [ns_info server]"
      }
    }

  - Improved readability for config files
    -------------------------------------

    The "ns_section" command has new an optional last argument for the
    parameters of its configuration section. Instead of writing e.g.

       ns_section ns/parameters
       ns_param serverlog    $logroot/error.log
       ns_param pidfile      $logroot/nsd.pid
       ns_param home         $homedir
       #...

    one can write now

       ns_section ns/parameters {
           ns_param serverlog   $logroot/error.log
           ns_param pidfile     $logroot/nsd.pid
           ns_param home        $homedir
           #...
       }

    This block notation has two advantages: a) it shows clearly, where
    the section ends and b) when using an editor with automatic
    indentation, the log file looks nicer without manual indentation
    work. This change is fully backward compatible, old style config
    files continue to work.


  - Further new commands and features
    ---------------------------------

    * "ns_hash": provide a interface for the HashStringKey() function
      (very useful for e.g. cache partitioning)

    * "ns_reflow_text".
          ns_reflow_text ?-width width? ?-offset offset? ?-prefix prefix? ?--? text
      Tcl-based solutions are surprisingly slow on largish input.

    * "ns_base64urlendcode", "ns_base64urldedcode": URL-save variants of base64,
      used in various new RFCs for passing base64 values in HTTP requests.

   * "ns_uuid": runtime efficient version of a version 4 UUID
      according to RFC 4122: A Universally Unique IDentifier (UUID)
      URN Namespace

   * Improved results of [ns_cache_stats -contents ...]. The command
     returns now a tcl list instead of a string, including reuse count.

  - Improved results of "ns_striphtml":
     * Added resolving of all HTML4 entities (including &nbsp; etc.)
     * Stripped as well HTML comments.


Performance Improvements:
-------------------------

  - Check for epoch updates on blue-prints as well in cleanup phase
    (deallocate trace) to reduce latency for client requests.


Bug Fixes:
----------

  - Don't try to serve redirected files in case the connection is
    already closed (will lead only to confusing messages)

  - Ns_IsBinaryMimeType(): When a chartype is specified, never assume
    the mimetype is binary.

  - ns_getformfile: Don't rely on global variables
    (see https://sourceforge.net/p/naviserver/bugs/80/)
    Before this change, Depending on configured values,
    ns_getformfile could have missed uploaded files.

  - Added missing fetch commands for obtaining handles (on obviously
    seldom used subcommands "ns_db setexception|sp_setparam")

  - ns_http:
    * Timeout and connection behavior show works now consistent
      for HTTP and HTTPS URLs.
    * Fixed a potential bug (infinite loop) when requests
      run into timeouts.

  - "ns_set print": align with documented behavior

  - "ns_parseurl": make results more robust, when a URL with a colon
    in the path was given, but no port provided (detected a port
    incorrectly)

  - "ns_parseformfile": handle also www-form-urlencoded (in
     addition to multipart/form-data as before)

  - Windows:
    * Make sure to create temporary files correctly under windows (many
      thanks to Oleg Oleinik)
    * Incorrect handle was used to perform operations on the
      process in Ns_WaitForProcess (many thanks to Oleg Oleinik)


Documentation improvements:
---------------------------

  - Updated several man pages
    * admin-db.man:
    * admin-install.man
    * admin-maintenance.man
    * adp-overview.man
    * commandlist.man
    * main-features.man
    * main-history.man
    * ns_accesslog.man
    * ns_adp.man
    * ns_adp_argc.man
    * ns_adp_argv.man
    * ns_adp_bind_args.man
    * ns_adp_eval.man
    * ns_adp_flush.man
    * ns_adp_info.man
    * ns_adp_safeeval.man
    * ns_atexit.man
    * ns_atexit.man
    * ns_atshutdown.man
    * ns_atsignal.man
    * ns_base64.man
    * ns_base64encode.man
    * ns_conn.man
    * ns_connchan.man
    * ns_cookie.man
    * ns_db.man
    * ns_driver.man
    * ns_fmttime.man
    * ns_getcontent.man
    * ns_getform.man
    * ns_hmac.man
    * ns_hotp.man
    * ns_http.man
    * ns_httpget.man
    * ns_httpopen.man
    * ns_ictl.man
    * ns_job.man
    * ns_kill.man
    * ns_md.man
    * ns_memoize.man
    * ns_mutex.man
    * ns_parsequery.man
    * ns_perm.man
    * ns_proxy.man
    * ns_queryexists.man
    * ns_queryget.man
    * ns_querygetall.man
    * ns_quotehtml.man
    * ns_rand.man
    * ns_register.man
    * ns_return.man
    * ns_rlimit.man
    * ns_schedule_proc.man
    * ns_sendmail.man
    * ns_server.man
    * ns_set.man
    * ns_set.man:
    * ns_setexpires.man
    * ns_sockopen.man
    * ns_sockselect.man
    * ns_striphtml.man
    * ns_thread.man
    * ns_time.man
    * ns_tmpnam.man
    * ns_totp.man
    * ns_urlspace.man
    * ns_uuencode.man
    * ns_writer.man
    * nscgi.man
    * nsperm.man
    * nssock.man
    * nsv.man
    * returnstatus-cmds.man
    * tcl-lib-file.man
    * tcl-lib-nstrace.man
    * tcl-libraries.man
    * tcl-overview.man


Tcl API Changes:
----------------

  - "ns_conn isconnected": returns now false, when the connection is
     already closed. Otherwise we have to add a new subcommand
     "ns_conn closed", which seems somewhat odd (isconnected true and
     closed true?)

  - "ns_cache_stats" returns now hitrate in form of a float instead of
    an integer.


C API Changes:
--------------

   - Ns_SockTimedConnect2() returns now Ns_ReturnCode to be able to
     distinguish between timeouts and errors

   - Ns_SockConnectError(): new call to provide consistent error messages
     and to set Tcl error info consistently


Configuration Changes:
----------------------

  - Use same initialization for "enablelclpages" when configured over
    "ns/server/$server" or over "ns/server/$server/adp" to avoid subtle
    differences on global variables.

  - Extended sample config files:

    * nsd-config.tcl
       . Added parameter "masklogaddr" for "nslog" section
       . Added parameter for "gzip" and "brotli" static delivery
       . Added parameter for "initcmds"
       . Added setting for recommended environment variables
         HOME, LANG and RANDFILE. RANDFILE is sometimes needed
          to avoid surprises with permissions, when OpenSSL
          crypto functions are called from the server

    * openacs-config.tcl
       . Switched to PostgreSQL's conninfo notation in the datasource
         to hint that more such parameters are possible as well
         (e.g. connections via SSL)
       . Added comments and examples for configuring OpenACS caches
       . Added comments how to configure EmailDeliveryMode via config file
       . Added comments how to configure IncludeCallingInfo of OpenACS API browser
       . Added comments how to configure WithDeprecatedCode
       . Added example for activating more intense SQL logging
       . Added subsite-based error pages
       . Added section indicating how to configure for nsstats module
       . Added parameter settings for "reuseport"
       . Added parameter "masklogaddr" for "nslog" section
       . Added parameter for "brotli" static delivery
       . Preconfigure customized error pages based on subsites

  - Config files changed to block notation (see above)

  - Improved handling of configuration errors:
    * Provided better log message, when configured value is out of range
    * Updated config values when range check corrects the value to get the
      finally configured value via introspection.


Code Changes:
-------------

  - Extended regression test:
        * tests/adp.test
        * tests/compat.test
        * tests/http.test
        * tests/ns_base64.test
        * tests/ns_base64encode.test
        * tests/ns_cache.test
        * tests/ns_conn.test
        * tests/ns_crypto.test
        * tests/ns_nsv.test
        * tests/ns_parseurl.test
        * tests/ns_reflow_text.test
        * tests/ns_server.test
        * tests/ns_striphtml.test


 - Added version tag of NaviServer to "starting" message in log file
   to ease analysis in case of problems.

 - Implemented deprecated commands as Tcl proc and complain on
   its usage
      . ns_adp_eval
      . ns_adp_safeeval

  - Improved Platform support:
    * Extended list of platforms for manual provisioning of __PRIPTR_PREFIX
      in case it is not defined.
    * Do not rely on implementation defined print/scan format "%p",
      but use instead standardized integer types.
    * Windows:
      . Improved type-cleanness (many thanks to Oleg Oleinik)
      . Support to compile with MSVC 2017 (many thanks to Oleg Oleinik)
      . When compiling with VS 2012, use built-in support for
        intptr_t and uintptr_t.
      . Added support to run regression test under Windows
        (many thanks to Oleg Oleinik)

  - Changed preset encodings (when not specified in config file) for
    files with extensions .htm, .html, and .adp from iso8859-1 to
    utf-8.

  - Improved debugging support:

    * Added compiler-flag NS_MUTEX_NAME_DEBUG for ease locating
      anonymous mutexes.
    * Provided names for all remaining mutexes to make it easier
      to pinpoint bottlenecks due to mutexes
    * Improve debugging output in various messages, when debugging
      options are activated.


  - Minor update of mime types based on actual IANA media types.

  - Provided compatibility with Tcl 8.7.2 (removed CONST and VOID macros)
  - Further improved robustness by avoiding potential NULL dereferences
    found be static code analyzers (mostly error cases)
  - Improved configure scripts
  - Make sure, we have enough space for the terminating null character
  - Added "pure" specifier for improved code generation

  - Various code smell removals
    * Prefer boolean type over int
    * Improved type cleanness
    * Reduced implicit conversions
    * Reduced number of return statements before end of function
    * Don't pass implementation-defined NULL after the last typed argument
      to a variadic function
    * Removed dead assignments
    * Added "const" declarations
    * Fixed typos, improved comments


Modules:
--------

 - nsdbbdb (many thanks to Brendan Graves):
   * Changed to work with FreeTDS 1.00.86
   * Updated outdated paths.

 - nsdbpg:
   * Added sample configuration to include hints how to use SSL
     connections to the database
   * Provided compatibility with Tcl 8.7.2
   * Minor code cleanups

 - nssmtpd, nsdns, nstftpd, nsradiusd, nsdbi, nsdbipg:
   * Brought code in sync with the current code base (including IPv6, 8.7.2 compat)
   * Improved spelling

 - nsphp (many thanks to Anthony Bennett):
   * Refactored for newer versions of NaviServer
   * Improved README and spelling

 - nsstats:
   * Added results to "ns_connchan list" to per-server info
   * Added optional query parameter "raw=0|1" to switch between
     raw and prettified numbers
   * Improved number prettification
   * Added optional query parameter "max=..." for controlling the number of
     per-cache entries shown (default 50)
   * Improved cache statistics: added hits/req, saved/req, saved/hit; dropped saved/KB
   * Improved mutex statistics: added locks/req, potential locks/req, potential locks per second
   * Added summative statistics to mutex locks page
   * Made background locks (locks, not included in per-request statistics)
     configurable via NaviServer config file
   * Various other small changes and beautifications (use more CSS)
   * Bumped version to 1.8

 - nsoracle:
   * Fixed potential crash when oci_error_p is called with dbh == NULL
     (many thanks to Oleg Oleinik)
   * Some more code cleanup and improved spellings.

 - websocket:
   * Fixed potential bug: make sure that upgrade header is sent as a single block.
   * More minor code cleanup.

 - revproxy:
   * Fixed potential blocking conditions when send buffer of OS overflows.
     With "-sendtimeout 0" a call to "ns_connchan write" might write less
     bytes than desired; In this case, callbacks are suspended and continue
     when the situation improves.
   * Added new switches "-sendtimeout" and "-receivetimeout" to revproxy::upstream
   * Added "-backend_reply_callback" to ::revproxy::upstream to allow proxy the
     modification of backend header fields per request.
   * Bumped version number to 0.11

 - letsencrypt:
   * Modernized code: use built-in ns_base64urlencode (requires 4.99.17)
   * Changed order of certificates in pem file (private key first)
   * Don't hard-code OpenSSL dir on OS (many thanks to Stefan Sobernig)

 - nswebpush:
   * New module for implementing Web Push via NaviServer
     (Many thanks to Georg Prohaska)
   * For details, see: https://bitbucket.org/naviserver/nswebpush/src/default/

**********************************************************************
# NaviServer 4.99.16, released 2017-12-29
**********************************************************************

 345 files changed, 16488 insertions(+), 10401 deletions(-)

New Features:
-------------
  - ns_cache improvements:

    * Allow runtime reaction and re-configuration of caches
      (e.g. grow/shrink a cache via new cmd ns_cache_configure)

    * Added cache transaction semantics

      Background: When ns_cache_* commands are used within a database
      transaction (e.g. in OpenACS), it might occur that partial
      results of the transaction are cached before the transaction is
      committed.  When the transaction is rolled back, invalid values
      might be kept in the stack leading to erroneous and hard to
      debug behavior.  Furthermore, information about changes might
      leak into other concurrent threads via the cache, even before
      the transaction is committed.

      The new cache transaction semantics is implemented via the three
      commands

         - ns_cache_transaction_begin
         - ns_cache_transaction_commit
         - ns_cache_transaction_rollback

        When no ns_cache_transaction* commands are used, the behavior is
        exactly as before.

        When ns_cache_transaction* commands are in use, the following
        functionalities become available

         - The ability to rollback of the values since the matching
           ns_cache_transaction_begin

         - Isolation of behavior: cached values from incomplete cache
           transactions are just visible from the current thread, but
           not from other threads.

         - Nesting: transactions can be nested
           (up to a compile time constant, per default: 16)

         - Introspection: the statistics about cache commits and
           rollbacks are included in the cache statistics.

    * Support caches sizes larger than 2GB

    * Summary of new ns_cache* commands
      . ns_cache_configure to change cache parameters at runtime
      .        ns_cache_exists: This command is more than an order of
        magnitude faster than [expr {"foo" in [ns_cache_names]]
      . ns_cache_transaction_begin
      . ns_cache_transaction_commit
      . ns_cache_transaction_rollback


  - Virtual server improvements

    Make mapping of host entries in the virtual server definition more
    intelligent to avoid newbie gotchas and hard to find
    mis-configurations (entries in e.g. nssock/servers)
     a) add automatically an entry with the port, when none is given
     b) complain, when driver is not listening on the specified port
     c) add automatically an entry without the port, when the driver
       listening on the default port.
    Old configurations (doing a-c manually) should continue to work

  - Improved integration of NaviServer with e.g. service files (systemd):
    When the server is starting in a forking mode, return a nonzero
    return code, when initialization of the server went wrong (e.g.
    error in the config file)


  - nsdb:
    provide interface for obtaining session_ids. When implementing
    e.g. prepared statements over the nsdbpg driver, the prepared
    statement is just valid for one session. by providing the
    session_id on the Tcl layer, prepared statements can be provided
    selectively on the Tcl level.


  - https:
    * Support OpenSSL 1.1.0 (configuration and runtime)
    * Support LibreSSL 2.6.3 and 2.6.4
    * Improved support for ancient versions of OpenSSL (e.g. in CentOS 5.0)
    * Added support for client side Server Name Indication (SNI)
    * Report attempted TLS handshakes on plain connections to error.log


  - nscgi: new config parameter "allowstaticresources"

    New parameter "allowstaticresources": provide control on whether
    static resources can be delivered from a cgi-bin directory.

    Background: When CGI scripts are called from a cgi-bin directory
    without an explicit extension mapping to a script interpreter
    (e.g.  Perl, Bash, ...) the script has to be set executable. If
    this is not the case, the CGI script is delivered in source code,
    which might reveal unwanted information. The reason for this
    behavior was, that one can so deliver also static resources
    (e.g. images) from a cgi-bin directory. Now this behavior con be
    controlled with the configure parameter "allowstaticresources",
    which is by default off.  If an application depends on this
    behavior, please turn it on in the config file (in the nscgi
    section).


  - nsproxy:
    New subcommand "ns_proxy stats" to provide usage and runtime
    statistics per nsproxy pool.


  - logging:

    * Better error.log entries: Include the connection id in the
      thread name to ease debugging, when multiple requests of the
      same connection thread write to the error.log and it is not
      clear, where the first ends and the next starts.

    * Write notice message to error.log when entities are too large
      to provide information about possible misconfigurations or
      attacks in the error log

    * Added new config parameter for nslog: "logthreadname"

      When the parameter is specified, the thread name is placed as
      second field in the access.log. This eases debugging, since one
      can now link the lines in error.log caused by a request with
      the line in the access.log without the need of guessing via
      time-stamps. The thread name contains the name of the
      connection pool and a connection id.

   *  When "mutexlocktrace" is activated, use thread name instead
      of id to ease debugging


  - Added parameter "defaultextension" for adp section in config file.
    Can be set e.g. to ".adp" to test for FILENAME.adp, when adp is
    mapped to FILENAME



Performance Improvements:
-------------------------

  * Improved performance of ns_urlencode/ns_urldecode in common
    cases by about a factor of 2

  * Improved performance by replacing the slow "snprintf(... %d ...)"
    function by the new functions ns_uint32toa() and ns_uint64toa().
    This change improved the performance of EnterSet() by nearly a
    factor of 2.5. Before, snprintf() took in this function 3x (!) as
    long as Tcl_CreateHashEntry(); the new ns_u32toa() is about 6x
    faster than Tcl_CreateHashEntry().

  * Improved performance of ns_quotehtml:

    In real-world applications (with e.g. OpenACS) this function is
    one the most frequently used functions of NaviServer. This
    change improves the performance of "ns_quotehtml" by about 40-60% by
    avoiding per-character calls to *DStringAppend and some more
    improvements.

  * Improved performance of server internal "ns_set" operations: remove
    the need of 3 malloc()/free() pairs per request

  * Use Tcl_CreateHashEntry() in frequently called functions instead
    of Tcl_FindHashEntry() since the second one uses the first.

  * Avoid strlen() operations on several occasions
  * Improved speed of line-counting in .adp files by a factor of 2
  * Reduced scope of mutex lock when registering filters.


Bug Fixes:
----------

 - Allow fully qualified domain names in "Host" header field
   (as allowed in RFC 2976)

 - Avoid potential hangs of nxproxy in cases the evaltimeout is very
   small and the client is writing much data causing blocking write
   operations

 - urlencode reform:

   * The new code conforms to RFC3986 (2005) rather than RFC1738
     (1994) and RFC1808 (1995) vs. RFC2396 (1998).  The newer RFC3986
     has a more precise and differently structured definition (e.g. no
     'unwise' characters) of characters encoded in URLs. The coding of
     the query part is actually defined in the HTML 4.01
     definitions. Legacy sites can use the old encoding, when
     compiling NaviServer with RFC1738 defined.

   * Produce a warning, when a not properly encoded URL is passed to
     the location header field (e.g. ns_returnredirect). Some newer
     browsers might reject those redirects. Only characters, which
     have to be always coded, are flagged.

   * ns_urldecode: Make sure that only valid percent codes are
     converted back.

   * ns_urledecode: Use URL encoding charset, when no charset is
     specified.  This fixes an old (at least 10 year old) bug which
     can allow one to sneak in binary nulls into query variables, which
     provide a potential injection attack vector


  - ns_server active|all|queued: Better handling of querying data from
    concurrent threads. Handle now semi-parsed requests: these are not
    "queued", but not all information is available for querying it. We
    do now the best effort to report on fields that are trusted.

  - Complain on connection output operations when the connection is
    already closed. Previous version of NaviServer swallowed output
    operations on already-closed connections more or less silently,
    leading to hard to understand messages in the error log. This
    happens in particular often during error handling in OpenACS,
    where a "ad_script_obort" is missing. The new code raises now an
    error message, pointing to the erroneous code. When the old
    behavior is necessary for a while for legacy installations, the
    global configuration parameter "rejectalreadyclosedconn" can be
    set to "false".

  - Fix duplicate DriverClose calls in context of UDP drivers

  - Undo potential crlf-translations in the body of (e.g. POST)
    requests with Content-Type "www-form-urlencoded"

    Background: When a hidden form fields contains line-breaks, these
    are transformed pn transit into CRLF by current browsers in POST
    requests. In this step the value of a hidden form-field might
    become larger on every iteration, which might result in a
    quadratic growth on multiple edits of such a field. The new
    behavior undoes this effect.

  - Improved handling of requests in ancient (pre HTTP/1.0 1996) HTTP
    requests in combination with writer threads. Previous versions
    could run into a too restrictive sanity assert, assuming that
    reply headers must be always present (which is not the case in the
    rather informal HTTP versions before HTTP/1.0)

  - Virtual server fixes:
    * Avoid potential double-initialization of driver modules when
      multiple servers are used.
    * Postpone registration of virtual servers until all servers
      are defined. Before it was possible that NaviServer boot was
      terminated, when a default server of a driver was not yet defined.

  - Improved handling of binary data:
    NsTclObjIsByteArray() behaves now more like the (Tcl internal)
    TclIsPureByteArray() to figure out, when the bytearray data has
    to be treated as binary. Cases of pure and impure bytearrays
    are handled now by NaviServer.

  - Fixed old bug, were SSL_shutdown could hang (observed on Linux
    systems)

  - Fixed potential crashes as flagged by fb infer.

  - Improved robustness on invalid URLs: Don't Fatal on invalid URLs
    passed to NSDriverClientOpen(), but spit out a warning.

  - Improved Tcl code safety (guarding "file delete" against names
    starting with a "--")

  - Improved handling of invalid input from config file for rolling
    files

  - Make sure "ns_server serverdir" and "ns_server pagedir" return
    normalized paths to avoid potential confusions

  - Improved windows portability:
    * Cope with changes in Universal CRT in Visual Studio 2015 where e.g.
      vsnprintf() is no longer identical to _vsnprintf().

    * Improved Windows support for recent versions of visual studio
      (versions after visual studio 2010) by introducing NS_EINPROGRESS
      and NS_EINTR for abstracting from the raw constants (many thanks to
      Maurizio for the input)

    * Make nsproxy compile-able under windows

  - Improved Unix Portability:
    Support systems without RLIMIT_AS (e.g. OpenBSD 6.2)

  - Improved Tcl portability:

    * Starting with Tcl 8.7a1, Tcl has actually two different types
      for bytearrays, the old "tclByteArrayType" and a new
      "properByteArrayType", where both have the string name
      "bytearray".  NsTclObjIsByteArray() is now extended to handle
      both types.



Documentation improvements:
---------------------------

  - Updated several man pages
    * admin-maintenance.man
    * commandlist.man
    * ns_accesslog.man
    * ns_adp_exception.man
    * ns_adp_include.man
    * ns_base64decode.man
    * ns_buildsqldate.man
    * ns_cache.man
    * ns_cancel.man
    * ns_chan.man
    * ns_connchan.man
    * ns_db.man
    * ns_driver.man
    * ns_gmtime.man
    * ns_http.man
    * ns_info.man
    * ns_job.man
    * ns_locationproc.man
    * ns_parseheader.man
    * ns_perm.man
    * ns_proxy.man
    * ns_serverrootproc.man
    * ns_shutdown.man
    * ns_sockcallback.man
    * ns_urlencode.man
    * ns_write.man
    * nssock.man
    * nsssl.man
    * ns_setprivileges.man
    * returnstatus-cmds.man
    * tcl-overview.man

  - Additional global documentation changes:
    * Added various cross references with "see also"
    * Added keywords for "global builtin" and "server builtin" to
      distinguish between per-server commands and global commands
    * Added for every module the name of the module as "keyword"
    * Make markup of options more consistent

  - Improved banner of online man pages:
    * fix markup
    * make URLs protocol agnostic
    * use new .io domain of sourceforge

  - Fixed spelling errors


Tcl API Changes:
  - ns_connchan: new option "-driver" for "ns_connchan open"
  - ns_cache_create returns now boolean to flag success
  - "ns_http queue|run" new parameter "-hostname" for handling SNI

  - Removed useless and undocumented subcommand "ns_set idelete"

   * ns_urlencode: New flag "-uppercase" added for supporting encoding
     for OAuth (RFC 5849); note that the "path" segment encoding has
     to be used to avoid coding space as "+".

   * ns_urlencode and ns_urldecode: Additional accepted value "cookies
     "for parameter "-part" to request cookie encoding/decoding.

   * ns_getcookie: New option "-all"

     Background: By using a cookie domain, it is possible that a
     cookie with a specified name is given two value, one from
     e.g. the parent domain, one from the current; this can lead to
     situation not easy to debug, when e.g. domain cookies are
     introduced from other applications in the same domain. The "-all"
     option provides infrastructure support to detect such situations
     by returning potentially multiple values for the cookie.

   * ns_connchan:
      New (experimental) subcommand
         ns_connchan listen ?-driver d? ?-server s? ?-bind? address port script
      Start a listening connection for the ns_connchan interface;
      Still missing: https variant via specifying "-driver" +
      handling of "-server" (and obtaining defaultserver)

  * sendmail.tcl
    - For the deprecated warning, do not write entire body of email to
      the log
    - Use local time (with timezone) instead of UTC in Date header


C API Changes:
--------------

  - New API function NsConnRequire() to make handling of required
    connections and error results more regular.

  - New API functions
      . Ns_CookieEncode()
      . Ns_CookieDecode()
      . NSDriverSockNew(): create an initialized driver Sock structure
      . Ns_HttpMessageParse(): parse a (potentially incomplete) HTTP message
      . ns_uint32toa()
      . ns_uint64toa(): substantially faster conversion of integer to
        string than snprintf()

  - Ns_SockListenCallback: alter interface to (a) return the listening
    socket and (b) to be able to bind to the fresh socket. This is
    necessary for e.g. FTPD's passive server connections, where the
    server offers a freshly bound socket to the client to connect to
    (EPSV, extended passive mode).

  - driver.c:
    * Factored out LookupDriver() to improve reusability
    * New function NSDriverSockNew() to create an initialized driver Sock
      structure,


Configuration Changes:
----------------------

  - Removed need to specify port for virtual servers in */servers
    section of the config files

  - Extended sample config files:

    * nsd-config.tcl
       . Added new nslog parameter "logthreadname"
       . Added new global parameter "rejectalreadyclosedconn"

    * openacs-config.tcl
       . Added configuration for strict-transport-security (HSTS)
       . Added setting of OpenACS kernel parameter
         "NsShutdownWithNonZeroExitCode" in sample config file
       . Eased configuration for nsssl by simply setting https port
       . Added new nslog parameter "logthreadname"
       . Added new global parameter "rejectalreadyclosedconn"

    * sample-config.tcl:
       . Included global parameter "shutdowntimeout" in sample config file
       . Included parameter "allowstaticresources" in nscgi section
       . Added new nslog parameter "logthreadname"
       . Added new global parameter "rejectalreadyclosedconn"
       . Make it work out-of-the box


Code Changes:
-------------

  - Reworked TLS cleanup (necessary for Tcl 8.7 and beyond); align it
    to the Tcl practices. Add compatibility for Tcl 8.5- w.r.t
    notifier-thread init after the fork.

  - Switched to the recommended way of creating detached threads via
    pthread attribute (see e.g.
    https://docs.oracle.com/cd/E19455-01/806-5257/6je9h032l/index.html)

 - Extended regression tests
    * ns_urlspace.test
    * cookies.test
    * ns_sls.test
    * tclresp.test
    * ns_urlencode.test
    * url2file.test
    * ns_conn_host.test
    * ns_pagepath.test
    * ns_serverpath.test
    * ns_server.test
    * ns_proxy.test
    * http.test

  - Code cleanup
    * Added const declarations
    * Added missing prototypes
    * Don't shadow local variables
    * Marked unused arguments as UNUSED
    * Removed old-style function definitions
    * Reduced implicit conversions (gcc7)
    * Prefer type use "bool" over "int" when applicable
    * Don't pass implementation-defined NULL after the last typed
      argument to a variadic function
    * Reduced number of return statements before end of function
    * Reduced variable scopes
    * Reduced size of huge switch statements

  - API modernization
    * Prefer usage of Ns_ParseObjv over manual parsing and
      error message generation
    * Prefer Tcl_SetObjResult over Tcl_SetResult
    * Stop using readdir_r() unless it is forced via compile flag
    * Aligned casts to Tcl 8.6
    * Replaced all occurrences of strcpy() with more safe variants
    * Replaced all occurrences of sprintf()  by snprintf()
      to protect better against buffer overflows
    * Prefer void* over legacy caddr_r
    * Replaced all calls to deprecated function Tcl_DStringTrunc()
      by Tcl_DStringSetLength()

 - Implemented deprecated commands as Tcl proc and complain on
   its usage
      . ns_puts
      . ns_returnadminnotice
      . env

 - Silenced static checker

 - Add CFLAGSs for convenient testing/cleanup
   (CFLAGS_TIDY, CFLAGS_DEFINITION, CFLAGS_CONVERSION)

 - Improved error messages


Modules:
--------

 - nsstats:
    . Format values in human readable form (unless &raw=1 is used in query)
    . Return proxy stats form all proxy pools
    . Include expire date of certificate in "process" page
    . Added "commit" and "rollback" to cache statistics

 - nsdbpg:
    . Report more detailed version numbers used during built process
    . Honor "logsqlerrors" settings from config file
    . Truncate SQL statement in error.log to 10.000 chars if longer
      (to avoid overlong log file entries)
    . Improved backwards compatibility with ancient versions of PostgreSQL

 - nsimap:
    . Added optional flag "-novalidatecert" to "ns_imap open"
      (name from the flag of the IMAP implementation)
    . Use NaviServer built-in config check for SSL libraries and use same libraries
    . Updated to meet engineering standards

 - revproxy:
    . Added url_rewrite_callback
    . Added timeout handling
    . Added support for handling requests with provided content (POST, PUT, ...)
    . Generalized error handling, reverse callback registration as suggested by David.
    . Close connection explicitly after every request

 - letsencrypt:
    . New module for managing server certificates via Let's Encrypt

 - WebSocket:
    . Various small updates (links, spelling errors, ...)




**********************************************************************
# NaviServer 4.99.15, released 2017-01-10
**********************************************************************

 103 files changed, 3497 insertions(+), 1577 deletions(-)

New Features:

 - Multiple driver threads for listening on the same port:

   When OS kernels support SO_REUSEPORT (which is the case on Linux
   since Kernel 3.9, macOS 10.3, Solaris 11, *BSD), one can specify
   now multiple driver threads for exactly the same listening address
   (protocol/IP-address/port) via the new config option
   "driverthreads" with a value larger than 1. With this new feature,
   NaviServer supports now for all stages of a request multi-threaded
   execution (driverthreads, spoolerthreads, connection threads, and
   writerthreads).

   Tests show that even with high number of concurrent clients, one
   can improve the throughput for high numbers of concurrent clients
   slightly (e.g. for 2 driverthreads and 250 concurrent clients, the
   throughput increases by ~9%, see
   https://www.mail-archive.com/naviserver-devel@lists.sourceforge.net/msg03445.html)

   Note: When using multiple driver threads on privileged ports, one
   has to add "#" followed by the number of necessary bind operations
   to the prebind address. Otherwise, prebind will bind to the address
   only once, and only one driver thread can be used.


 - Dynamic connection thread pool mapping:

   The new version of NaviServer extends the mapping of requests to
   connection thread pools by making it (a) introspectible and (b)
   dynamic (changeable at runtime). Dynamic thread pool mapping can
   avoid overlong blocking of connection threads by an unexpected peak
   of slow requests by moving these to a separate connection pool.
   For a detailed motivation, see
   https://www.mail-archive.com/naviserver-devel@lists.sourceforge.net/msg03446.html.

   The following new subcommands of "ns_server" implement the
   dynamic mapping to connection pools:

     * ns_server ?-server /s/? ?-pool /p/? map ?-noinherit? ?/mapspec/?
       Map HTTP-method and path (mapspec) to a certain pool, or list
       mappings from a pool (when no mapspec is given)

     * ns_server ?-server /s/? mapped ?-exact? ?-noinherit? /mapspec/
       Obtain the pool for a mapspec (HTTP method and path)

     * ns_server ?-server /s/? ?-pool /p/? unmap ?-noinherit? /mapspec/
       Undo previous mapping


 - New commands to obtain network driver information:

     * ns_driver info
       Return per driver detailed configuration information (name of
       module, type of driver, associated server, configured location,
       protocol, address, sendwait recvwait, and extraheaders)

     * ns_driver names
       Return a list of the names of the loaded driver modules.

     * ns_driver threads
       Return a list of the names of the driver threads

     * ns_driver stats
       Return for every driver thread the name of the driver module,
       the number of received requests, the number of spooled
       requests, the partial requests (received via multiple receive
       operations), and the number of errors.



 - Obtain detailed timing results from currently running request

     * ns_conn partialtimes

       Returns detailed timing snapshot about the current
       requests. The result is a dict containing the keys
       "accepttime", "queuetime", "filtertime", and "runtime" (similar
       to the per-pool timing statistics in "ns_server stats")

 - Added debug severity "Debug(nsproxy)" for separate debugging of nsproxy.


Performance Improvements:

 - Move JoinConnThread() out of lock to reduce locking duration and to
   improve scalability.


Bug Fixes:

 - Better error behavior, when prebind fails.

 - Fixed underspecified config file (simple-config does not set
   address, fallback to NS_IP_UNSPECIFIED.

 - Make sure that URLs produced by urlspace's walk callbacks are
   proper list elements.

 - Make startup more robust, when called with invalid arguments.

 - nsproxy:
     * Don't reset timeout for reaper when slaves already expired
     * Improve debug messages

 - Improve forward compatibility to forthcoming Tcl 8.7 (fixed bug in
   Tcl's Memory allocator; Zoran).

 - configure: Align behavior when "--with-openssl" is specified
   without arguments vs. when it is not specified (--with-openssl is
   activated per default). Previously, pkg-config was only looked at
   when "--with-openssl" was specified.


Documentation improvements:

 - Improved sample config files
    * added new config parameters
    * document parameter "listenbacklog"
    * make simple-config working with default installed tree (activate
      .adp parsing)

 - Improved inline documentation about usage of
   Tcl_FindExecutable(argv[0]) (before fork vs. after fork)

 - Improved/new documentation pages of
    * admin-maintenance
    * ns_cgi
    * ns_conn
    * ns_connchan
    * ns_driver
    * ns_filestat
    * ns_http
    * ns_httpopen
    * ns_itcl
    * ns_parseargs
    * ns_register
    * ns_sendmail
    * ns_server
    * nssock
    * nsssl
    * nsv

  - more consistent capitalization:
    * use Tcl instead of TCL
    * use HTTP (or HTTPS) instead of http (or https).


C API Changes:

 - Additional argument for reuseport for Ns_SockBind(),
   Ns_DriverListenProc(), Ns_SockListenEx(), Ns_SockBindUdp(), and
   Ns_SockListenUdp().


Configuration Changes:
 - New parameter for drivers (e.g. nssock)

   * Boolean Parameter "reuseport": When the parameter is set and
     SO_REUSEPORT is supported by the os, NaviServer will allow
     multiple listen operations on the same port (default: false)

   * Integer Parameter "driverthreads": set to a value > 1 when
     multiple driver threads should be used (default: 1). When
     multiple driver threads are configured, parameter "reuseport" is
     automatically set to "true".

 - New Boolean parameter "mutexlocktrace" for section "ns/parameters":

   When this parameter is set to true, timing of long mutex calls are
   printed to stderr.

 - Improve configurability: Allow to pass alternative implementation
   of CPPCHECK to "make"


Command Line Changes:

 - Value provided to prebind option (-b) can be extended by a suffix
   "#n", where n is the number of pre-bound sockets (when e.g. multiple
   driver threads are used on privileged ports)


Code Changes:

 - Extended regression tests
    * ns_conn.test
    * ns_driver.test
    * ns_server.test
    * ns_adp_compress.test (fixed compatibility with lib version >
      1.2.8, which leads to different encoding)

 - Driver reform: make distinction explicit between driver type
   (e.g. "nssock"), driver name (e.g. "nssock1"), and driver thread
   name (e.g. "nssock1:1")

 - Moved definition of type "bool" from ns.h to nsthread.h to make
   boolean types as well available in nsthread implementation.

  - Improve compilation under windows:
     * don't pass "const char*" as member dest of Ns_ObjvSpec
     * add compatibility type "suseconds_t" for windows
     * define NS_NAVISERVER for windows (no configure script)
     * move conditional definition of P_tmpdir after the .h files are
       loaded
     * fix type in macro PTR2UINT in windows code

 - Further Tcl cleanup
   * Replaced remaining Tcl_CmdProcs into Tcl_ObjCmdProcs
   * Reduced usage of Tcl_AppendResult()

 - Don't mess around with FD_SETSIZE
 - Don't use implementation defined NULL as last argument of variadic functions
 - Reduced size of huge switch statements
 - Reduced variable scopes
 - Reduce number of return statements before end of function
 - Added const declarations
 - Use "unsigned short" consistently for ports
 - Align argument names in prototypes and function definitions
 - Silenced static checker


Modules:

 - nsdhcpd, nsdns, nsldapd, nsradiusd, nssip, nssmtpd, nssnmp,
   nssyslogd, nstftpd, and nsudp: Aligned function definitions with
   ns.h due to changes in

       Ns_SockListenUdp()
       Ns_SockListenEx()

   Note: Not all of these drivers are aligned yet with IPv6 interfaces.

 - nssyslogd: Added support for IPv6.

 - nsstats:
    * Added statistics for driver usage
    * Added Page for showing URLs mapped to connection threads pools
    * Added information about driver threads


**********************************************************************
# NaviServer 4.99.14, released 2016-11-18
**********************************************************************

 86 files changed, 2655 insertions(+), 1451 deletions(-)

New Features:

  * Added statistics for "trace times": i.e. the time spent in a
    connection thread after the main request was executed, for running
    post filters, server traces (e.g. writing access.log) and
    cleanups.  The statistic results are included in [ns_server
    stats].

  * Improved compatibility with FreeBSD and OminOS (Solaris).

  * Added module "revproxy" for implementing a reverse proxy based
    on ns_connchan (working as well for proxying WebSockets).


Performance Improvements:

  * Added new config flag "concurrentinterpcreate" to "ns/parameters"
    to allow optionally concurrent creations of Tcl interpreters.
    Concurrent creations of Tcl interpreters were a problem with Tcl
    8.5, but seems to work with Tcl 8.6. Per default, this feature is
    turned off.

  * Don't update interp in "ns_ictl cleanup", when no defer callbacks
    were executed.


Bug Fixes:

  * ns_connchan improvements:
    - Handle potential race condition between ns_connchan and socket
      callbacks during shutdown
    - Make sure, channel is writable before we are writing to it
    - Add support for partial write operations ("ns_connchan write"
      and "ns_connchan open")
    - Provide more detailed error messages
    - Allow callback changes without invoking socket-shutdown
      machinery

  * Make sure, the tests are running with expected locale and
    encoding (fixed a problem on FreeBSD)

  * Fix bug #77 (potential crash during ns_mktemp, strdup()
    vs. ns_strdup(), introduced in 4.99.13, reported by
    Patrick Heissenberger)

  * Collect statistics before traces are run (i.e. before
    access.log is written); this fixes a bug reported by
    David Osborne.

  * In HTTP client requests, don't start URLs with "//" under certain
    conditions

  * Keep internally convention that stored request lines do not end
    with crlf to avoid unneeded tests

  * Don't "roll away" log file from stderr, when nsd was started with
    "-c" or "-f" flags

  * Don't complain about uncorking, when user has already closed the
    connection

  * Make windows variant of ns_mkstemp() more compatible with unix/mac
    (remove _O_TEMPORARY flag)

  * Use datatype "int" for parameters passed with Ns_ObjvBool (rather
    than bool, which causes invalid values on gcc 4.8.4 (Ubuntu
    4.8.4-2ubuntu1~14.04.3))

  * Fix several bugs in keylist


Documentation improvements:

  * doc/src/naviserver/ns_connchan.man:
    - Added documentation for "ns_connchan open"
    - Clarified format in which timeouts can be specified
    - document new flags

  * doc/src/manual/admin-tuning.man:
   - Added documentation of "ns/parameter" option "concurrentinterpcreate"

  * doc/src/manual/admin-maintenance.man:
   - Added section with sample configuration for systemd

  * doc/src/naviserver/ns_mktemp.man:
    - Improved function, explain deprecation state of c-library function,

  * General overhaul of the contrib/example scripts
    contrib/examples/index.adp, contrib/examples/upload.tcl,
    contrib/examples/writer.tcl

  * Various small documentation improvements.

  * Improved sample config files.


Tcl API Changes:
  * ns_connchan:
    Added flag "-version" to "ns_connchan open" to specify
    HTTP version (default 1.0)


Configuration Changes:
  * Improved output of "make help"

  * Don't throw error message, when doing an install from a Bitbucket
    checkout and no documentation was generated locally.

Command Line Changes:
  * improve usefulness of "nsd -c": in case the environment variable
    NAVISERVER is not set, and bin/init.tcl is not found under the
    running binary, fall-back to the configured install directory as
    "home".


Code Changes:
 * Extended regression test
 * Keylists:
   - Added new testset for keylists
   - fixed several bugs
   - use naviserver memory management
   - prefer Tcl_Objs over string based interface

 * Improved source code documentation

 * Turn ns_tmpnam into a proc and get rid of call to deprecated C
   library function tmpnam()

 * Added preprocessor variable NS_NAVISERVER to point to the
   configured install directory (can be used as last resort to find
   configuration data when started e.g. with "nsd -c").

 * C-Code cleanup:
   * Improved type cleanness on gcc 4.8.4 (Ubuntu) and
     under gcc7.

   * Aligned function prototype with definition
     (Ns_DbInterpretSqlFile(), Ns_ThreadCreate(),
     Ns_ThreadStackSize(), caused complaints under Solaris)

   * Introduce macros for IPv6 support under Solaris, since
     it does not define s6_addr16 members)

   * don't use implementation defined NULL as last argument of
     variadic function Ns_ConfigGetPath(), Ns_DStringVarAppend(),
     Ns_HomePath(), Ns_MakePath(), Ns_TclEvalCallback()

   * Reduced number of return statement before end of function.
   * Reduced number of gotos.
   * Reduced variable scopes.

Modules:
   * revproxy:
     New Tcl module based on ns_connchan to implement
     a reverse proxy (works as well with tuneling WebSockets).

   * nsexample, nsphp:
     Aligned function definitions with ns.h to improve
     cleanness of compilation


**********************************************************************
# NaviServer 4.99.13, released 2016-10-15
**********************************************************************

 143 files changed, 3051 insertions(+), 2091 deletions(-)

New Features:
  - New Tcl functions:

      * ns_parseurl /url/
        Parse the provided URL into its parts and
        returns these in the form of a Tcl dict. The function supports
        IP-literal notation as specified in RFC 3986.

      * ns_absoluteurl /incompleteurl/ /baseurl/
        Construct a completed URL from a incomplete (e.g. relative)
        URL by taking as many parts as possible from the provided base
        URL.

  - ns_striphtml: The function honors now numeric entities between 33
    and 255 instead of ignoring it.

  - New configure option for error.log: "logrollfmt", which can be
    specified in (section ns/parameters).  This option has the same
    interpretation as already provided for access log and provides
    timestamp based log file naming. This option can reduce back-up
    demands for large error.logs significantly (since the names are
    stable) and increases the orthogonality of options (in respect to
    access.logs).

  - Ns_ParseUrl(): add support for protocol agnostic URLs (starting
    with two slashes as defined in RFC 3986).

  - ns_deletecookie: mark deleted cookie as non-scriptable to improve
    ratings on security scanners.


Bug Fixes:
 - Fix for [naviserver:bugs] #76: ns_configsections returned
   only one section (bug introduced in 4.99.12).

 - Fix URL parser in Ns_ParseUrl(), could return incorrect results
   when it received a URL in IP-literal notation (bug introduced in
   4.99.11).

 - Fix for potentially incorrect mime-types in fastpath, when static
   gzip is activated. The mime type was incorrectly set to
   application/gzip, when the static gzipped file was returned. This
   bug was introduced in 4.99.12, many thanks to David Osborne for
   reporting).

Documentation improvements:
  - Documenting new functions
  - Several small cleanups
  - Improved sample config files

C API Changes:
   - using unsigned int for ports
       Ns_SockListenUnix(), Ns_SockBindUnix()
   - using "long" for secs
       Ns_SockSetDeferAccept(), ns_poll(), Ns_DiffTime()
   - making argument types more precise
       NsPoll(), Ns_SockBinderListen(), Ns_GetNameForGid(), Ns_ThreadStackSize()

Code Changes:
 - Extended regression test
 - Improved source code documentation

 - C-Code cleanup:
   * Removed all implicit type-conversions, signed/unsigned comparisons
     as flagged by the following gcc/clang flags (ensure cleanness on 64-bit)
     -Wconversion -Wsign-conversion -Wfloat-conversion -Wsign-compare

   * Reduced number of return statement before end of function
   * Reduced variable scopes
   * added types for uid_t, gid_t if not defined

   * Remove calls to Tcl functions which are deprecated/ going to be
     deprecated by Tcl. Code can be compiled now with -DTCL_NO_DEPRECATED

   * Converted all remaining Tcl_CmdProc to Tcl_ObjCmdProc
        NsTclAdpStatsCmd    -> NsTclAdpStatsObjCmd
        NsTclCrashCmd       -> NsTclCrashObjCmd
        NsTclHrefsCmd       -> NsTclHrefsObjCmd
        NsTclLibraryCmd     -> NsTclLibraryObjCmd
        NsTclMkTempCmd      -> NsTclMkTempObjCmd
        NsTclParseHeaderCmd -> NsTclParseHeaderObjCmd
        NsTclQuoteHtmlCmd   -> NsTclQuoteHtmlObjCmd
        NsTclStripHtmlCmd   -> NsTclStripHtmlObjCmd

 - Tcl-Code
   * tcl/aolserver-openacs.tcl:
     Register delete trace to run nsf::finalize in a safe state (before
     any other c-based finalize handler are fired)
   * regression test: Replaced Tcl "eval" by expand operator



**********************************************************************
# NaviServer 4.99.12, released 2016-08-21
**********************************************************************

 195 files changed, 20265 insertions(+), 13421 deletions(-)

New Features:
  * OpenSSL support integrated with NaviServer core
    - ns_http can handle now http and https URLs
    - Added backward_compatibility stub for ns_ssl
    - Added configure switch --with-openssl?=path?
    - Previously, "nsssl" was kept as a separate module.

  * Improved crypto support (through OpenSSL)
    New commands:
      - ns_hmac
      - ns_md (generalization of ns_md5 and ns_sha1,
        but supports by default 14 different digest algorithms)
      - ns_hotp (one-time passwords as defined in RFC 4226)
      - ns_totp (time-based one-time passwords as defined in RFC 6238)

    StartTLS support (contributed by Constantin Șerban-Rădoi)
     - "ns_sendmail" is now able to connect to servers via StartTLS
        (requires the Tcl "tls" package, since ns_sendmail is
        implemented in Tcl)
      - Client and server support for StartTLS in the nssmtpd module.

  * New Command "ns_rlimit" to get/set various resource limits from
    the operating system. A typical use case for this command is to
    query or set e.g. the core size via the NaviServer startup file or
    to change it at runtime in a syntax independent of the naming
    and conventions in the various startup scripts (e.g. upstart,
    systemd, ...). This is e.g. useful when a core dump should be
    created from the running state (e.g. in combination with the
    "ns_crash" command).

  * Improvements for "ns_connchan":
     - Supports now client functionality via
          ns_connchan open ...
       (works for http:// and https:// URLs)
     - New subcommand "ns_connchan exists /channel/"
     - Added runtime switchable debug severity "Debug(connchan)"

Performance Improvements:

Bug Fixes:
  * Fix ns_set management of headers (which was broken since the
    introduction of the leftover management when requests are
    pipelined in 4.99.11). The problem was that the "static" ns_set for headers is
    was freed too early in the pipelined case.

  * Fix for a serious bug in cookie management which could lead to false
    positives in ns_getcookie:

      - Previous versions of NaviServer searched the "Cookie" and
        "Set-Cookie" header files for a string "NAME=" and returned
        the value provided after this string, when found.

      - However, the "Cookie" and "Set-Cookie" header fields have
        contents in a different a different syntax (see
        https://tools.ietf.org/html/rfc6265 section 4.1.1 vs. 4.2.1),
        such as e.g. Cookie: cookie1="value1"; cookie2="value2";
        style=null; ... Set-Cookie: cookie1="new- value"; Expires=Fri,
        01-Jan-2035 01:00:00 GMT; Path=/; HttpOnly

      - Therefore, searching in the "Cookie" header field e.g. for a
        cookie named "tyle" lead to a success as well as a search in
        "Set-Cookies" for e.g. a cookie named "Expires".

  * Improved handling of erroneous requests (some where treated as
    HTTP/0.9 requests before, leading to strange behavior/error
    messages).

  * Fix potential memory leak for "ns_mutex eval"

  * Long standing bug when exiting "make test" should be fixed by now.
    The problem was that the Tcl exit handler was kicking in when
    the end-of file was reached, interfering with the NaviServer
    shutdown steps.

  * Improved portability for *BSD systems and recent Windows
    build environments (e.g. Visual Studio 2015)


Documentation improvements:
  * New man pages for ns_hmac, hs_md, ns_hotp, ns_totp
  * Various man pages updated/improved
  * Improved sample config files


C API Changes:

  *  Introduction of Ns_ReturnCode: use an enumeration type instead of
     preprocessor based constants + int. The change revealed several
     places, where NS_OK/NS_ERROR and TCL_OK/TCL_ERROR were intermixed.

  * New functions

    - Ns_GetBinaryString() to obtain from a Tcl_Obj the binary
      representation if available, otherwise the string representation.

    - Ns_SetRecreate() which is a combination of a create and a move
      operation, but avoiding malloc operations on all keys/values.

    - Ns_DStringAppendTime() to ease uniform printing of
      Ns_Time structs into DStrings

    - Ns_SubcmdObjv(): New infrastructure support for commands with
      subcommands: instead of long switch statements with nested
      structures with often many returns, one can now register
      Tcl_ObjCmdProcs for subcommands in an Ns_SubCmdSpec structure.

    - New argv checkers Ns_ObjvUShort() and ObjvQueue()


Configuration Changes:
    - added configure switch --with-openssl?=path?


Code Changes:
  * Improved naming of Mutexes: much more mutexes are named now.

  * Code cleanup:
    - Modernized argv parsing by using Ns_ParseObjv() for
      many functions.
    - Introduced enumeration types Ns_ReturnCode
      and NsWriterStreamState
    - New macro INTCHAR to pass "char" values to library
    - Use "unsigned short" consistently for port numbers
      functions requiring "int" to avoid code smells
    - Use boolean types on more occasions
    - Use more often typedef-ed function definitions
    - Reduced number of multiple returns per function
    - Removed all calls to deprecated Tcl API Function
      Tcl_AppendElement()
    - Reduced calls to Tcl_AppendResult() and use explicit
      Tcl_Objs instead for results
    - Generation of error messages made more consistent
    - Removed useless calls to Ns_DStringFree() after Tcl_DStringResult()
    - Replaced deprecated atoll() by strtoll()
    - Reduced variable scopes
    - Added more const declarations
    - Don't use boolean values as arguments of comparison operators
    - Many large functions split into smaller units

  * Made testing more robust when IPv6 is available, but
    turned off in the kernel

  * NaviServer driver:
    - Added (clientInitProc, protocol and default port) to info record
    - Bumped driver version to 4

  * Ignore less soft error conditions, but report in the error.log


**********************************************************************
# NaviServer 4.99.11, released 2016-05-01
**********************************************************************

 Changes relative to 4.99.10:\
 156 files changed, 8613 insertions(+), 3142 deletions(-)

New Features:

  * IPv6 support: NaviServer works now with IPv6 and IPv4
    addresses.  It is e.g. possible to use "::" as address (to denote
    the unspecified address, roughly similar to 0.0.0.0 in IPv4) to
    accept any IPv6 or IPv4 address, when the OS supports IPv4-mapped
    addresses, or one can use arbitrary addresses. Note that one can
    as well load the driver for a server multiple times, once with an
    IPv6 and once with an IPv4 address.  Adding this feature required
    changes in the drivers, since earlier versions had IPv4 structures
    compiled in. As a consequence, also drivers for additional
    protocols have to be adjusted (for this release, the IPv6-adjusted
    modules are all modules of the naviserver core, plus nsssl, nsudp,
    nssmtpd, nsdns)

  * Added HTTP/1.1 pipelining support: Pipelining is a (not so often
    used) feature of HTTP/1.1 where multiple requests are sent on a
    persistent connection without waiting for the results of the first
    request. Recently more (esp. mobile) clients started to use
    pipelining. Previous versions of NaviServer handled just the first
    request of the pipeline and swallowed (ignored) later requests of
    the pipeline.

  * Added support for HTML5 file attribute "multiple": HTML5 allows
    for uploading multiple files under the same INPUT name. Previous
    version of NaviServer just accepted the first file with the given
    name.

  * Reduced memory consumption:

    - Improved support from upload handling of large input. When
      uploads larger than "maxupload" is spooled to a file, the
      results are available via [ns_conn contentfile] rather than
      [ns_conn content].  There might be many places in application
      programs, where this distinction might be relevant. The new
      version gets now form content via [ns_getform] from both
      sources, fixes potential encoding problems.  Similarly, the new
      function [ns_getcontent] returns the unparsed content either
      binary or encoded as file or as string. These new features makes
      it easier to use upload spooling to avoid memory bloats.

    - Furthermore, (spooled) files can be sent from disk to some http
      server via ns_http (or ns_ssl) without the need to load the
      content first to memory by using the new parameter body_file)

  * Improved crypto-support: the new version supports SHA2 hashcodes
    (command ns_sha2) and keyed message authentications based on SHA2
    (command ns_hmac_sha2). The new version uses the C implementation
    of the crypto functions by Olivier Gay <olivier.gay@a3.epfl.ch>.

  * Reduced memory consumption: avoid memory bloat on uploads and in
    HTTP client operations with large contents (esp. useful for
    contents >1GB).  ns_getform the new ns_getcontent work now on
    spooled and in-memory content in a uniform manner.

  * Improved debugging support: new severity "Debug(request)" can be
    used follow life-time of a request (useful especially for
    inspecting concurrency of long-running requests).


Bug Fixes:

 - Fixed potential lockup, when bind operation fails,
   e.g. when server is already running (old bug)

 - Keep query parameter after directory induced redirect in fastpath
   (bug report of David Osborne in the NaviServer list)

 - Don't swallow erroneous HTTP requests: previously, error replies
   generated from the driver (e.g. 400 invalid request) were
   not logged at all (neither in the access.log or in the error.log).
   This is due to the nature, how the nslog modules works. Now
   such conditions are reported in the error.log.

 - Made HTTP-request line parser more precise. Previously
   many invalid requests were treated as HTTP/0.9 requests leading
   to strange error messages.

 - Provided more (and more detailed) error messages to ease debugging.

 - Improved validity of HTML error messages generated by NaviServer

 - Resurrected handling of non-HTTP drivers (based on
   drvPtr->requestProc) such as nssmtpd.

 - Apply url-encoded form parsing only when content is
   www-form-urlencoded.  Previously, it was attempted on every content
   which might lead to unexpected results.

Documentation improvements:

 - Align style and logo of default web server configuration with style
   of man pages
 - Improved validity of HTML man pages
 - Fixed documentation bug on ns_cookie
 - Improved documentation of configure parameters
 - various more man pages updated

Tcl API Changes:

  - new function: [ns_info ipv6] obtains information whether the binary
    supports IPv6 or not

  - As a consequence of "multiple file" support (see above) the
    following functions return for the specified name potentially a
    list of values

        [ns_conn fileoffset $name]
        [ns_conn filelength $name]
        [ns_conn fileheaders $name]

    and the ns_set returned by [ns_getform] will contain multiple
    entries for the file (and $name.tmpfile and $name.content-type).

  - new commands:
      * ns_sha2 ?-length ...? data
      * ns_hmac_sha2 ?-length ...? key message
      * ns_getcontent (obtain body of request either from memory
        of from spoolfile without memory bloat on huge files)

  - new option "-body_file" for ns_http and ns_ssl. By using this
    parameter one can send huge files without memory bloat
    (i.e. loading the full file into memory). The function is more or
    less the counterpart to the spoolfile for uploads when the content
    is larger than maxupload.

  - ns_getform processes content from [ns_conn content] or
    [ns_conn contentfile] (whatever is available).

  - interface change:
      * old interface of ns_sendmail based on positional arguments is deprecated
      * new interface of ns_sendmail is
          ns_sendmail ?-to ...?  ?-from ...? ?-subject ...? ?-body ...? \
                      ?-headers ...? ?-bcc ...? ?-cc ...?

C API Changes:
  - New functions:

    * Ns_HttpParseHost(): parses host and port number from a string.
      Reason: IPv4 address conventions use simply a colon for
      separating host and port, but IPv6 address contain as well
      various colons. The new function supports IP-literal notation
      according to RFC 3986 section 3.2.2 (IP address between square
      brackets), which has to be used as well for IPv6.

    * Similarly, the new function Ns_HttpLocationString() to unifies
      now generation of host and location strings

    * New IP version agnostic functions for manipulating sockets,
      addresses and ports:
        Ns_LogSockaddr(), Ns_SockaddrGetPort(), Ns_SockaddrGetSockLen(),
        Ns_SockaddrMask(), Ns_SockaddrMaskBits(), Ns_SockaddrSetPort(),
        Ns_SockaddrSameIP(), ns_inet_ntop(), ns_inet_pton()

    * New function Ns_ConnReturnInvalidMethod() to report that the provided
      method is invalid (was returning "not found" before)

    * New function Ns_DStringAppendPrintable() to append a string which might
      contain non-printable characters in a printable fashion to a DString
      (useful for e.g. debugging)

    * Ns_Stat() is the former function FastStat() from fastpath made
      reusable in other modules.

  - Changed C-API functions (incompatible with earlier versions):
    * The following function accept now generic (version agnostic) sockaddr:
      Ns_BindSock(), Ns_ConnSetPeer(), Ns_GetSockAddr(),
      Ns_SockBind(), Ns_SockBindUdp()
    * Ns_CtxString() renamed to Ns_HexString() to make its intention
      more clear and added a parameter to control lower and uppercase


Configuration Changes:
  * New configure flag --disable-ipv6 to build NaviServer just with IPv4
    support, even when IPv6 support is available.
  * Updated sample config files for IPv6
  * Added makefile target: "lldb-sample" lets one running nsd with
    the sample config file "nsd-config.tcl" under lldb

Command Line Changes:
  * Extended prebind options to work with IPv6 addresses

Code Changes:

  * All built-in MIME types are updated and completed with the IANA
    media type definitions. Warning: This change might return now
    different results from ns_guesstype unless the mime type is
    specified in the config file.

  * Improve reusability: The new version exports the low-level I/O functions
    of nssock to make it reusable in other driver modules. The following
    functions are now exported to a library:
        Ns_DriverSockAccept(), Ns_DriverSockRecv(), Ns_DriverSockSend(),
        Ns_DriverSockClose()

  * Code cleanup:
    - used clean approach to obtain hex string from function pointer
    - use boolean types on more occasions
    - use more often typedef-ed function definitions
    - make NS_TCL_SET_STATIC and NS_TCL_SET_DYNAMIC an enum
      (Ns_TclSetType), since the values are mutual exclusive

  * Regression tests
    - extended test (we have now 1084 test cases)
    - remove deprecated calls

**********************************************************************
# NaviServer 4.99.10, released 2016-02-16
**********************************************************************

 Changes relative to 4.99.9:\
 32 files changed, 404 insertions(+), 123 deletions(-)

Bug Fixes:
- fix potential race condition for configure value "connsperthread"
- fix conflicting prototypes in nsdbpg (on some compilers)

Documentation improvements:
 * add list of deprecated tcl-commands to documentation
 * fix spelling errors

Code Changes:
 * added log entries, when deprecated tcl-commands are called
 * remove obsolete .cvsignore files from repo
 * use SCNd64 instead of PRId64 for scanning numbers
 * further cleanup of the compatibility layer of the PRI*PTR macros
 * add parallel checks and inconclusive results to cppcheck options
 * use native bool definition when available
 * add target to makefile for testing under lldb
 * further code cleanup

Important changes in modules:
 * nsdbpg: fix conflicting prototype
 * nsssl: don't crash when fetching obtaining DH parameters from pem file fails


**********************************************************************
# NaviServer 4.99.9, released 2016-01-11
**********************************************************************

 Changes relative to 4.99.8:\
 146 files changed, 5595 insertions(+), 4389 deletions(-)

New Features:

  * New command "ns_urlspace": this command allows one to attach and
    retrieve arbitrary data to URLs in a hierarchical manner form the
    Tcl level. The command allows e.g.  to write ns-perm like access
    control in Tcl without much hassle.

       ns_urlspace set ?-id i? ?-key k? ?-noinherit? /url/ string
       ns_urlspace get ?-exact? ?-id i? ?-key k? ?-noinherit? /url/
       ns_urlspace list
       ns_urlspace new
       ns_urlspace unset ?-id i? ?-key k? ?-noinherit? ?-recurse? /url/

  * Added ability to optionally minify css and js files on the fly
    when gzipped content is requested. This is an extension of the
    gzip_static/gzip_refresh feature (for details see "fastpath" section
    in "ns_return" man page.

  * New statistics from nsdb interface: "ns_db stats" returns
    number and time of handle and SQL operations (can be used
    in connection with e.g. munin for monitoring db health)

  * Added ability to pass env to ns_proxy (for details see
    man page of ns_proxy)

  * Added ability to keep "Host:" header in http client requests
    (for details, see man page of ns_http)

  * Improved logging support:

    - Added log colorization based on ANSI color codes. This feature
      makes it easier to spot error and warning in the error log
      file. Log colorization is turned on via configuration parameter
      "logcolorize" in the "ns/parameters" section in the NaviServer
      config file. Fine-tuning is possible via "logprefixcolor",
      "logprefixintensity" and per severity via

          ns_logctl severity severity-level ?-color color? \
             ?-intensity intensity? ?bool?

      When viewing a colorized error.log with less, use "less -r".

    - Added ability to log selectively SQL statements depending on
      pool and duration of the SQL command (configuration parameter
      "logMinDuration" for per-pool configuration sections,
      new command "ns_db logminduration ...").

    - Provide context in error log entries, when Tcl eval raises
      an error (this allows better distinction from where the
      exception was raised)

    - Added TCP_FASTOPEN support for macOS 10.11

Bug Fixes:
  * the urlspace code now can be compiled with and without
    __URLSPACE_OPTIMIZE__. The performance difference is
    probably for most application little.
  * fix "floating-point" format for Ns_ObjvTime():
    1.05 was interpreted as 1.5 before
  * fix binary handling and content-type in http client
    requests (e.g. for -body in ns_http command)
  * fix bad interaction between chunked encoding and gzipped
    content (when closing gzip stream)
  * Added config option for disabling directorylisting
    (fastpath config option "directorylisting none")
  * fix quoted entries in access log, when quotes are contained
    in the content
  * Don't use TCP_CORK on UDP sockets
  * Ensure list nature of errorCode is preserved in proxy calls
  * Remove potential xss attack (mostly false positives) on error
    messages that are directly generated from user strings by NaviServer
  * Improved "signal lost" handling (timeout happens, but connPtr is
    provided). On some sites the previous approach was leading to a
    state stuck in a while in the error state.
  * Fixed off-by-one error in ns_server.  NsTclServerObjCmd was
    incorrectly checking argc after parsing options. As a result,
    "ns_server -pool {}" (pool given, no subcommand) would segfault.


Documentation improvements:
  * fix obsolete documentation for ns_register_proc
  * new man page for "ns_urlspace"
  * improve documentation for main-features, ns_cache, ns_connchan,
    ns_db, ns_http, ns_job, ns_log, ns_normalizepath, ns_proxy,
    ns_register, ns_return, ns_sleep, ns_time, nsv,
  * include logo of generated html docs via css to ease Debian
    packaging (silence lintian)


Tcl API Changes:
  * improve compatibility of ns_eval with Tcl's eval.
  * new API functions
    - ns_urlspace set|get|list|new|unset ...
    - ns_logctl severity severity-level ?-color color? ?-intensity intensity? ?bool?
    - ns_db logminduration ...
    - ns_db stats
    - ns_proxy config ... -env ns-set ...
    - ns_http queue .... -keep_host_header


C API Changes:
  * Added Ns_GetTimeFromString: provide API callable from config file to
    convert strings to ns_time (supporting "sec:usec" and "sec.fraction"
    formats)
  * Mark broken and unused function Ns_UrlSpecificGetFast() as deprecated
  * Added Ns_(No)CloseOnExec implementation for Win32
  * Added Ns_SetIUpdate()
  * Ns_Cancel(), Ns_Pause(), Ns_Resume() return "bool" instead of "int"


Incompatible API Changes:
  * Potential incompatibility: "ns_eval" behaves now closer to
    Tcl "eval" (e.g. allows one to define procs with comments)


Configuration Changes:
  * Improved sample configuration for OpenACS, sample-config
    and nsssl
  * Added cppcheck target to Makefile.module


Code Changes:
  * Updated list of known HTTP status codes
  * Code cleanup:
    - use real boolean type when C99 is available
      (necessary for modules implemented in C++)
    - add const declarations
    - reduce implicit signed/unsigned conversions
    - reduce variable scopes
    - make code more uniform
    - better handling of nonnull asserts
      (don't raise warnings for these cases
       for most-recent gcc6 versions, when -pedantic is used)
    - prefer single returns from functions when possible
    - use NaviServer argv passing Ns_ParseObjv() on more
      occasions
    - replaced obsolete function 'asctime' by strftime
    - added fallback for definition of L_tmpnam, since the fallback
      from Tcl was removed on 2015-07-15
    - various changes for further silencing of static checkers
      (cppcheck and clang static checker)
 * Extended regression tests


Important changes in modules:
 * nsdbpg: fixes for "ns_pg blob*"
 * nsstats: added db-pool statistics, improved formatting
 * nsssl:
   - improved binary handling for "-body" (client procs),
   - ability to keep "Host:" header field
 * nsdbpg, nssmtpd, nsdns, nssnmp, nsudp, nsphp,nsdhcpd, nsssl, nsdbi:
   - code cleanup
 * changes in modules:
    13 files changed, 116 insertions(+), 856 deletions(-)


**********************************************************************
# NaviServer 4.99.8, released 2015-04-13
**********************************************************************

 Changes relative to 4.99.7:\
 55 files changed, 1088 insertions(+), 527 deletions(-)

New Features:
  * ns_md5, ns_sha1: added binary support
    When binary data is passed to this function, use
    Tcl byte-array operations instead of string operations
  * Added ability to debug configuration of nscgi via
    "ns_logctl severity Debug(cgi) on"
  * Added config parameter "compresspreinit": Setting this parameter
    to true (default is false) will cause the compression stream
    buffers to be allocated and initialized at server startup.
    Without it, they will be allocated and initialized as needed.  This
    change drops the initial memory footprint of a server with a
    default config significantly.

Bug Fixes:
  * Fixed bug reported by Wolfgang Winkler, when " ns_urldecode --" was
    called (switched to regular argv parser)
  * Fixed bug, when "ns_conn content" was called without content
    potential race conditions on thread exits
  * Fixed potential race conditions on thread exits
  * ns_md5: Code generation was broken
    (probably since a long time, due to a mix up of somewhat tricky casts)
  * Fixed warning in interaction between TCP_CORK and nsssl
  * Fixed bug, where one thread frees a nsv-array, but an internal
    representation of a Tcl_Obj for this array was still active in
    another thread
  * Fixed bug where ns_imgsize returned an error where it should return
    success and width and height returned as 0 (according to documentation)
  * Avoid potential access of string past null character
  * Fixed a bug with in https client commands (ns_ssl) when paths and parameters
    are passed.
  * Fixed nsphp compilation (and "make php").
    Many thanks to Branden Graves for feedback and testing.

Documentation improvements:
  * Added documentation for ns_md5
  * Improved documentation for ns_img commands
  * Improved documentation for nscgi

Configuration Changes:
  * Improved sample configuration for OpenACS and nsssl
  * Improved Makefiles (reduce redundancy for CFLAGS)
  * Improved rpath handling in configure.ac for Linux distros,
    where TCL_CC_SEARCH_FLAGS and TCL_LD_SEARCH_FLAGS are set
    empty, like e.g.Debian

Code Changes:
  * Extended Regression Test:
    - Added test set for ns_md5, compared results with other implementations
    - Added binary regression test for ns_md5 and ns_sha1
    - Added test set for ns_md5
    - Improved robustness of tests for ns_parseargs
    - Added tests for "ns_urldecode --"
    - Added test set infrastructure (nstest::https, server setup) and
      test cases for nsssl
    - Added test set for ns_img* commands
    - Number of regression tests passed 1000

  * Reduced implicit type conversions and other minor code cleanups
  * Protect against potential buffer overruns


**********************************************************************
# NaviServer 4.99.7, released 2015-02-23
**********************************************************************

 Changes relative to 4.99.6:\
 216 files changed, 20967 insertions(+), 13287 deletions(-)

New Features:

  * Added Interface to NaviServer to read/write directly
    via driver routines. The new command "ns_connchan"
    provides a higher level alternative to the idiom
    "ns_conn channel" + Tcl-commands. The new command
    uses the internal socketcallback infrastructure and allows one to

      - detach the currently open connection channel from a
        connection thread, to
      - read/write/close the channel from other threads, and to
      - query the states to then currently detached channels
        (similar to "ns_writer list")

    By accessing the driver infrastructure, "ns_connchan" makes it
    possible to read/write from/to SSL/TLS channels. The new command
    makes it easy e.g.  to implement WebSockets over SSL/TLS
    (ws://... and wss://...) which is not possible with the
    pre-existing infrastructure.

    Summary of Advantages:
      * use the same interface for http and https (and other drivers)
      * no (potential) problems with select() in Tcl when using
        many (>1024) file descriptors
      * less potential problems with Tcl-Sockets (buffering, translations)
      * lower resource consumption

    Implemented interface:
       ns_connchan detach
       ns_connchan close channel
       ns_connchan list ?-server server?
       ns_connchan callback ?-timeout s? ?-receivetimeout s? ?-sendtimeout s? channel command when
       ns_connchan read channel
       ns_connchan write channel string

  * Improved ns_log handling
    - New subcommand [ns_log stats] returns the statistics
      from calls to ns_log by severity-level. This allows
      to write monitoring tools to provide rough overviews
      at which time at which server what kind of
      servers/warnings/... were produced

    - Allow to modify logging of SQL statements via
         ns_logctl severity Debug(sql) on
      at runtime

    - Add debugging severity for tasks "Debug(task)"

  * Added ability to load a driver module without listening on a
    port: This is useful in cases, where the driver registers
    client commands (such as nssock or nsssl) and only these
    are wanted. Loading the driver without listening can be
    achieved by specifying "0" for the port.

  * Improved support for windows compilation with native compilers
    for 32 and 64 bit (Many thanks to Andreas Piskorski)


Performance Improvements:
  - Added more compiler hints likely/unlikely
  - Made Ns_Encrypt threadsafe under Linux (reduce mutex)
  - Use getpwnam_r, getpwuid_r, getgrnam_r, and getgrgid_r instead of
    their thread-unsafe counterparts. This change allow these functions
    to run without locking.
  - Reduced size of compressed requests in several situations (empty io_vecs)


Bug Fixes:
  * Fixed encoding in [ns_conn content]
  * Fixed incorrect result of "ns_conn protocol" (returned empty)
  * Fixed crash when a thread was created with
    "ns_thread begindetached" and an error occurred
    during startup
  * Fixed memory management for TclThread by moving TclThreadArg into
    thread local storage
  * Fixed race condition in TLS cleanup
  * Fixed bug in argument parsing of "ns_cond"
  * Fixed setting of private/shared in ns_module
  * Fixed bug with "ns_adp_ctl stream on"
  * Moved network module filtering to the front to avoid double loading
    of Tcl modules (many thanks to William Scott Jordan for the fix)
  * ns_http:
    - Fixed trailing slashes in some URLs
    - Fixed possible race condition when time gap between "ns_http queue"
      and "ns_http wait" is larger
  * Minor fixes in nscgi
  * Windows fixes
    - Fixed weird bugs when Tcl-functions are called during
      load of .dll files (showed up as hanging/crashing functions
      returning time from Tcl)
    - Fixed Ns_NormalizePath() for //foo/bar paths on Win32 (bug #1162890)
    - Use distinct bit-patterns for signal detection under windows.
    - Fixed array unset bug
  * Fixed a potential race condition in writer threads
  * [ns_perm delperm]: Fixed ignoring of argument "-noinherit"
  * Fixed reply headers in HEAD requests


Documentation improvements:
  - Improved typesetting, wording
  - Removed more obsolete content (e.g. concerning CVS, old dummy parameters)
  - Use examples from existing code basis
  - Improved comment density in source code
  - Documented missing subcommands, such as "ns_time format"


Tcl API Changes:
  * Marked "ns_geturl" as deprecated, use ns_http instead
  * Marked redundant names of subcommands in "ns_thread" as deprecated
    - ns_thread begin -> ns_thread create
    - ns_thread getid -> ns_thread id
    - ns_thread join -> ns_thread wait
    - ns_thread get -> ns_thread handle
  * Allow time interval of "-timeout" for "ns_db gethandle" to be
    specified with second factions (in the usual "ns_time" format)


C API Changes:
  - [ns_conn content]: new flag "-binary" to return always the raw bytes
  - [ns_thread begin|begindetached]: added flag "-name" for naming
    thread explicit


Configuration Changes:
  - Updated Makefiles as recommended in documentation


Code Changes:

  * Many of the changes are the result of a (sometimes over-picky)
    code-checkers on unix and windows systems, in particular pc-lint,
    cppcheck and the clang static checkers. Many thanks to
    Maurizio Martignano for setting up the testing framework
    based on SonarQube and for eagerly pull in updates.

  * Function prototypes and API definition
    - add missing function prototypes
    - removed occurrences of old-style prototypes (when functions are defined without arguments)
    - removed unneeded external references and symbols and unreferenced enumeration values
    - aligned argument names in function prototypes with function definitions
    - added non-null/returns non-null assertions for prototypes
    - added asserts to check non-null properties
    - added "const" when appropriate
    - added missing "static" declarations

  * Improved and more consistent macro definitions
    - use INT2PTR and PTR2INT consistently when converting between
      integers and pointers
    - use NS_TRUE/NS_FALSE instead of 1/0
    - use NS_INVALID_FD instead of -1
    - use NS_SOCKET and NS_INVALID_SOCKET instead of int/-1
    - use NS_INVALID_PID for invalid pids
    - change from usage of -1 or INVALID_SOCKET (windows predefined constant)
      to NS_INVALID_SOCKET due to confusions
    - use UNUSED consistently
    - character properties and conversions
       . new macro CHARTYPE for testing character properties
       . new macro CHARCONV for converting characters
    - added a new macros PTR2NSSOCK and NSSOCK2PTR in analogy to PTR2INT
      and INT2PTR to mask more win incompatibilities
    - prefer "const" over "CONST" unless in Tcl interface
    - improved consistency of variable and macro naming
    - put macro values into parenthesis

  * Improved general code quality
    - reduced variable scopes
    - remove cases of undefined C behavior
    - prefer leaving a switch statement via "break", and not via "return"
    - move assignments out of if-conditions
    - brace body of "if" statements and "for" loops
    - make ignoring of function results explicit
    - avoid shadowing of variable names
    - fix potentially uninitialized local and static variables

  * Used more precise and consistent types
    - prefer type "bool" over "int" when appropriate
    - use unsigned types for bit operations
    - prefer size_t, ssize_t, socklen_t, pid_t, nfds_t over int
    - use consistently uintptr_t for nextids
    - use enumerations instead of plain defines on some occasions
    - prefer boolean expression
    - reduce implicit conversions
      (signed/unsigned, signed constants, loss of precision, ...)
    - removed many cases of casts of complex expressions
    - reduce prohibited operations with plain (signed) chars
    - recast results of <<
    - standardize type definitions of objv in ObjCmds to the
      variant recommended by Tcl man pages

  * Improved C-standard compliance
    - silence "-pedantic" compilation with -stc=c99 under linux on most cases
    - avoid c90 identifiers starting with str[a-z], to[a-z], E[A-Z], _*
    - avoid c90 reserved identifier "signal", "free", "remove", "time"
    - added missing printf macros

  * Improved usage of c-library functions and OS abstraction
     - use arc4random() when available
     - use crypt_r() when available
     - prefer memcpy() over strncpy(), since it has in most cases the
       appropriate semantics and it is faster
    - new/fixed OS abstractions functions/macros:
       ns_lseek, ns_dup, ns_dup2, use ns_open, ns_close, ns_lseek, ns_dup,
       ns_dup2, ns_write, ns_read, ns_mkstemp

  * Removed potential crashes from buffer overflows
     - use memory bounded functions instead of potentially buffer
       overflowing functions
     - replace unsafe atof() by strtod()
     - replace unsafe atoi() by strtol()
     - replace call to deprecated function asctime() by a call to
       asctime_s()
     - remove hard-coded sizes of ip-addresses and replace it by NS_IPADDR_SIZE
     - don't hardcode sizes for string arrays

  * Use of modern-style argument parser Ns_ParseObjv() on several places
    instead of manual argv parsing
        ns_job interface, ns_truncate, ns_ftruncate,
        ns_addrbyhost, ns_hostbyaddr

  * Make mutex timings configurable via #define NS_NO_MUTEX_TIMING

  * Improved code formatting
    - add emacs editor hints to keep formatting conventions
    - prefer spaces over tabs

  * Extended regression test


Changes in Modules worth to be noted:

  * WebSocket:
    New module implementing a WebSocket interface.  This is a Tcl-only
    module defined with two sample applications (chat and a file
    watcher for e.g. error.log and access.log).  It support ws://
    (WebSocket over http) and wss:// (WebSocket over https).  For
    details and configuration, see the README file of the module.

  * nszlib:
    Added commands:

      ns_zlib deflate /data/
      ns_zlib inflate /data/

    which are compatible with the same-named php functions.
    [ns_zlib deflate ...] returns the raw compressed binary data.
    These functions are e.g. needed e.g. when implementing
    as sasl interface for shibboleth.

 * nsssl:
   - Ability to load the module without listening to socket by
     specifying 0 as port.  This is useful for e.g. just using the HTTPS
     client command ns_ssl.
   - Update configuration recommendations

 * nsoracle:
   Backport of the nsoracle driver from AOLserver to NaviServer with
   code cleanup.


**********************************************************************
# NaviServer 4.99.6, released 2014-06-29
**********************************************************************

 Changes relative to 4.99.5:\
 198 files changed, 4972 insertions(+), 2657 deletions(-)

New Features/Performance Improvements:

    * Added support for delivering static gzipped content
      via ns/fastpath.
      NaviServer allows now deliver gzipped content for static files
      in cases the client requests for this. The gzipped files
      are stored
      statically in the filesystem like the unzipped content. Therefore,
      the file delivery of gzipped content can be performed without
      runtime penalty. NaviServer compares the timestamps of the
      compressed and uncompressed content. If the time-stamp of the
      uncompressed content is changed, NaviServer refreshes the
      compressed content automatically.

      The static gzip delivery is controlled over the following
      configuration parameters:

        - parameter "gzip_static" for "ns/fastpath" (default false)

          Send the gzipped version of the file if available and the
          client accepts gzipped content. When a file path/foo.ext is
          requested, and there exists a file path/foo.ext.gz, and the
          timestamp of the gzipped file is equal or newer than the
          source file, use the gzipped file for delivery.

        - parameter "gzip_cmd" for "ns/fastpath" (default "")

          Command for zipping files in case the (static) gzipped
          version of the file is older than the source. The command is
          just used for re-gzipping outdated files, it does not
          actively compress files, which were previously not
          compressed (this would be wasteful for e.g. large temporary
          files, etc.). If this parameter is not defined, outdated
          gzipped files are ignored, and a warning is written to the
          error.log. Example setting: "/usr/bin/gzip -9".

        - parameter "gzip_refresh" (default false)

          When the parameter is set to true and the modification time
          of the compressed file is older than the modification time
          of the source then refresh the compressed file automatically
          with the command "::ns_gzipfile source target". When this
          parameter is not defined (or the refresh cmd fails),
          outdated gzip-ed files are ignored, a warning is written to
          the error.log and the content is delivered uncompressed.

      The content is never delivered gzipped on range requests.



    * Security improvements:

      - Prevent potential HTTP response splitting attack: all response
        header fields are sanitized to avoid injection of header file
        contents potentially leading to HTTP response splitting attacks.

      - Improved nsssl driver
        * provide forward secrecy and DH key exchange with precompiled
          defaults
        * support elliptic curve cryptography (ECDH)
        * deactivated SSLv2

      - By using parameter "extraheaders" (see below) in nsssl one can
        activate HTTP Strict Transport Security (HSTS) for nsssl (see
        https://bitbucket.org/naviserver/nsssl/)

      - The sample configuration of nsssl leads to a "A+" rating from
        SSL labs.


    * Mime-types overhaul:

      - NaviServer supports now the all mimetypes as defined via RFCs,
        W3C and IANA
      - Some incorrect mimetypes are fixed
      - scripted mimetype definitions produce warnings on overwriting
        of mimetypes and on useless definitions.


   * Modules update:

      - include nsdbi* in packaged module tar file
      - extended options in ns_dbi for dbi_rows
      - added compatibility to nsdns for new versions of DiG (9.10.*)
      - fixes for nsudp (HTTP over UDP), nsdbpg, nszlib,
        nssmtpd, nsstats


Bug Fixes:

    * Tcl argument list parser: The old implementation could lead to
      crashes when Tcl_Objs where shared and the internal validation
      of the internal representation failed.

      Tcl_GetIndexFromObj() validates internal representations based
      on the pointer of the base string table, which works only
      reliably with static string tables. Since command definitions
      contain non-static fields (which cannot be determined at compile
      time) NaviServer can't use static string tables, but uses
      stack-allocated string tables for command definitions. This can
      lead to mix-ups for shared Tcl_Objs (keeping base of string
      table and index) in case two string tables are at the same
      position on the stack. As a consequence, the internal
      representation with a potentially wrong index is reused,
      leading to potential crashes. Now. the caching is only allowed
      for non-shared Tcl_Objs.

    * Module loading: Previous versions of NaviServer loaded always
      "global modules" after per-server modules (and after blueprint
      generation).  If e.g. a database modules was loaded globally, it
      was not possible to refer to its defined command from the
      blueprint. Now, just the loading of network modules happens in
      the strict old order.

    * Ns_CacheUnsetValue() is now more robust against code, where
      freeProc calls an ns_cache operation (such as
      e.g. nsdbipg). Before that modification, double free operations
      were possible when the cache was pruned.

    * Make sure to initialize all members of Ns_DriverInitData to zero

    * sockcallback.c: fix size of reallocation unit (many thanks to
      Wolfgang Winkler for pointing this out)

    * tclmisc.c: fix incorrect type for allocation unit (sha context
      instead of md5 context)

    * Fix flag settings in ns_adp_parse

    * Fix clock ensemble oddity in blueprint (error message: Error:
      timezone ":Tcl/Localtime" not found; many thanks to
      David Osborne)

    * Save Tcl interpreter aliases and ensembles in blueprint (Many
      thanks to Jeff Rogers)

    * Fix generation of documentation: dtplite from tcllib 1.15 does
      not allow spaces in "titles" of manpages. Fix all manpages, such
      that build-doc works again.


Documentation improvements:

    * Doc page for ns_return: added section for describing
      fastpath configuration

    * Document that "ns_conn compress 0" can deactivate compression

    * Updated documentation of deprecated commands in the source

    * Fixed/updated/extended various man pages such as ns_tmpnam,
      ns_getform, ns_set

    * Removed obsolete commands from the documentation (ns_set with
      -persist, -shared, ns_share)


Tcl API Changes:

    * ns_setcookie, ns_getcookie ns_deletecookie:

      - ns_setcookie, ns_deletecookie: added flag "-replace" to
        replace already issued cookie requests in output headers; the
        same option is used in OpenACS.

      - ns_setcookie: added option "-discard" as specified in RFC 2965

      - ns_getcookie: added option ?-include_set_cookies bool? to
        search cookies being set as well (from output headers); the
        same option is used in OpenACS.

    * ns_http:

      - Added flags "-file /varName/" and "-spoolsize /int/" to
        "ns_http wait". If the content of the obtained file is larger
        or equal than spoolsize, it is spooled to temp file,
        and the name of the temp file is returned in the
        variable provided by "-file". These options make it
        possible to retrieve also large
        content (e.g. video files) via ns_http without bloating memory

      - Additional parameter "-decompress" for "ns_http wait" to
        compress the result on the fly (incrementally) in
        case it is content encoding is "gzip"

    * ns_time: add option "ns_time format" to print a time
      in the sec:usec format in secs in a decimal dot notation

    * Mark ns_tmpnam as deprecated since it uses a
      deprecated C-library function (use ns_mktemp instead)

    * Allow "ns_mktemp" to be called without template
      (makes migration from ns_tmpnam simpler)

    * Mark ns_connsendfp as deprecated (it was already
      documented as deprecated, superseded by ns_writefp)


C API Changes:
    None

Incompatible API Changes:
    None

Configuration Changes:

    * New parameter "extraheaders" to drivers (e.g. nssock,
      nsssl). This feature allows an admin to specify extra reply
      headers sent back on every request. By using this feature, one
      can activate for example HTTP Strict Transport Security (HSTS)
      for nsssl (see https://bitbucket.org/naviserver/nsssl/)

    * Update man pages and sample config files


Command Line Changes:
    None

Code Changes:
    * Added compatibility with OpenSolaris (e.g. OmniOS).

    * Code Cleanup
      - reduce variable scopes to improve locality
      - Get rid of CVS variables
      - make test for byte-array safe for changes introduced in
        Tcl 8.6 and back-ported to Tcl 8.5
        (see e.g. https://core.tcl-lang.org/tcl/info/91be696bf3)
      - defined new macro NS_GNUC_DEPRECATED_FOR() to be able to provide
        replacement hint and use it where appropriate
      - improve error message

    * Test environment:
      - nstest::http: added flag "-getmultiheaders" to return all
        header fields (multiset) with the specified name

    * Build environment:
      - use recommended autoconf constants quoting
      - deactivate AM_* macros (get rid of warnings), since
        these are not used by autogen.sh
      - replace obsolete macro AC_TRY_RUN, AC_TRY_LINK
      - use recent version of install-sh and tcl.m4
      - additional make target: cppcheck

   * Extended regression test

**********************************************************************
# NaviServer 4.99.5, released 2013-05-25
**********************************************************************

New Features:

    * New connection thread architecture:
      - Introduced connection thread queues for better control over
        connection threads and to reduce queuing operations for
        handing requests from the driver to the connection threads.

    * Support for improved TCP socket option handling
      (when supported by the OS);
       - use TCP_FASTOPEN (when deferaccept is configured)
       - Adding TCP option "nodelay" for nssock on operating
         systems that do not use this by default (such as Linux)
       - Use TCP_CORK to optimize TCP_PACKAGE size on machines where
         this is available.

    * Improved asynchronous request handling and log file writing to
      reduce latencies and improve robustness

       - Asynchronous HTML streaming via writer threads to reduce
         connection thread blocking time for slow delivery lines.
       - New asynchronous log file writer to write access.log
         and error.log without blocking - configurable

    * Better scalability by reducing busiest lock contention and
      finer lock granularity (see below).

    * Improved introspection commands:
      - Report more detailed timing information and request statistics
        via "ns_server ?-server s? ?-pool p? stats". The command
        returns accept-times, queue-times, filter-times and run-times
        per server and pool.
      - Report OS-level thread ID via "ns_info threads" when supported
        from the OS (currently just Linux). This information is used by
        nsstats.tcl to report e.g. system time and user time per thread.
      - New subcommand "ns_conn clientdata" to query or set client data
        (used e.g. in ns_writer list)
      - Added ns_fastpath_cache_stats to obtain usage info from the
        fastpath cache

    * Support for marking scripted and C-implemented Tcl-commands
      as deprecated.



Performance Improvements:

    * Server lock to pool lock in most cases
    * Lazy init of zlib (mostly reduction in memory consumption)
    * Allow delivery of mmapped files via writer without the need of copying content.
    * Introduce separate locks for waiting queue (wqueue) and thread queue
      (tqueue) per pool. In classical naviserver there is was a single poll lock
      (covering all pools) used. The change leads to a much finer lock
      granularity in improves scalability.
    * Added async disk writer to reduce request latencies due to filesystem latencies.
      Now used optionally for access log and error-log.
    * Use GetSection() instead of Ns_ConfigCreateSection() in ConfigGet().
      This is faster and removes the need for the most-frequently used mutex lock
      in naviserver, namely "nsd:conf".
    * Compiler optimizations for branch prediction - likely(),unlikely() macros.
    * Improved concurrency in writer threads by supporting asynchronous
      partial writes.


Bug Fixes:

    * Do not save variables of the top-level namespace into the blueprint.
      OpenACS had with this a problem, since the database handles are managed via
      global variables, which is solved by this modification.
    * ns_eval -sync syntax.
    * Fixed all known range request bugs from regression test.
    * Fix output for "ns_server active|queued|all"
    * ns_server stats and in ns_server connections to be per server.
    * Fix length computation in "ns_writer submitfile" when offset is specified
    * Fix thread safety of "nswriter list".
    * Simplified driver logic and fixed bad interaction with nsssl,
      which used nonblocking sockets, but declared itself as a non-async
      driver). Fixed potential bug for partial reads in header parsing
      (string comparison could read past available bytes, pick up values
      from previous requests).
    * Increase static buffer size to prevent SSL from stalling.
    * Fix a bug showing up with nsssl (a driver has no NS_DRIVER_ASYNC flag set),
      where pollin says that data is available, but the read returns no data
      and leads to a busy loop.
    * Fix bug in rolling access log when rollfmt is specified. Previously
      the log file was closed but not reopened, log data was lost.
    * Protect against a bug in Tcl, when several threads are created
      concurrently via Tcl_CreateInterp()


Documentation improvements:

    * Updated/completed/added documentation (ns_conn, ns_http and
      friends, ns_writer, ns_register, ns_register_op, ns_return, ...)

    * Remove man pages for non-existing commands and half written man
      pages.

    * Updated documentation in configuration files

    * Added sample configuration file for OpenACS


Tcl API Changes:

    * New and modified commands/subcommands:

      - nsv_get: added optional argument ?varName? to nsv_get to
        obtain compatibility with tsv::get in the Tcl thread
        library. This option allows an atomic test + get operation,
        avoiding unsafe nsv_exists following by nsv_get.

          nsv_get /array/ /key/ ?/varName/?

      - Obtain a value from the cache
        (similar to nsv_get)

          ns_cache_get /cache/ /key/ ?/varName/?

      - Write a notice to the error.log when this command
        is used

          ns_deprecated ?/alternative/? ?/explanation/?

      - Change server settings on the fly:

          ns_server ?-server /server/? ?-pool /p/? maxthreads ?/value/?
          ns_server ?-server /server/? ?-pool /p/? minthreads ?/value/?

      - The following commands can return now server-specific
        results, when "-server ..." is used:

          ns_server ?-server /server/? filters
          ns_server ?-server /server/? pagedir
          ns_server ?-server /server/? requestprocs
          ns_server ?-server /server/? tcllib
          ns_server ?-server /server/? traces
          ns_server ?-server /server/? url2file


      - The following commands can return now server-specific
        and pool-specific results:

          ns_server ?-server /server/? ?-pool p? active
          ns_server ?-server /server/? ?-pool p? all
          ns_server ?-server /server/? ?-pool p? queued
          ns_server ?-server /server/? ?-pool p? connections
          ns_server ?-server /server/? ?-pool p? maxthreads ?value?
          ns_server ?-server /server/? ?-pool p? minthreads ?value?
          ns_server ?-server /server/? ?-pool p? stats
          ns_server ?-server /server/? ?-pool p? threads
          ns_server ?-server /server/? ?-pool p? waiting

      - Return number of requests, number of spools and number of
        requests added to the waiting queue plus cumulative times to
        serve requests.

          ns_server ?-server /server/? ?-pool /p/? stats

      - Query for the current connection, whether
        the requester accepts zipped results

          ns_conn zipaccepted

      - Return for the current connection the
        connection pool

          ns_conn pool

      - Query or set for the current connection the client data.  The
        client data is provided by the application and is potentially
        passed to different threads and can be used to establish the
        context with the connection thread. For example, the writer
        thread outputs the client data when listing running connections
        (one can determine e.g. which user has initiated the delivery,
        etc.).

          ns_conn clientdata

      - Query or modify the size limit of files being delivered
        via the writer threads

          ns_writer size /driver/ ?/value/?

      - Query or modify the configuration parameter
        writerstreaming that controls streaming HTML
        output via writer threads

          ns_writer streaming /driver/ ?/value/?

      - Allow to restrict the output of "ns_writer list"
        to list only requests from a particular (virtual) server

          ns_writer list ?-server /server/?

      - The output of "ns_writer list" now contains the start time of
        the initiating request, the name of the thread, driver, the
        ip-address of the requester, the file descriptor, the
        remaining size and the bytes already sent, and the client data
        as provided via [ns_conn clientdata].

      - Determine the section in the configuration for a driver
        in the configuration file

          ns_driversection ?-driver /drv/? ?-server /server/?


    * Deprecated commands/subcommands:


      - ns_httpget, ns_httppost and ns_httpopen are deprecated (use
        ns_http instead)

      - "ns_info platform" is deprecated; use $::tcl_platform(platform) instead.
        "ns_info winnt" is deprecated; use $::tcl_platform(platform) instead.

      - ns_register_adptag is deprecated - use ns_adp_registerscript instead.

      - ns_adp_registertag is deprecated - use ns_adp_registeradp instead.

      - The following commands are deprecated

          ns_info filters
          ns_info pagedir
          ns_info pageroot
          ns_info requestprocs
          ns_info tcllib
          ns_info traces
          ns_info url2file

        and defined the following commands instead:

          ns_server ?-server /server/? filters
          ns_server ?-server /server/? pagedir
          ns_server ?-server /server/? requestprocs
          ns_server ?-server /server/? tcllib
          ns_server ?-server /server/? traces
          ns_server ?-server /server/? url2file

      - ns_server - passing pool as 2nd argument is deprecated.
        new option serverdir returns the base directory. Using
        instead the explicit options
          "ns_server ?-server /server/? serverdir"

      - "ns_server keepalive" is deprecated;
        use "ns_conn keepalive" instead


C API Changes:
    * Ns_OptionConverter: added Ns_OptionServer to convert string to
      existing server.  Extended option parser to allow options at the
      end of a command

    * New function NsWakeupDriver(); used in queue to signal
      conditions to the driver, when we might have to recreate
      threads.

    * New function NsWakeupConnThreads(ConnPool *poolPtr) to wake up
      every idle conn thread during shutdown.


Incompatible API Changes:
   * ns_setexpires takes single argument for seconds to calculate
     Expires header.  Passing conn no longer supported (was deprecated).

Configuration Changes:
    * Provided sample OpenACS config file openacs-config.tcl.

    * New boolean parameter "writerstreaming" for drivers to
      activate/deactivate streaming of HTML output via writer thread.

    * New boolean parameter logpartialtimes true" for section
      ns/server/${server}/module/nslog: Include a high-resolution
      start time and partial request durations (accept, queue, filter,
      run) in the access log.

    * New integer parameters "lowwatermark" and "highwatermark" in
      section ns/server/${server} for controlling connection thread
      creation:

        ns_param lowwatermark 10  ;# Create additional threads when
                                  ;# the queue is more than 10% full
        ns_param highwatermark 80 ;# Allow concurrent when queue is
                                  ;# more than 80% full. Specifying
                                  ;# 100% effectively disables this.

    * New Boolean parameter asynclogwriter under ns/parameter to
      turn on/off asynchronous writes to access log and error log

    * Obsolete flushcontent parameter is no longer supported.

Command Line Changes:

    * Allow calls for "nsd -c" without config files.

        $ /usr/local/ns/bin/nsd  -c

    * Allow specification of environment variable NAVISERVER to point
      to the naviserver home directory (for e.g. log file
      directories), otherwise determined by the location of the nsd
      binary. Examples:

        $ NAVISERVER=/usr/local/ns/ ./nsd/nsd  -c


Code Changes:
    * Moved statistics structure from NsServer to ConnPool to track
      per-pool usage. Added member poolPtr to Conn for easy association.

    * Defined new C function Ns_LogDeprecated() for handling deprecated
      messages for tcl-level defined commands.

    * Standardize printing of timings (get rid of stupid $sec.$microsecs,
      where 1.2 means 1.000002 secs).

    * Extend interface of NsWriterQueue() to accept iovec & nbufs
      (as required by Ns_ConnSend()). This saves an unneeded copy of the
      send data.

    * Reduce number of (used) API calls by favoring iovec interface.

    * Handle partial low-level writes correctly by allowing partial
      writes at the driver level.

      - The old SockSend() is now implemented using of nssock.sendProc
        and performs partial writes on nonblocking sockets.

      - Ns_SockSendBufs() delivers all iovec bufs like before but now
        calls NsDriverSend() instead of the direct SockSend().

      - Ns_ConnSend() calls Ns_SockSendBufs() instead of NsDriverSend() in
        cases, where the writer thread is not used.

      - Ns_SockSendBufs() calls NsDriverSend() instead of SockSend()

      - Ns_SockSendFileBufs() calls NsDriverSend() instead of
        Ns_SockSendBufs()

      Further changes:

      - Group fields in WriterSock to separate concern of file-spooling and
        memory based requests.

      - Factor out WriterSend() from DriverThread() to improve readability
        and locality

    * use scatter/gather interface for writer instead of the char* interface

    * Generalized option parser from ns_server and used in
      ns_urlencode and ns_urldecode to get rid of the potential crash
      due to non-static strings in Tcl_GetIndexFromObjStruct().

    * Update to TEA 3.9, rename configure.in to configure.ac as
      suggested by the auto-tools warning

    * Provide better error message when subcommand of "ns_server" not
      found.

    * Add lookup for server in NsTclServerObjCmd()

    * Make Ns_ObjvTable static where possible

    * Drop LogToAsyncFile and use NsAsyncWrite in LogToFile.  Async
      log file writing can be switched on/off by configuring the async
      log writer.

    * Remove spread factor, which is not needed due to connection
      thread queue

    * use gettimeofday() if available instead of the round trip to tcl

    * Adjusting server exit to new infrastructure; new function
      NsWakeupConnThreads(ConnPool *poolPtr) to wake up every idle
      conn thread during shutdown.

    * Report error message in sock accept, if the errno is different
      from EAGAIN.

    * Let Ns_ConnSend() use the writer thread to deliver adp-content
      etc. without blocking a connection thread. This improves the request
      latency and avoids potential slow-delivery DOS attacks.

    * Extend the interface of SockWriterRelease() to contain the
      queue. SockWriterRelease() manages now the queue entries as seen
      e.g. by "nswriter list".  Handle POLLHUP in writer thread
      explicitly.

    * Delegate close() operations from writer thread to driver thread via
      NsSockClose().

    * Added support for SO_ACCEPTFILTER for machines having no
      TCP_DEFER_ACCEPT

    * Extending buffer size when sending files via writer thread from
      4KB to 16KB.

    * Replaced unsafe system calls with safe ones (e.g. mktemp() by mkstemp())

    * Improved code quality with static analyzer and valgrind

    * Extended regression test


**********************************************************************
# NaviServer 4.99.4, released XXXX-XX-XX
**********************************************************************

New Features:

    * Less eager thread creation short request peaks. Naviserver tended
      to create too many threads in situation of short bottlenecks (e.g.
      filesystem latencies). This can reduce resource consumption on
      larges sites significantly.

    * New threads are added to the waiting queue in an already warm
      state.  Previously, threads we created in one step and the
      initialization of thread blocked the first request added to the
      thread. "minthreads" controls the number of warm threads kept
      around.

    * Improved cache statistics: added "saved", expressing cumulative
      saved time from "ns_cache_eval". The reporting of these
      statistics as updated as well in the add-on package nsstats.

    * Improved locking statistics: added "total_waiting_time" and
      "max_waiting_time" to the mutex monitoring statistics. The
      reporting of these statistics as updated as well in the add-on
      package nsstats.

    * Made upload progress management compatible with usual
      tracking conventions by using the query parameter "X-Progress-ID"
      if present (as used in nginx, lighttpd and by apache (mod_passenger)).

    * Added support for chunked encoding for uploads (as used e.g. in WEBDAV
      PUT requests from macOS Finder).

    * Added small compatibility layer for providing Aolserver compatibility
      (e.g. support "ns_cache eval" as well as "ns_cache_eval"); the layer
      is designed to be sufficient for OpenACS.

    * Improve concurrency on writing on access logs. File system latencies
      can block the full server, the change improves the situation.

    * Added [ns_thread stackinfo] to obtain stack size and usage from the
      current thread.

    * Add option "-exact" to "ns_cache_keys" to enable exact lookups (also
      when glob characters are used in keys)

    * Provided constat time lookup for [ns_cache_keys /cache/
      /pattern/], when "pattern" contains no glob characters

    * Added .htaccess mode for nsperm module. Similar to Apache but
      only to allow access. This is disabled by default, can be
      enabled in the ns/server/servername/module/nsperm section. Doc
      is updated. In this version only current directory is checked
      for .htaccess file.

    * New lazy Tcl interpreter initialization option. Saves memory and speeds
      initialization of interp on first use by defining procs on-demand.
      See: tcl/lazyloader parameter below.

    * New module nsproxy executes Tcl scripts via pool of external
      processes. Useful to keep buggy/non-thread-safe code isolated from
      main server process. See also: ns_job.

    * Log filter callbacks (Tcl and C) may be added to the error log stream
      to handle particular kinds of log messages by e.g. logging to a separate
      file.

    * Error logging may now be disabled/enabled at runtime with the
      ns_logctl command.

    * User-defined named log severities may be created using the ns_logctl
      command. These may be enabled/disabled individually, at runtime, unlike
      the old numeric user-levels.

    * New limits feature. Connection limits can be bundled together into a
      named set of limits and then applied to a subset of the URL
      hierarchy. The max number of connection threads running and waiting to
      run a URL, the max upload file size, and the max time a connection
      should wait to run are all configurable. See ns/limits parameters below.

    * ns_cache_create now takes a -maxentry switch limits the max size of an
      entry allowed into the cache to prevent wasteful cache flushes.

    * ns_cache_create now takes a -timeout switch which is the default timeout
      for one thread to wait for another to complete an ns_cache_eval command,
      if the -timeout switch is not given to the ns_cache_eval command itself.

    * Time values passed to commands such as the -timeout switch of
      ns_cache_eval now distinguish between an absolute time in the future and
      an offset from the current time. A heuristic is used: large values are
      absolute times in the future.

    * A new [ns_cache_eval -force ...] switch replaces any existing cached value
      whether it is up to date or not.

    * A new ns_cache_stats -contents switch dumps the expire and size of each
      entry in the cache cache. Useful when developing / testing to check
      utilization.

    * The new [ns_conn keepalive ?bool?] sub-command disables or requests
      keepalive behavior for the current connection.

    * ns_getcsv now takes a -delimiter switch.

    * ns_parseargs: default values can now be specified with in the form
      {[..]} to cause evaluation, like ns_parseargs {-flag {[script]}} $args ...

    * Commands which timeout now set an NS_TIMEOUT Tcl error code, which if not
      caught is reported as an HTTP 503 Unavailable response.

    * Handle png images, as well as existing gif and jpg with new ns_img*
      commands.

    * New [ns_mutex eval script] to safely handle unlocking on error.

    * Thread commands now takes names as well as thread-object references.

    * New options jobsperthread and jobtimeout for ns_job command to perform
      automatic job threads exit in case of idle or max number of jobs reached

    * Updated ns_perm module to support missing checkpass and sepass commands

    * ns_http was ported from Aolserver 4.5 and uses new task API

    * ADP parser was ported from AS 4.5 and also used for processing .tcl files

    * New option acceptsize for driver to tell how many connection can be accepted at once,
      this improves performance significantly in case of large number of incoming connections

    * New Ns_Sls* and ns_sls commands supporting socket-local-storage (data which persists for
      the lifetime of an open TCP connection)

    * ns_httpget now supports chunked encoding in results

    * ns_return etc. will now gzip the body content, if that option is enabled.

    * Static files can now be sent using the OS native sendfile() on
      supported platforms (currently Linux).

    * ns_unregister_op is now the correct way to unregister procs, adp, and tcl
      pages. (The older names are kept around for backwards compat.)

    * NaviServer now builds on Win32 using the standard configure scripts and
      the MingWin32 compiler.

    * New command ns_mutex trylock which works similar to the same C API function

    * New command ns_filestat which is similar to file stat but uses direct system
      call instead of Tcl VFS

    * New command ns_db rowcount, which return the number of affected rows after a
      DML operation.

    * Support for If-Range: header in conditional range requests, this makes the server
      more RFC compliant and allows file retrievals, re-gets and file mirroring without
      additional coding, it is all done by the server and HTTP

Security Improvements:
    * Disallow terminal escape characters in the log file (potential attack)
    * Protection against path traversal attack

Bug Fixes:
    * Fixed timeout keep-alive management: When many requests were
      posted into a persistent connection, it happened frequently that
      a few of these requests were processed after the keep-alive
      timeout (keepwait) was firing.

    * Fixed various potential crashes (range requests, severity
      management, 64 bit, NsTclParseArgsObjCmd with Tcl 8.5, POST with
      sizes ending exactly at page boundary, accessing "nsconn
      content" after connection close, purges on new-created entries
      in the cache).

    * Improved test environment:
      - placed nstest into a namespace
      - added parameter "-verbose" to nstest::http to trace communication
      - added parameter -omitcontentlength to nstest::http to test
        requests without content length

    * Fixed early closes from the server on too-large content (looked like
      a server crash to clients like firefox, google chrome, etc.). This
      has the disadvantage that now the full request has to be transferred.

    * Naviserver could loop under linux in some situations where a
      client connection was closed unexpectedly (observed under vmware
      under intel 64-bit).

    * Improved Code quality (reduced scope of variables, unused variables,
      changed types of file descriptors for socket from "int" to "SOCKET"
      etc.).

    * removed unused config parameter "urlstats", "maxurlstats",
      "globalstats", "maxdropped", "keepallmethods"

    * Fix to prevent multiple DriverAccepts on the same socket. The
      original coded relied on the fact that later accepts lead to an
      ERROR_STATE. Under RHEL 4 (Power, 64-bit) the second accept
      blocks.

    * Fix Ns_Time for platforms, where time_t is long.
    * Updated documentation
    * Various 64-bit fixes.
    * Fix path attribute of HTTP Cookie string.
    * Make sure upload stats lock is unlocked after use.
    * Fix crash in writer thread logging already freed data.
    * Fix crashes in cache code due to incorrect expired entry flushing fixed.
    * Only add cache commands to virtual server interps.
    * Don't inflate flush-stats on cache eval error.
    * Custom error documents (return redirects) now send back the correct HTTP
    * response code. Used to always report 200, success.
    * Make unsetting an environment variable work cross platform.
    * Fix bug where executable name was freed before use.
    * Don't delete bound Unix domain sockets.
    * Fix typo in ns_setexpires command.
    * Windows: block SIGPIPE.
    * Windows: fix stdin, stdout, stderr channel initialization.
    * Fix infinite loop in spooler thread code.
    * Message line-breaking of email bodies sent with ns_sendmail now works
      correctly for non ASCII data.
    * Files over 2 Gb are supported for logging, serving, uploads, etc.
    * Fixed ns_sendmail for cases when message body is large and it fails to
      send all body because of nonblocking socket mode
    * Fix a race condition in the fastpath code which could allow random files
      anywhere on the same filesystem to be served by the server.


Incompatible API Changes:

    * ns_setcookie -maxage renamed -expires to match common usage throughout
      code.

    * All cookies are now set HttpOnly by default. The -scriptable option must
      be true for the client javascript engine to have access to the cookies.

    * The 'secure' flag of Ns_ConnSetCookieEx() is now a flags option which
      takes NS_COOKIE_SECURE and NS_COOKIE_SCRIPTABLE. Non-scriptable is the
      default as for the Tcl API.

    * ns_var, ns_share and the -share option to ns_set have been removed.
      Please use the nsv_* commands instead.


Configuration Changes:

    Please update your server configuration files to take account of the
    following new features and changes.

    * Randomizing the connection life-time controlling parameters
      "connsperthread" and "threadtimeout" by a new config parameter
      "spread". The spread is a number between 0 and 100, expressing
      the percentage of randomization. The randomization provides
      better resource distributions and prohibits mass thread
      extinction and recreations.

    * New config parameters "keepalivemaxuploadsize" and
      "keepalivemaxdownloadsize" for controlling persistent
      connections with largish content. Use separate request instead
      of waiting until the large content transfer has finished.

    * Fastpath static page configuration is now a global setting rather than
      per-server:

      ns_section "ns/fastpath"
      ns_param mmap          false    ;# Use mmap(2) to read files from disk.
      ns_param cache         false    ;# Cache file contents in memory.
      ns_param cachemaxsize  10240000 ;# Size of file cache, if enabled.
      ns_param cachemaxentry 8192     ;# Don't cache files larger than this.

    * Global thread stacksize configuration deprecated. Server now uses OS
      default. Only explicitly set the stacksize to some smaller than default
      value if you need to save memory because your server has a lot of
      threads, and you know for certain this won't cause problems with deeply
      nested Tcl or ADP scripts.

      ns_section "ns/parameters"      ;# or "ns/threads"
      ns_param stacksize     100000   ;# DON'T DO THIS.

    * The dnscachemaxentries config param has been renamed dnscachemaxsize to
      more accurately reflect what the setting does. A new setting
      dnswaittimeout has been added:

      ns_section "ns/parameters"
      ns_param dnscache        true   ;# Enable the DNS query cache.
      ns_param dnscachemaxsize 512000 ;# Max memory for cache.
      ns_param dnscachetimeout 60     ;# Minutes to cache a DNS query.
      ns_param dnstimeout      5      ;# Seconds to wait for query answer.

    * The buffer size used by the writer thread is now configurable:

      ns_section "ns/server/server1/module/nssock"
      ns_param writerbufsize   8192   ;# Read from file in bufsize chunks.

    * The Tcl lazy loader may be enabled with the following parameter:

      ns_section "ns/server/server1/tcl"
      ns_param lazyloader      false  ;# Define procs in thread-interps on
      demand.

    * New sections for server limits:

      ns_section "ns/limits"
      ns_param default         "Default Limits" ;# Defines a limit.

      ns_section "ns/limit/default"
      ns_param maxrun          100       ;# Conn threads running for limit.
      ns_param maxwait         100       ;# Conn threads waiting for limit.
      ns_param maxupload       102400000 ;# Max size of file upload in bytes.
      ns_param timeout         60        ;# Total seconds to wait for resources.

      ns_section "ns/server/server1/limits"
      ns_param default         "GET  /*" ;# Map default limit to URL.
      ns_param default         "POST /*"
      ns_param default         "HEAD /*"


Code Changes:

   * Fixed test to use preferred getaddrinfo()/getnameinfo() for macOS instead of gethostbyaddr()/gethostbyname() when working
     under the OS release.

   * Make compilation clean under clang.

   * Provide names for Ns_Mutex to report meaningful output in
     naviserver statistics.

   * Use poll() as well under Darwin. Per default, poll() returns
     writable even when the socket is not. However, setting
     SO_SNDLOWAT fixes this (added by this patch). The change makes it
     possible to quer POLLHUP for all platforms.

   * Use "long" instead of "int" for statistics to avoid quick overruns.

   * Added private version of NsBsearch and re-define the "bsearch" to
     point to it for Windows builds. The Windows implementation of
     bsearch appears to be buggy.

    * Rewritten cancellation logic. Cancelled jobs stay in the queue
      and get run on the thread as any other jobs. The difference is
      only that we mark the cancellation state early (even before
      running the script) so the very first Tcl command in the script
      will be cancelled thus resulting in whole job cancellation. This
      fixes some weird races.

   * Nsv shared variables now have a C API.

   * Experimental event driven IO API, Ns_Event*().

   * New Ns_RegisterAtShutdown() proc handles notification of shutdown and
     wait for completion with timeout.

   * Make Ns_RegisterProxy() public, add ns_register_proxy command.

   * Vectored IO support:

       Ns_ConnSend() now sends all given buffers. Used to send 16 and silently
       discard the rest.

       Increase max iov buffs sent at once.

       Expose iov functionality to higher layers with Ns_ConnWriteVChars(),
       which handles character data, and Ns_ConnWriteV(), which manages data
       streaming.

       ns_write now takes a vector of buffers.

   * New driver callback API. This affects modules such as nssock and any SSL
     modules. This provides more flexibility to write unusual protocol modules.
     Also added is the ability to provide platform-specific sendfile() support.

   * Each loaded driver module now runs in it's own thread (port from
     AOLserver 4.5).

   * Use *DStingSetLength() rather than *DStringTrunc() throughout code to try
     and prevent excess malloc/free activity.

   * Conn structure now contains stat with the file currently being served, stat is
     called at the beginning of the request

   The following routines have been removed, deprecated or disabled.

   * Removed: Ns_RegisterServerShutdown(), Ns_RegisterAtServerShutdown(),
     Ns_RegisterShutdown().
     See: Ns_RegisterAtShutdown().
   * Disabled: Ns_LogSetLogFlushProc(), Ns_SetNsLogProc().
     See: Ns_AddLogfilter(), Ns_RemoveLofFilter().


   IMPORTANT API changes: (length, nsend) parameters are now Tcl_WideInt, so it requires
   to recompile all modules that use those functions:

        int Ns_ConnSendChannel(Ns_Conn *conn, Tcl_Channel chan, Tcl_WideInt nsend)
        int Ns_ConnSendFp(Ns_Conn *conn, FILE *fp, Tcl_WideInt nsend)
        int Ns_ConnSendFd(Ns_Conn *conn, int fd, Tcl_WideInt nsend)

        void Ns_ConnSetRequiredHeaders(Ns_Conn *conn, CONST char *type, Tcl_WideInt length)
        void Ns_ConnSetLengthHeader(Ns_Conn *conn, Tcl_WideInt length)
        int Ns_ConnReturnOpenChannel(Ns_Conn *conn, int status, CONST char *type,
                         Tcl_Channel chan, Tcl_WideInt length)
        int Ns_ConnReturnOpenFile(Ns_Conn *conn, int status, CONST char *type,
                                  FILE *fp, Tcl_WideInt length)
        int Ns_ConnReturnOpenFd(Ns_Conn *conn, int status, CONST char *type,
                                int fd, Tcl_WideInt length)


**********************************************************************
# NaviServer 4.99.1, released 2006-01-02
**********************************************************************

This is just a part of numerous additions, improvements and
fixes since 4.99.0 release. For the complete set, please consult
the ChangeLog file.

New Features:

    * HTTP Range requests for streaming media and resuming downloads
    * Full Chunked encoding support for Fastpath, Adp and Tcl scripts
    * Using temporary files for large uploads when content exceeds
      pre-configured maxsize parameter
    * New spooler thread for handling large file uploads
    * New [ns_upload_stats] command to gather upload statistics
    * New spooler thread for handling large file uploads
    * Added ns_conn responseversion to manually set response protocol
      and version to have full control about returned HTTP format
    * Add C-level support for TclVFS (all IO on files done with Tcl wrappers)
    * Add new command [ns_atprestartup].
    * Add new command [ns_runonce] which ensures that the given script is
      run only once, either globally or per virtual server, during the
      lifetime of the server process.
    * New autogen/TEA3 compatible configuration
    * Add new command [ns_logctl severity]
    * Added many new test (this is an evolving effort)
    * Added support of binder as a separate process
    * Added [ns_info started] and [ns_info shutdownpending] commands
    * Add new Tcl command [ns_register_fastpath]
    * Added Tcl interface to C-level cache routines.
    * Added first traces of documentation based on Tcl doctools
    * New simplified deployment directory structure

Code Changes:

    * New function Ns_ConnPrintfHeaders() for adding NTTP headers in
      printf style
    * Allocate interps efficiently, max 1 per-thread per-server
    * Add Ns_TclLogErrorInfo and allow admin to configure which
      connection headers to log for Tcl errors
    * Remove [ns_markfordelete] command and roll into ns_ictl as
      [ns_ictl markfordelete]
    * Make Tcl send panic messages to the server log.

**********************************************************************
# NaviServer 4.99.0, released 2005-07-05
**********************************************************************

New Features:

    * Byte code for Tcl pages are cached if nscache module present
    * Add support for mass virtual hosting #1159471
    * ns_uuencode et all now do full base64 encoding
    * New introspection commands for procs, filters and traces #1161597
    * C and Tcl API for HTTP cookies #1145957
    * Add -bytes option to ns_conncptofp command
    * New command ns_conn channel #1156141
    * Add new watchdog feature to restart the server if it crashes
    * Add ns_sha1 cryptographic hash command
    * C and Tcl API for setting response code of current connection
    * ns_accesslog can change configuration at runtime
    * New C and Tcl API for parsing command options and arguments
    * Server can now run as root if instructed to
    * Add new command ns_atstartup
    * New routines for listening on UDP and UNIX domain sockets
    * Add -localhost -localport options to ns_sockopen

Bug Fixes:

    * Add locking to non multi-thread safe timegm()
    * Fix infinite loop in DNS routines
    * Call comm drivers DriverClose command when socket is released
    * Fix crash bug in nslog on NULL rollfmt
    * Fix URL decoding of '+' characters #1145277
    * Report correct MIME type for XML documents #1145927
    * Fix crash in channel detach code #1143586
    * Make ns_sendmail handle dropped connections
    * Fix crash on startup when resolving localhost
    * Preserve nsdb exception messages generated by driver

Code Changes:

    * New function Ns_ConnPrintfHeaders()
    * Use GCC compiler code checks #1215725
    * Remove GNU implementations of getopt and poll
    * Cleanup up autoconf and use autoheader
    * Clean up test harness and add lots of tests
    * New Tcl callback infrastructure #1162223
    * New convenience functions for handling Tcl object types
    * New function Ns_TclPrintfResult() for formatting Tcl results
    * No more support for defunct AOLpress
    * Remove support for old connid argument in much code #1156107
    * Modules nspd and nsext moved from core to external modules
    * Objectified TclX keyed lists
