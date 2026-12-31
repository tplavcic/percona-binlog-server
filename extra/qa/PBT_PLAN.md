# Property-based testing plan for Percona Binary Log Server

Status: draft 1 (2026-10-14). The first property suite (`gtid_set`) and the
run/report tooling are implemented; everything else below is a proposal.

## 1. Goals and constraints

- Find defects that example-based unit tests and MTR miss. The method is
  [Hegel](https://hegel.dev/cpp), a property-based testing engine based on
  Hypothesis. It generates thousands of inputs per property and shrinks every
  failure to a minimal counterexample.
- Server sources stay untouched. The only exception is the
  `WITH_PROPERTY_TESTS` CMake switch in the top-level `CMakeLists.txt`.
  Tests that need a source change are recorded in `extra/qa/todo.md` instead
  of being written.
- Tests live in `tests/property/`. Helper scripts live in `extra/qa/`.
- Every property can be run on its own. One script runs them all and writes
  a report: pass/fail counts, new vs known issues, and `junit.xml` for
  Jenkins.
- The S3 endpoint is SeaweedFS (`weed mini`), installed and started from
  `WORKDIR`.

## 2. Architecture

```
tests/property/
  CMakeLists.txt              pbs_add_property_test(); finds or fetches hegel-cpp
  common/pbt_helpers.hpp      Boost.Test <-> Hegel glue, assertions, env knobs
  common/gtid_model.hpp       reference GTID-set model + generators (shared)
  gtid_set_property_test.cpp  first suite (23+ properties)
  <area>_property_test.cpp    one executable per area (see section 4)
extra/qa/
  pbt_env.sh                  shared settings (WORKDIR, preset, versions, ports)
  setup_pbt_env.sh            libhegel + hegel-cpp + SeaweedFS into WORKDIR
  build_property_tests.sh     configure/build with -DWITH_PROPERTY_TESTS=ON
  run_property_tests.py       run all properties, write report + junit
  seaweedfs.sh                start/stop/status/env/uri of the local S3 endpoint
  known_bugs.md               known (old) issues, used to classify failures
  todo.md                     tests blocked on server source changes
```

Design decisions:

- **Boost.Test hosts the properties.** The project already uses it. Each
  property is a `BOOST_AUTO_TEST_CASE` whose body calls
  `pbt::check(lambda)`. Properties therefore run like the existing unit
  tests: `--run_test=<name>`, `--list_content`, ctest label `property`.
  Hegel prints the minimal counterexample and a reproduction blob to
  stderr, then rethrows so that Boost.Test marks the case as failed.
- **One process per property in the runner.** A crash, abort or hang in
  one property cannot hide the others. There is a per-property timeout,
  and each property gets its own log file.
- **Assertion messages are stable.** Messages start with
  `PROPERTY VIOLATED: <text>`. They do not include generated values, so
  `known_bugs.md` can match them with a regex.
- **Case counts.** Each property sets its own default (5,000 to 20,000).
  The whole run can be scaled with `--cases-scale`, e.g. 0.1 for a smoke
  run per commit and 10 for a nightly run.
- **Hegel example database** (`WORKDIR/testruns/hegel-db`). Previously
  failing inputs are replayed first, so a known failure is found again at
  once and the run stays fast.
- **Independent oracles.** Expected values come from reference models that
  share no code with `src/`, from MySQL server sources and documentation,
  and from the README. Properties are not derived from the implementation.
- **Hegel build.** hegel-cpp 0.13.1 is built with `HEGEL_REFLECTION=OFF`, so
  there is no reflect-cpp download. libhegel 0.42.4 is checked against its
  SHA-256.

## 3. Run / report flow

```
extra/qa/setup_pbt_env.sh            # once per WORKDIR (idempotent)
extra/qa/build_property_tests.sh     # after every pull
extra/qa/run_property_tests.py       # -> WORKDIR/testruns/<timestamp>-<variant>/
```

The report directory contains:

- `summary.md`: totals (passed, failed, errors, new issues, known issues,
  regressions, possibly fixed). For each new issue it has the message, the
  minimal counterexample and a copy-paste reproduce command.
- `summary.json`
- `junit.xml`. Known issues show as failures with a `[KNOWN <issue>]`
  prefix, or as skipped with `--known-as skipped`.
- `run_info.json`: git revision, preset and knobs.
- `logs/`

`WORKDIR/testruns/latest` points to the newest run. The exit code is
non-zero only for new issues, regressions or infrastructure errors
(`--fail-on new`), which makes it Jenkins friendly.

Proposed Jenkins wiring (later):
`setup_pbt_env.sh && build_property_tests.sh && run_property_tests.py --cases-scale 1`,
followed by `junit 'testruns/latest/junit.xml'` and archiving
`testruns/latest/**`. Decision: known bugs show as failures in Jenkins
(`--known-as failure`, the default); the build result is still decided by
the exit code (`--fail-on new`), so a run with only known issues is
"unstable" (red test cases) but not "failed".

### Build variants

Property tests generate hostile inputs, so they are most valuable under
sanitizers. Plain `debug` adds nothing that `asan` does not already cover,
because the asan preset is a Debug build.

| Variant | When | Why |
|---|---|---|
| `asan_gcc14` | every commit | memory errors that do not crash; `assert`s active |
| `release_gcc14` | nightly (`--cases-scale 10`) | shipped configuration; `assert`s off; optimiser-dependent UB |
| `asan_gcc14-ubsan` | nightly | integer overflow, invalid shifts, `isalpha` on negative `char`, ... |
| `tsan` | later (todo.md T6) | needed once multi-threaded properties exist |

Each variant has its own build directory. Reports and junit suite names
carry the variant name (`property.<variant>.<executable>`).

## 4. Test areas (ranked by risk x feasibility)

Legend:
- ✅ implemented
- 🟢 can be written now, no source change
- 🟡 can be written now with a workaround (todo.md entry)
- 🔴 needs a source change (todo.md entry)

### Layer A: in-process library properties (no MySQL, no S3)

| # | Area | Key properties | Oracle | State |
|---|---|---|---|---|
| A1 | `binsrv::gtids` (uuid, tag, gtid, gtid_set) | text and binary roundtrip; byte-exact MySQL encoding; model agreement over add/subtract/clear sequences; union/difference laws; malformed text and binary rejected | reference model, `rpl_gtid_set.cc`, MySQL manual | ✅ |
| A2 | `util` byte-span codecs: fixed, packed (`pack.cc`) and varlen ints | roundtrip for every width and signedness; `calculate_*_size` equals the bytes written; truncated input returns false without consuming; NULL marker 251 / 255 handling; narrowing extraction fails on overflow | MySQL encodings, re-implemented in the test | ✅ |
| A3 | `events::composite_binlog_name` | `parse(str())` roundtrip; `next()` increments the sequence number, and 999999 throws; reject an empty base, `/` in the base, a non-6-digit suffix; base names with `\n` (they corrupt `binlog.index`) | README, `storage_core` index format | ✅ |
| A4 | `opensslpp::cipher_context` | `decrypt(encrypt(x)) == x` for every cipher/mode/padding; for CTR, `create_with_offset(k)` applied to a suffix equals the same suffix of a full encryption (this is how encrypted binlogs are read at random offsets) | OpenSSL as reference | ✅ |
| A5 | `events::event` / `event_view` / `rewriter` | `create_event` → view → encode is byte-identical; flipping any byte makes CRC verification fail; truncation is rejected; checksum add then remove is the identity; rewritten tagged GTID events still parse, and `transaction_length` stays consistent | MySQL event format | ✅ |
| A6 | `events::reader_context` | generated valid streams following the documented grammar (`ROTATE FDE PREV_GTIDS? (GTID ANY*)* (ROTATE\|STOP)?`) are accepted; each single grammar mutation (dropped or duplicated FDE, wrong `next_event_position`, wrong `transaction_length`, ANONYMOUS in GTID mode) throws | the grammar in `reader_context.hpp` | ✅ |
| A7 | `util`: semantic_version, hex_value, ctime_timestamp(+range), flag_set, composite_name, crc32 | roundtrips; range is a monoid; crc32 matches zlib and `crc32_combine` | docs and zlib | 🟢 |
| A8 | `util::nv_tuple` JSON + `models::*` | `from_json(to_json(x)) == x`; unknown keys are ignored; type mismatch throws and names the JSON path | — | 🟢 |
| A9 | `size_unit`, `time_unit` | `"N<suffix>"` value equals N × multiplier; `to_string` roundtrip; overflow rejected; malformed suffixes rejected | README grammar | ✅ (`units_property_test`) |
| A10 | `main_config` + keyring + `storage_config` URIs | generated valid configs load; every single-rule mutation is rejected; `get_masked_uri()` never contains the secret | README config reference | ✅ |

### Layer B: in-process storage (filesystem and S3)

| # | Area | Key properties | State |
|---|---|---|---|
| B1 | `storage` with filesystem backend (stateful model test) | random sequences of open/write/discard/flush/close/reopen. Persisted bytes equal the transactions written up to the last boundary. Record `size` equals the object size. `added_gtids` is the union of the GTIDs. `previous_gtids(n+1) == previous ∪ added (n)`. min/max timestamps hold. Reopening reproduces `get_binlog_records()`. Any chunking of `fetch_event_block` concatenates to the written bytes. Also: `fetch_event_block` contract, `purge_binlogs` contract, `indexed_event_block` splitting | ✅ (T1 workaround; interval checkpoints need T2) |
| B2 | B1 against SeaweedFS S3 | backend equivalence: the same operation sequence on fs and s3 gives identical observable state | ✅ (`StorageMatchesModelOnS3`; the runner starts SeaweedFS) |
| B3 | encryption at rest | bytes on disk differ from the plaintext; `fetch_event_block` at arbitrary offsets/lengths returns the plaintext for every KEK cipher; documented 192-bit + ECB/CBC restriction | ✅ |
| B4 | crash recovery | junk appended to the tail file is truncated back; a short tail file is rejected; a size mismatch in a non-tail file is rejected; a crash while creating a binlog is recovered | ✅ (file-level); fault injection 🔴 (T3) |
| B5 | checkpointing by size/interval | flush points obey the configured size and interval | size ✅ (in B1); interval: only "not before it elapsed" ✅, the rest 🔴 (T2, needs a clock seam) |

### Layer C: `binlog_server` binary on generated storage (no MySQL)

The storage directory is generated in-process with `binsrv::storage`
(`tests/property/cli_property_test.cpp`: 0-4 binlogs, some without events,
GTIDs unique across the storage, optional purged GTIDs, non-decreasing
timestamps). The real `binlog_server` binary is then run (fork/exec) and its
JSON output is checked against a model built from README semantics. Every
run must print one JSON object, never crash, and exit 0 iff `status` is
`success`.

| # | Mode | Property | State |
|---|---|---|---|
| C1 | `list` | the result is exactly the index order with sizes and GTIDs; empty storage gives `success` with an empty result | ✅ |
| C2 | `search_by_gtid_set` | the result is the minimal file set covering the query (README); an error iff the query is not a subset; an empty query gives an empty result | ✅ |
| C3 | `search_by_timestamp` | README: "files that have at least one event with timestamp <= T"; the "too old" and "empty" errors | ✅ (PBT-031) |
| C4 | `purge_binlogs` | README "≤ sequence number" semantics vs exact-name behaviour; the tail file is never purged; `list` afterwards equals the survivors | ✅ |
| C5 | CLI argument rejection | malformed timestamps, GTID sets and binlog names give `status: error` and never crash | ✅ (PBT-032) |

### Layer D: system-level with MySQL

`tests/property/mysql_property_test.cpp` runs against a private MySQL
server (`extra/qa/mysqld.sh`: log_bin, gtid_mode=ON, CRC32, under
WORKDIR). Every case resets the binary logs and runs a random workload:
multi-row inserts, multi-statement and rolled back transactions, updates,
deletes, rows up to 300 KB, CREATE / DROP TABLE, `FLUSH BINARY LOGS`,
`max_binlog_size` 4 KB / 16 KB / 1 GB (rotations inside the workload),
compressed transactions (`binlog_transaction_compression`), tagged GTIDs
(8.3+). `binlog_server` runs with a random configuration: position / GTID
mode, `verify_checksum`, `checkpoint_size`, `checkpoint_interval`.

The oracle is the server itself: the stored binlogs must be byte-identical
to the server's binlog files (with the in-use flag of the open binlog
cleared, as in the MTR test `binsrv`), and `list` must report the server's
binlogs, sizes, per-file previous / added GTIDs (`SHOW BINLOG EVENTS`,
`gtid_executed`) and min / max timestamps (those of the events in the
stored file). Rewritten binlogs are checked with an independent event
walker (magic, sizes, log_pos, CRC32, GTID order).

| # | Property | State |
|---|---|---|
| D1 | `FetchMatchesServerBinlogsMySQL`: one `fetch` copies the server's binlogs | ✅ |
| D1a | `FetchStoresBinlogWithoutTransactionsMySQL`: also a newest binlog without transactions | ✅ (PBT-020) |
| D2 | `RepeatedFetchResumesMySQL`: workload and `fetch` alternate; the storage matches after each fetch | ✅ |
| D2a | `GtidResumeStoresRotateEventMySQL`: GTID-mode resume after a rotation keeps the ROTATE | ✅ (PBT-033) |
| D3 | `KilledPullResumesMySQL`: `pull` killed (SIGKILL) / stopped (SIGTERM) and restarted during the workload; never exits on its own, stops on SIGTERM with exit code 0, its storage matches the server, also after a `fetch` | ✅ |
| D4 | `SearchByGtidSetMatchesServerMySQL`: the binlogs holding the queried GTIDs (from the server's GTID_LOG events) | ✅ |
| D5 | `RewriteModeKeepsTransactionsMySQL`: rewritten binlogs are well-formed, reach file_size or end with the STOP of a fetch run (every run starts a new binlog since PBS-165), the last one ends with STOP, hold every transaction in the server's order | ✅ |
| D5a | `RewriteModeWithoutChecksumVerificationMySQL`: the same with verify_checksum = false | ✅ (PBT-022 confirmed) |
| D6 | `ListenerServesServerEventsMySQL`: a binlog dump (libmysqlclient MYSQL_RPL, COM_BINLOG_DUMP, CRC32 / NONE) from the `pull` listener at any event of any stored binlog receives exactly the events the MySQL server sends from there | ✅ |
| D7 | `ReplicaOfListenerMatchesSourceMySQL`: a position-based MySQL replica (`mysqld.sh --replica`, gtid_mode=ON, so the storage is in GTID mode: the listener reports GTID_MODE from it) of the listener catches up with the source (gtid_executed, CHECKSUM TABLE) | ✅ (PBT-034 fixed upstream) |
| D8 | `ServerRestartDuringPullMySQL`: the server is restarted (STOP) or killed with SIGKILL and restarted (crash recovery) while `pull` runs; `pull` reconnects, never exits, and its storage matches the server | ✅ |
| D8a | `CrashInBinlogWithoutTransactionsMySQL`: the server is killed while its newest binlog has no transaction; fetch afterwards | ✅ (PBT-035) |
| D10 | `FetchMatchesServerBinlogsOnS3MySQL`, `RepeatedFetchResumesOnS3MySQL`, `KilledPullResumesOnS3MySQL`, `ListenerServesServerEventsOnS3MySQL`: D1, D2, D3 and D6 with the S3 storage backend (SeaweedFS); the stored objects are read back independently of PBS through the SeaweedFS filer (plain HTTP, `PBT_S3_FILER`), each case in its own prefix (removed afterwards) | ✅ |
| D11 | encrypted storage: every MySQL property draws `storage.encryption` in a third of its cases (KEK AES-128-ECB / AES-256-CBC / AES-256-GCM / AES-192-CTR / CAMELLIA-128-CBC; data cipher AES-128/192/256-CTR, ARIA-128-CTR, CAMELLIA-256-CTR, within the README's KEK / key-length rule); the oracle decrypts every stored binlog independently (OpenSSL EVP, the test's keyring, the envelopes in `<binlog>.json`) before comparing it with the server's file. Covers fetch, resume, killed `pull`, server restarts, purge, rewrite, S3, the listener serving an encrypted storage and the real replica | ✅ |
| D12 | S3 outages (TCP proxy in the test between PBS and SeaweedFS, switched off / on): `S3OutageWhileCollectingStopsPullMySQL` (pull writing to S3 exits on its own with a failure exit code, no crash / hang; afterwards fetch resumes and the storage matches), `S3OutageAtStartupFailsMySQL` (fetch / pull / list fail cleanly, storage unchanged), `S3OutageWhileServingKeepsPullRunningMySQL` (a dump that needs S3 fails, pull keeps running, a new dump after the outage is exact). Expected behaviour: see "S3 outages" below | ✅ |
| D13 | `ListenerRejectsInvalidDumpRequestsMySQL`, `ListenerSurvivesInvalidDumpRequestsMySQL` (the same requests never end the `pull` process): a dump of a binlog the storage does not have, from a position beyond the end of a binlog or inside an event gets an error packet like from MySQL (1236), not a dropped connection or an empty successful dump | ✅ (PBT-037) |
| D14 | GTID_MODE other than ON (the server's mode is set per case at runtime, one step at a time; no extra server instance): `FetchMatchesServerBinlogsGtidOffMySQL`, `RepeatedFetchResumesGtidOffMySQL`, `KilledPullResumesGtidOffMySQL` (D1-D3 with a GTID_MODE=OFF server, anonymous transactions only, position-mode storage); `GtidModeTransitionsMySQL` (the mode changes between rounds through OFF / OFF_PERMISSIVE / ON_PERMISSIVE / ON, GTID and anonymous transactions mixed; position-mode storage stays a byte copy); `GtidStorageNeedsGtidOnServerMySQL` (a GTID-mode storage against a server not in ON: fetch / pull exit with a failure code, no crash, no endless retry, storage unchanged); `ReplicaOfPositionStorageGtidOffMySQL` (source, position-mode storage and replica all OFF: the replica reaches the source's binlog position, same CHECKSUM TABLE) | ✅ |
| D15 | more kinds of binlog content (the varied workload: per operation `binlog_checksum` NONE / CRC32, `binlog_row_metadata` FULL, STATEMENT / MIXED format with INTVAR / RAND / USER_VAR, `binlog_row_image` MINIMAL / NOBLOB, ROWS_QUERY, XA PREPARE / COMMIT / ROLLBACK / ONE PHASE, PARTIAL_JSON updates, a MyISAM table, LOAD DATA in statement format, 80-400 KB transactions, compressed or not): `VariedEventsFetchMatchesServerMySQL`, `VariedEventsFetchMatchesServerGtidOffMySQL`, `RepeatedFetchResumesVariedEventsMySQL`, `KilledPullResumesVariedEventsMySQL`, `ListenerServesVariedEventsMySQL`, `RewriteModeKeepsVariedTransactionsMySQL` (CRC32 only, README), `ReplicaOfListenerVariedEventsMySQL` (CHECKSUM TABLE of every test table); the oracle's binlog reader follows the checksum algorithm of each FORMAT_DESCRIPTION | ✅ |
| D16 | network faults between PBS and MySQL (TCP proxy in the test: open connections closed, a connection cut after 0 / 1 / 4 / 19 / ... / 50000 bytes from the server, no delivery for 0.3-4 s, connections refused, the server killing its dump thread): `NetworkFaultsDuringPullMySQL` (README: pull never exits on network errors, reconnects; afterwards the storage matches the server, also after a fetch), `NetworkFaultDuringFetchMySQL` (fetch terminates within 60 s without crashing; an exit code 0 means a complete copy; a fetch over a healthy network afterwards completes the storage) | ✅ |
| D17 | full disk (binlog_server runs with RLIMIT_FSIZE of 0 - 60000 bytes and SIGXFSZ ignored: writes beyond it fail like on a full disk; every file it writes is limited, file and S3 backends): `DiskFullLeavesStorageConsistentMySQL` (after a fetch / pull on a full disk, a fetch with space succeeds and the storage matches the server), `DiskFullFetchSucceedsOnlyWhenCompleteMySQL` (fetch terminates without crashing; exit code 0 only with a complete copy), `DiskFullStopsPullMySQL` (pull stops with a failure exit code, on its own with checkpoint_size 1, else at the latest on SIGTERM) | ✅ (PBT-038, PBT-039) |
| D18 | several processes on one storage (PBS has no storage lock; the README warns only about `purge_binlogs` running concurrently): `SecondWriterKeepsStorageConsistentMySQL` (a second `fetch` or `pull` 0 - 1500 ms after `pull` started: no crash; after both stopped a fetch succeeds and the storage matches the server), `ListDuringPullIsConsistentMySQL` (`list` while `pull` writes always succeeds and shows a prefix of the server's binlogs, in order, none larger than on the server) | ✅ (PBT-040) |
| D19 | the source fails over to its replica (the second server as a GTID replica of the source with auto-positioning and its own max_binlog_size; the storage is fetched from the source, then from the promoted replica): `FailoverRewriteModeContinuesMySQL` (rewrite mode, checksums verified because of PBT-022: the fetch from the new primary succeeds and the storage holds every GTID once, files well-formed, previous / added GTIDs consistent), `FailoverGtidModeIsCorrectOrRefusedMySQL` (plain GTID mode: correct as above, or refused with the storage unchanged), `FailoverToLaggingReplicaIsCorrectOrRefusedMySQL` (the replica lacks the storage's last transaction; MySQL accepts such a replica too, since a source refuses only GTIDs with its own UUID: correct or refused), `FailoverPositionModeIsRefusedMySQL` (a position-mode storage cannot follow a failover: refused, storage unchanged) | ✅ (PBT-041) |
| D20 | recovery after an interrupted operation (README "Storage consistency checks", upstream PBS-59): `InterruptedPurgeIsRecoveredMySQL` (`purge_binlogs` killed with kill -9 around its end - delays relative to the measured startup / S3 `list` time - or on a full disk; the next fetch repairs the storage, which holds all binlogs or all but the purged ones, nothing in between; a reported success has committed; no leftovers; file and S3), `KilledFirstFetchIsRecoveredMySQL` (fetch into an empty storage killed 1-3 times; the next fetch repairs it; file and S3), `UnindexedObjectsFollowTheRulesMySQL` (file backend: a following binlog with or without metadata, or an older one after a purge, is garbage and removed; a gap binlog, metadata without data, foreign files, another base name, `.bak` copies make fetch fail, nothing removed; `list` works either way) | ✅ |
| D21 | live clients of the listener (blocking COM_BINLOG_DUMP clients, each behind a TCP proxy in the test, and optionally a real MySQL replica of a GTID-mode storage with replica_net_timeout 60 or 2 s; the listener sends no heartbeats): `LiveClientsFollowPullMySQL`, `LiveClientsFollowPullOnS3MySQL`. During the workload clients join at random points (empty binlog name, first binlog, any stored event, the end of the newest binlog), their connections are closed or cut after 0 - 5000 bytes (inside an event), pull is stopped or killed and restarted, and the stream idles longer than a client's 3 s read timeout; a client reconnects from the end of the last complete event it received. Every client reaches the end of the storage while pull runs; pull stops within 20 s on SIGTERM with clients connected; the storage matches the server; the events each client received over all its sessions are exactly the stored events from its start point on (no gap, no duplicate, byte for byte); the replica reaches the source's gtid_executed and table checksums | ✅ |
| D22 | TLS connections to MySQL (`connection.ssl` / `connection.tls`; test PKI from `mysqld.sh`, the server's certificate, `tls_version` or TLS itself switched at runtime with `ALTER INSTANCE RELOAD TLS`; a fresh account with REQUIRE NONE / SSL / X509): `TlsSettingsAreHonouredMySQL` (every ssl.mode, the right / an unrelated / no CA, a client certificate, TLS 1.2 ciphers, TLS versions and 1.3 cipher suites, against a server with a certificate for 127.0.0.1, one for another name, or no TLS: fetch succeeds exactly when the MySQL client rules allow the connection and the storage then matches the server; otherwise it fails within 60 s without a crash and stores nothing; the session PBS opens - `performance_schema.status_by_thread` while `pull` runs - is encrypted exactly when expected, with the highest TLS version both sides allow and a cipher from the configured list), `UnencryptedFirstLoginWorksMySQL` (without TLS a new `caching_sha2_password` account can log in) | ✅ (PBT-045) |
| D23 | GTID dumps from the listener (upstream PBS-29 part 2): `GtidDumpSendsMissingTransactionsMySQL` (COM_BINLOG_DUMP_GTID, non-blocking, with a client GTID set that is empty, a prefix of the stored transactions or any subset: exactly the stored transactions not in the set are sent, in order, byte for byte), `GtidReplicaOfListenerMatchesSourceMySQL` (a MySQL replica with SOURCE_AUTO_POSITION = 1, also stopped / started and with pull stopped or killed meanwhile, reaches the source's gtid_executed and table checksums) | ✅ |
| D24 | heartbeats on idle blocking dumps (upstream PBS-30): `IdleDumpSendsHeartbeatsMySQL` (period 0 / 250 / 500 / 1000 ms: none with 0, else about idle time / period, never two within 80 % of the period, each a well-formed HEARTBEAT_LOG_EVENT_V2 with a valid CRC32 naming the end of the newest stored binlog - independent decoder; the stored events before are unaffected), `HeartbeatVersionFollowsDumpFlagMySQL` (v1 without USE_HEARTBEAT_EVENT_V2, v2 with it), `ReplicaReceivesHeartbeatsMySQL` (a replica with SOURCE_HEARTBEAT_PERIOD 0.5 / 1 s and replica_net_timeout 3 stays connected for 8 idle seconds: heartbeats counted in performance_schema, no new listener session) | ✅ (PBT-048) |
| D25 | TLS of the listener (upstream PBS-31 part 1): `ListenerTlsIsHonouredMySQL` (`replication_source.ssl` with the test PKI's certificate or none, client ssl-mode disabled / preferred / required / verify_ca / verify_identity: MySQL server rules for connecting and encryption, a connected dump receives exactly the stored events, pull keeps running), `ListenerRequiresSecureTransportMySQL` (require_secure_transport refuses a client without TLS, with an error packet) | ✅ (PBT-046, PBT-047 fixed; PBT-049) |
| D26 | `HeartbeatsContinueAfterRotationMySQL`: a caught-up blocking dump keeps getting heartbeats when the source rotates (FLUSH BINARY LOGS) and stays quiet or writes one transaction; heartbeats name the end of binlog N or binlog N+1 (Hrvoje's ticket 40) | ✅ (PBT-050) |
| D27 | GTID dumps the storage cannot serve, differential against the MySQL source holding the same binlogs (both purged the same ones): `GtidDumpAfterPurgeMatchesMySQL` (servable sets, also with GTIDs of an unknown UUID: the same transactions as MySQL), `GtidDumpMissingPurgedIsRefusedMySQL` and `GtidDumpAheadOfSourceIsRefusedMySQL` (MySQL refuses with error 1236; the listener must too, without sending a transaction) (Hrvoje's ticket 20) | ✅ (PBT-051, PBT-052) |
| D28 | Clients that connect before pull has stored anything (pull's connection to the source through a proxy that is down until the client waits): `ClientBeforeFirstPullIsServedMySQL` (no binlog name / the first binlog at 4) and `ClientBeforeFirstPullFromPositionIsServedMySQL` (the first binlog at an event boundary); a blocking dump waits and then gets the stored events from its start point byte for byte, a non-blocking one ends with EOF (Hrvoje's tickets 38 and 26) | ✅ (PBT-054, PBT-055) |
| D29 | `PullStopsPromptlyWithIdleSourceMySQL`: SIGTERM to a caught-up pull with an idle source and `connection.read_timeout` 10 / 30 s, with or without a blocking dump client: exit 0 within 4 s, the storage matches the server (Hrvoje's ticket 43) | ✅ (PBT-056) |
| D30 | `storage_property_test::RecoveredEncryptedBinlogNeverReusesKeystream`: encrypted storage, A recorded, B written without its metadata (simulated crash: the metadata put back), reopen (recovery truncates B), C written (differs from B in at least 4 bytes); the keystream (ciphertext XOR plaintext) at the overlapping offsets must differ (Hrvoje's ticket 32) | ✅ (PBT-057) |
| D31 | `S3UploadVolumeIsLinearMySQL`: fetch into S3 through a proxy that counts the bytes and PUT requests sent; one binlog of 20 - 50 transactions of 4 - 16 KB, checkpoint_size none / 1 / 4K / 16K / 64K: uploaded <= 3 x stored + 16 KiB per possible flush (Hrvoje's ticket 17) | ✅ (PBT-058) |
| D32 | `ReadOnlyCommandsLeaveStorageUnchangedMySQL`: after fetch (file or S3), 1 - 4 of `list` / `search_by_timestamp` / `search_by_gtid_set` with the writer's configuration or one with encryption added (another KEK) / another data cipher / other checkpoint settings / another log level: every object stays byte-identical; the commands may fail but not crash (Hrvoje's ticket 28) | ✅ (PBT-059) |
| D33 | `LargeEventsAreStoredAndServedMySQL`: one row of 1 MB / 16.7 MB / 16,777,100 / 16.8 MB / 20 MB (max_binlog_size 1 GiB): fetch stores it byte for byte, a non-blocking dump from the listener receives every stored event byte for byte (Hrvoje's ticket 10) | ✅ (PBT-060) |
| D34 | `ReconnectAfterRotationKeepsFirstBinlogServableMySQL`: GTID-mode pull on an empty storage, the first binlog with 0 or 1 transaction, pull idle 2.5 s, its connection to the source down (proxy) during `FLUSH BINARY LOGS` + 1 - 3 operations, back up; a non-blocking dump from the first binlog at 4 succeeds and receives the source's gtid_executed (forces the Jenkins #28 sequence) | ✅ (PBT-043) |
| D35 | `ReplicaOfPositionStorageOfGtidSourceMySQL`: D7 (a position-based gtid_mode=ON replica of the listener catches up) with a position-mode storage of the gtid_mode=ON source (Hrvoje's ticket 30) | ✅ (PBT-061) |
| D36 | `ConnectionFailureIsExplainedInLogMySQL`: fetch with a wrong password / a port nothing listens on / ssl verify_ca with another CA / an account requiring TLS with ssl disabled fails within 60 s (exit code != 0, no crash) and its log names the reason (Hrvoje's ticket 47); `NormalClientDisconnectIsNotAnErrorMySQL`: 1 - 3 dumps ended normally leave no error-level line in pull's log (Hrvoje's ticket 42) | ✅ (PBT-063, PBT-064) |
| D37 | `storage_property_test::CrashWhileCreatingLaterBinlogIsRecovered`: `CrashWhileCreatingBinlogIsRecovered` with the interrupted binlog 2 - 4 sequence numbers after the last complete one (PBT-062 without MySQL) | ✅ (PBT-062) |
| D38 | `ListenerRecoversFromDescriptorExhaustionMySQL`: pull's soft RLIMIT_NOFILE lowered (prlimit) to its open descriptors + 8 - 64; that many + 1 - 64 idle connections to the listener that never log in, held 0 - 2 s, closed; the limit kept or restored; a non-blocking dump from the first binlog succeeds within 15 s and pull is still running (Hrvoje's ticket 55, High) | ✅ (PBT-065) |
| D39 | `storage_property_test::StorageStartedWithoutEncryptionKeepsEncrypting`: an encrypted storage (any compatible KEK / data cipher) with 1 - 2 binlogs, reopened with the keyring but without `storage.encryption`: it refuses to start, or the next 1 - 2 binlogs are still encrypted and read back (Hrvoje's ticket 54, High). `EncryptionCanBeToggledButNeedsTheKek` -> `EncryptionCanBeEnabledButNeedsTheKek` (off -> on only; decision 2026-11-16: switching off silently is a bug) | ✅ (PBT-066) |
| D40 | Integrity of encrypted binlogs (Hrvoje's ticket 53, PBS-126): `storage_property_test::TamperedEncryptedBinlogIsDetected` (1 - 4 bytes after the magic XORed with a non-zero mask in the ciphertext file: a restarted storage must not return the changed data without an error); `EncryptedBinlogStrippedOfEncryptionIsNotServed` (a binlog after an encrypted one replaced with same-size plaintext and its `encryption` record removed: not served without an error); `mysql_property_test::ListenerDoesNotServeCorruptedEventsMySQL` (one body byte of a stored event changed: pull refuses the storage or a non-blocking dump does not receive the event) | ✅ (PBT-067, PBT-068) |
| D41 | `SourceChangeIsNotFollowedSilentlyMySQL`: after a fetch, the source resets its binary logs or fetch is pointed at a different (never replicated) server; 1 - 6 operations and 1 - 30 rows on it; fetch either refuses and leaves the storage as it was, or exits 0 with the storage an exact copy of the current source (Hrvoje's ticket 25, High) | ✅ (PBT-069) |
| D42 | `GtidDumpSkippingDamagedTransactionFailsCleanlyMySQL`: GTID-mode storage; one stored untagged GTID_LOG event's transaction_length made 1 - 64 bytes too long (CRC32 recomputed; XORed into the ciphertext when encrypted); a COM_BINLOG_DUMP_GTID whose set holds that GTID: pull keeps running and serving, and the dump ends with an error or sends only stored events (Hrvoje's ticket 39, the GTID-mode trigger; the crash is fixed upstream, so no known_bugs row - a failure is triaged when seen) | ✅ (passes, Jenkins #33) |
| D43 | `storage_property_test::PurgeWithFailedDeleteIsRecovered`: 2 - 4 binlogs, purge up to binlog k while the delete of one purged binlog's data or metadata file fails (the object replaced by a non-empty directory for the purge only, then put back): the storage opens, holds the binlogs before or after the purge and accepts a new binlog (Hrvoje's ticket 33, fixed upstream in 9989a4a - a regression guard; InterruptedPurgeIsRecoveredMySQL covers a killed purge) | ✅ (first run pending) |
| D44 | `storage_property_test::StorageFilesAreNotWorldAccessible`: umask 000 / 002 / 022 / 027, a storage (plain or encrypted) with 1 - 3 binlogs: no storage object has permissions for others or group write (Hrvoje's ticket 56, Medium) | ✅ (PBT-070) |
| D45 | `storage_property_test::StorageNeverWritesThroughSymlinks`: an open storage with 1 - 2 binlogs; symlinks to files outside the storage planted as the next binlog / its `.json.tmp` / `binlog.index.tmp`; the next binlog written: refused, or written without changing any target and without symlinks left as `binlog.index` or the new binlog's files (Hrvoje's ticket 57, Medium) | ✅ (PBT-071) |
| D46 | `ListenerLogsPerDumpNotPerEventMySQL`: 20 - 80 single-insert transactions fetched; 1 - 3 non-blocking dumps of the whole storage: at most 40 log lines per dump at the default info level (Hrvoje's ticket 45, Medium) | ✅ (PBT-072, fixed by PBS-118) |
| D47 | `ListenerSurvivesLongStatementsMySQL`: a logged-in client of the listener sends SET + a run of 1,000 - 300,000 spaces / tabs / line feeds / carriage returns, or SET @master_heartbeat_period= + digits: pull keeps running and serves a new dump (Hrvoje's ticket 72, High) | ✅ (PBT-073, fixed in dd29e75, passes from #49) |
| D48 | `EditedStoredGtidsDoNotSkipTransactionsMySQL`: rewrite-mode storage of 2 - 6 transactions; 1 - 3 future GTIDs added to the newest binlog's added_gtids; the source commits them (+ 0 - 2): fetch refuses or stores every transaction of the source in the binlog files (Hrvoje's ticket 81, High) | ✅ (PBT-074) |
| D49 | `storage_property_test::ReplacedKekBytesAreRefused`: encrypted storage with 1 - 2 binlogs; the keyring's bytes for the active KEK id replaced; the next binlog written: refused, or readable with the original keyring (Hrvoje's ticket 85, High) | ✅ (PBT-075) |
| D50 | `RewriteFileSizeIsHonouredAcrossFetchesMySQL`: rewrite file_size 1K / 4K; 2 - 8 fetch runs of 1 - 2 transactions of 600 - 5000 bytes each: no transaction but a binlog's first starts at or beyond file_size; the storage holds the server's transactions (found in Jenkins #39) | ✅ (PBT-076; passes in #53 after PBS-165) |
| D51 | `storage_property_test::StrippedEncryptionRecordDoesNotTurnOffEncryption`: encrypted storage with 1 - 2 binlogs; the newest binlog's encryption record removed from its metadata; the writer resumes it and appends 8 - 32 bytes: refused, or not stored in plaintext (Hrvoje's ticket 62, High) | ✅ (PBT-077) |
| D52 | `ListenerLogIsNotForgeableMySQL`: a logged-in client sends a statement / a dump of a binlog name with a line feed / CR LF / lone CR + a forged log line, an ANSI escape, a NUL or 1 MiB of text: pull's log has no forged line, no raw CR / ESC / NUL, no line over 64 KiB (Hrvoje's ticket 92, High) | ✅ (PBT-078) |
| D53 | `GappedGtidsDoNotGrowStorageQuadraticallyMySQL`: 300 - 600 one-row transactions with GTIDs 1, 3, 5, ... (SET gtid_next) on one source binlog; a rewrite-mode storage with file_size 4K holds at most 4 x the source's bytes + 64 KiB (Hrvoje's ticket 88, High) | ✅ (PBT-079) |
| D54 | `CutOffTransactionIsNotStoredMySQL`: a proxy between PBS and the source sends only the first events of one transaction (up to GTID, BEGIN, TABLE_MAP or the first ROWS event), then an EOF packet, a closed connection or half of the next event; the attacked `fetch` or `pull` (checkpoint_size 1) stores only complete transactions of the source, and the next honest `fetch` completes the storage (Hrvoje's ticket 83, fixed by PBS-150: a guard) | ✅ |
| D55 | `LoweredTransactionLengthIsNotStoredMySQL`: the same proxy lowers the transaction's `transaction_length` (CRC32 fixed) to end after one of those events or 1 byte before its true end; the rest is sent, or the dump ends / closes, or the rest of the transaction is left out; the same checks (Hrvoje's ticket 82, High) | ✅ (PBT-080) |
| D56 | `CollectorMemoryDoesNotGrowWithDataMySQL`: the source writes 256 / 384 MiB into one binlog (1 MiB transactions, or one transaction of 1 MiB rows); a fetch of it (no checkpoint settings, checkpoint_size 1M or checkpoint_interval 1s; rewrite file_size 1G) uses at most 96 MiB more peak RSS (VmHWM) than a fetch of one 1 MiB transaction, with ASan's quarantine at 1 MiB; the storage then matches the server (Hrvoje's ticket 87, High) | ✅ (PBT-081) |
| D57 | `UnverifiedSourceIsRefusedByDefaultMySQL`: without an `ssl` section, fetch refuses a source whose identity it has not verified: a certificate of the (untrusted) test CA for 127.0.0.1 or for another name, or no TLS at all (Hrvoje's ticket 60, High). When PBS-134 is fixed, D22's model of the default (preferred) changes with it | ✅ (PBT-082) |
| D58 | `SourceBinlogNamesDoNotTouchOtherFilesMySQL`: position mode; a proxy between PBS and the source (TLS off) renames the source's next binlog in its ROTATE events (size, log_pos, CRC32 fixed) to 'binlog.000001\0.N', 'metadata.json\0.N', 'binlog.index\0.N', 'binlog.000077\nbinlog.N', '...N' or a 3000-byte base name; whatever the fetch through the proxy does, every binlog stored before keeps its data, metadata.json is unchanged, binlog.index only grows, no binlog holds two FORMAT_DESCRIPTION events, the storage still opens and lists no name with a control character, and a direct fetch afterwards does not refuse the storage (Hrvoje's ticket 59, High) | ✅ (PBT-083) |
| D59 | `ReannouncedBinlogGetsNoSecondPreambleMySQL`: the same, the next binlog renamed to the current one (Hrvoje's ticket 69, Medium) | ✅ (PBT-084) |
| D60 | `LowerBinlogSequenceKeepsStorageOpenMySQL`: the same for a storage that starts after the source purged its first binlogs, the next binlog renamed to 'binlog.000002' (Hrvoje's ticket 70, Low) | ✅ (PBT-085) |
| D61 | `BinlogDataIsDurableBeforeItsMetadataMySQL`: fetch (1 - 3 rounds) or pull (1 - 3 workloads, then SIGTERM), both modes, any checkpoint setting, file storage, binlog_server with the LD_PRELOAD library `pbt_fsync_trace` (`tests/property/common/fsync_trace.cpp`, built without sanitizers; ASan gets `verify_asan_link_order=0`), which records every fsync (file, size) and rename (target, the "size" its JSON records) in order: no binlog metadata file is renamed into place recording more bytes than its binlog's data has been synced (what a power loss would otherwise leave: a binlog shorter than its metadata). Guards Hrvoje's ticket 19 (PBS-85, fixed upstream in 2b18690) | ✅ |
| D62 | `gtid_set_property_test::EncodeToShortBufferIsRefused`: encode_to() into a span shorter than calculate_encoded_size() (inside a sentinel-filled buffer) throws and writes nothing behind the span (Manish's finding 9) | ✅ (PBT-086) |
| D63 | `event_property_test::GtidLogBodyFieldsSurviveEncoding`: a gtid_log body constructed with any combination of the optional tail fields equals the body parsed back from its encoding (Manish's finding 13) | ✅ (PBT-087) |
| D64 | `rewriter_property_test::MaterializedFormatDescriptionKeepsItsFooter`: materialize() in any mode keeps a FORMAT_DESCRIPTION event's footer and the result parses as the original (Manish's finding 14) | ✅ (PBT-088) |
| D65 | `util_property_test::SemanticVersionSurvivesEncoding`: a parsed server version (components 0 - 255) survives get_encoded() or is refused (Manish's finding 15) | ✅ (PBT-089) |
| D66 | `util_property_test::HexValueStreamRoundTrip`: every hex_value, the empty one included, reads back from its stream form (Manish's finding 16) | ✅ (PBT-090) |
| D67 | `util_property_test::FailedHexValueAssignmentKeepsValue`: a failed assign() of a malformed even-length hex string leaves the value unchanged (Manish's finding 17) | ✅ (PBT-091) |
| D68 | `util_property_test::DefaultFlagSetIsEmpty`: default-initializing a flag_set in storage filled with a drawn byte zeroes its bits (Manish's finding 18) | ✅ (PBT-092) |
| D69 | `event_property_test::ReadableCrcIsZeroPaddedHex`: get_readable_crc_from_raw() is "0x" and 8 hex digits (Manish's finding 20) | ✅ (PBT-093) |
| D70 | `composite_binlog_name_property_test::PrintingNameKeepsStreamFormat`: printing a binlog name leaves the stream's fill and flags as they were (Manish's finding 21) | ✅ (PBT-094) |
| D71 | `mysql_property_test::SubMillisecondHeartbeatPeriodSendsNoHeartbeatsMySQL`: a caught-up blocking dump with @source_heartbeat_period 1 - 999999 ns gets no heartbeat in 2000 ms idle, the dump is served and pull keeps running (Hrvoje's ticket 75, PBS-155, fixed upstream in 6ce888c: a period below 1 ms means none) | ✅ |
| D72 | `mysql_property_test::LeadingWhitespaceHeartbeatRequestIsHonouredMySQL`: SET @source_heartbeat_period = 250000000 after 1 - 6 spaces / tabs / line feeds / carriage returns is accepted and gives at least 3 heartbeats in 2000 ms idle, never two within 200 ms (upstream dd29e75, PBS-140) | ✅ |
| D73 | `handshake_pattern_property_test` (new executable, Boost::regex): the handshake patterns compiled as network_service.cpp does - `HeartbeatPeriodIsCapturedWhateverTheSpacing` (any whitespace before SET / between words / around '=', any letter case, the period captured as sent), `HandshakePatternsMatchOnlyAtStatementStart` (a statement whose first line is something else followed by a line feed and a handshake statement is not recognized), `LongStatementsAreMatchedWithoutCrashing` (SET + 1,000 - 300,000 whitespace or digits: matched or boost::regex_error, never a crash; Hrvoje's ticket 72) | ✅ (PBT-095) |
| D74 | `rewriter_property_test::TranslatorKeepsEveryDependency`: `transaction_dependency_translator` (upstream PBS-180, b626301) against a history model over 1 - 60 steps (transactions with consecutive or gapped remote sequence numbers, remote / local rotations, reconnections keeping or discarding the last transaction): local sequence numbers continue the local file, and local last_committed is exactly the newest local transaction the remote last_committed (or an earlier connection / remote file / run before a gap) makes it wait for - never less (PBS-180), never more; `TranslatorKeepsDistanceInGapFreeFile` (a gap-free remote file keeps seq - lc, as the commit message says); `CollectorRewriteFlowIsAccepted` now drives one translator per connection as collector_context does and checks every source dependency is kept across 1 - 3 source files and local rotations | ✅ (passes in #50) |
| D75 | `rewriter_property_test::TranslatorRejectsNonIncreasingSequenceNumber` (a remote sequence_number not above the previous one in the same remote file, also across a local rotation, or a last_committed not below it: std::logic_error, the translator does not advance; a new remote file / connection accepts 1 again) and `RewriteRejectsRepeatedSequenceNumber` (a GTID event rewritten twice, or an earlier one of the same remote file, through one translator is refused: the part of Hrvoje's ticket 81 that PBS-180 fixed) | ✅ (passes in #50) |
| D76 | `mysql_property_test::ListenerLoginFailureRevealsNoUserNameMySQL`: 2 - 6 failing logins to the listener (user 'replica', a near miss or another name; wrong or empty password; with / without TLS; with / without the server public key) against a fresh pull and again after a replica has logged in: the same client error both times, with a wrong password the same error whatever the user name, an empty password refused with ER_ACCESS_DENIED_ERROR (1045); the replica still logs in afterwards (Hrvoje's ticket 67, PBS-142, fixed upstream in ffdaf38 - a regression guard) | ✅ (passes in #50) |
| D77 | `mysql_property_test::QuietSourceTransactionIsCheckpointedMySQL`: pull (any mode, file or S3, checkpoint_interval 1s, source read_timeout 10 / 30 s) follows a source that commits, stays quiet 0 - 3000 ms, commits 1 - 3 transactions and stays quiet: 4 s after the last commit, pull still running, the storage holds every source transaction (Hrvoje's ticket 94, PBS-167) | ✅ (PBT-096) |
| D78 | `mysql_property_test::ListenerRefusesLegacyTlsVersionsMySQL`: pull with `replication_source.ssl`, started with the host's OpenSSL configuration or a legacy one (OPENSSL_CONF: MinProtocol TLSv1, SECLEVEL 0); 1 - 4 raw clients send the SSL request and offer exactly one of TLSv1 / TLSv1.1 / TLSv1.2 / TLSv1.3: only TLSv1.2 / TLSv1.3 are negotiated (the offered version), pull keeps running and a dump with ssl-mode required still receives the stored events encrypted (Hrvoje's ticket 77, PBS-153, fixed upstream in 25cadfc - a regression guard) | ✅ (passes in #52) |
| D79 | `mysql_property_test::RewriteRunNeverAppendsToEarlierBinlogMySQL`: GTID (rewrite) storage, file_size 1K / 4K / 64K, 2 - 6 runs (fetch / pull stopped with SIGTERM / pull killed at a random point while transactions arrive): no stored binlog has an event after a ROTATE or STOP; binlogs of earlier runs are unchanged (the last one of a killed run may only lose its unconfirmed tail; a last binlog without events may be continued); a run that stored transactions starts a new binlog and a controlled one ends it with STOP; a final fetch leaves the server's transactions (Hrvoje's ticket 89, PBS-165, fixed upstream in cb2e46c / aaa11e9 - a regression guard) | ✅ (passes in #53) |
| D80 | `mysql_property_test::RewriteGeneratedEventsCarryReplicatedTimestampsMySQL`: rows written with SET timestamp 1 - 30 days in the past, 1 - 3 runs (fetch / pull stopped with SIGTERM), file_size 1K / 4K / 64K: every stored binlog's FORMAT_DESCRIPTION (also its creation timestamp) and PREVIOUS_GTIDS carry the first replicated event's timestamp, its closing ROTATE / STOP the latest timestamp before it; `list` min / max_timestamp = the replicated events' range (Hrvoje's ticket 84, PBS-151 / PBS-132, fixed upstream in 2b818b5 - a regression guard) | ✅ (passes in #53) |
| D81 | `mysql_property_test::RewriteFileSizeIsHonouredAcrossPullReconnectsMySQL`: one pull, rewrite file_size 1K / 4K; 2 - 8 batches of 1 - 2 rows of 600 - 5000 bytes, each followed by a reconnect (2.5 s quiet: read_timeout 1 s, or the server killing the dump thread): no transaction but a binlog's first starts at or beyond file_size; the storage holds the server's transactions (rest of PBT-076, after D50 passed in #53) | ✅ (confirms PBT-076 in #54) |
| D82 | `storage_property_test::KeyringLoadsOnlyIfEveryKeySizeMatchesItsCipher`: a keyring file of 1 - 4 records (ECB / CBC / CTR / GCM ciphers of AES / ARIA / CAMELLIA), each key of the size its cipher needs or of another size (1 - 64 bytes): `keyring_record_collection` loads iff every key size matches; otherwise it fails with "key data length mismatch in keyring record '<id>': <N> bytes, <cipher> needs <M>" for the first invalid record (upstream PBS-160, 488d41c; README: the whole keyring is validated) | ✅ (passes in #55) |
| D83 | `storage_property_test::RepositorySampleKeyringsLoad`: the sample `keyring_data.json` in the repository root and the keyring example in README "Keyring file format" load, and every record's key size matches its cipher (Hrvoje's ticket 52, fixed by PBS-160 - a regression guard) | ✅ (passes in #55) |
| D84 | `mysql_property_test::ListenerAnswersUnknownSystemVariablesLikeMySQL`: a logged-in listener client sends 1 - 3 `SELECT @@global. / @@GLOBAL. / @@<name>` for `rpl_semi_sync_source_enabled`, `rpl_semi_sync_master_enabled` or a random unknown name, then `SELECT @@GLOBAL.SERVER_ID` on the same session: each unknown variable gets 1193 (ER_UNKNOWN_SYSTEM_VARIABLE), SERVER_ID is answered, pull keeps running (Hrvoje's ticket 103, PBS-185) | ✅ (confirms PBT-097 in #55) |
| D85 | `mysql_property_test::ListenerReadsPastBinlogLeftEmptyByCrashMySQL`: position mode, pull running; FLUSH BINARY LOGS, the source killed 0.2 / 1 / 3 s later (no transaction in the new binlog N) and restarted, 1 - 3 rows after the restart (a debug pull that aborts on PBT-035 is started once more): a non-blocking dump from the listener, from the server's first binlog at position 4, ends without an error, reaches the server's newest binlog and sends every transaction the server has (Hrvoje's ticket 107, the reader side of PBT-035 / PBS-72) | ✅ (confirms PBT-098 in #56) |
| D86 | `mysql_property_test::GtidStartValidatesLastBinlogEncryptionMySQL`: GTID (rewrite) mode, encrypted file storage; one fetch of 1 - 4 transactions, then one damage: in the last binlog's `<binlog>.json` the data cipher made CBC or an unknown name, the data IV or the wrapped file key shortened, or (GCM KEK) the GCM tag changed; or (GCM KEK) the keyring's KEK replaced by other bytes under the same id; 1 - 3 more transactions: fetch refuses (exit code != 0, no crash) and writes no new file (Hrvoje's ticket 109, regression from PBS-165) | ✅ (confirms PBT-099 in #58) |
| D87 | `gtid_set_property_test::GnoInt64MaxIsRejectedLikeMySQL`: gno 2^63-1 (MySQL's GNO_END; the largest valid gno is 2^63-2) as a single gno, an interval end or start in GTID set text, in the `gtid` constructor, `gtid_set::add()` and the `add_interval()` upper bound is rejected with std::invalid_argument and leaves the set empty (Hrvoje's ticket 3 / PBS-70, update of 2026-12-04). The reference model keeps 2^63-1 as its bound so the other properties are unchanged | ✅ (PBT-002, confirmed #60) |
| D88 | `mysql_property_test::FailedFirstStartDoesNotLockReplicationModeMySQL`: an empty storage, 1 - 5 operations on the source; the first start fails before storing anything - GTID (rewrite) mode against a gtid_mode OFF source (fetch or pull) or nothing listening on the source port (fetch), either direction gtid -> position or position -> gtid; the storage holds no binlog (premise); fetch with the corrected configuration (the other mode, the real port) succeeds and the storage then matches the source (Hrvoje's ticket 110, PBS-60) | ✅ (confirms PBT-100 in #61) |
| D89 | `mysql_property_test::LoweredTransactionLengthLeavesNoDanglingTransactionMySQL`: the attack of D55 (a lowered `transaction_length`, CRC32 fixed, through the cut proxy; fetch or pull with checkpoint_size 1) in GTID (rewrite) mode; the stub itself is only noted; then one more transaction and fetch without the proxy: when it reports success, no stored binlog ends inside a transaction (GTID event without an XID / COMMIT / DDL in the same file), which mysqlbinlog \| mysql and replicas roll back without an error; then the storage matches the server (Hrvoje's ticket 82 update of 2026-12-07, PBS-148, worse since PBS-165) | ✅ (PBT-080) |
| D9 | `PurgeOnServerMySQL`: `PURGE BINARY LOGS TO` before / after the storage got the binlogs; fetch succeeds exactly when the server still has what the storage needs (position: its newest binlog; GTID: gtid_purged covered; empty storage), else exits 1 leaving the storage unchanged | ✅ |
| D90 | `storage_property_test::EnabledEncryptionAppendsNoPlaintextToOpenBinlog`: a plain storage (position mode) with 1 - 2 binlogs, reopened with a keyring and `storage.encryption` (any compatible KEK / data cipher); the writer resumes the last binlog and appends 8 - 32 bytes: refused, or not stored in plaintext (Hrvoje's ticket 86, PBS-162, Medium; position mode only since PBS-165) | ✅ (confirms PBT-101 in #63) |
| D91 | `mysql_property_test::ClientCommandsDoNotFloodListenerLogMySQL`: one logged-in listener client sends 200 - 1000 commands on one session (COM_PING, SELECT @@GLOBAL.SERVER_ID, or both alternating) at the default info log level: every command is answered, pull keeps running, and its log grows by at most 32 + commands / 10 lines (Hrvoje's ticket 93, Medium: two info lines per command, no limit) | ✅ (confirms PBT-102 in #64) |
| D92 | `mysql_property_test::QueriesKeepPlainStorageUntilEncryptedFetchMySQL`: a plain storage (file or S3, position or GTID mode) queried by 1 - 3 of `list` / `search_by_timestamp` / `search_by_gtid_set` with a keyring and `storage.encryption` added to the configuration stays byte-identical; the next fetch with that configuration (after 1 - 2 transactions, with or without FLUSH BINARY LOGS) succeeds, records "generic" in `metadata.json`, gives every binlog it created encryption envelopes, loses no stored binlog, and a list afterwards changes nothing (upstream PBS-100 / f057bdb on the 0.5 branch, Hrvoje's ticket 28) | ✅ (confirms PBT-059 in #65) |
| D93 | `config_property_test::TelemetrySettingsFollowReadme`: a valid configuration with a `telemetry` section holding any of `enabled`, `path` and the three intervals (`grace_interval`, `scrape_interval`, `history_keep_interval`; values with or without an s / m / h / d suffix, around both bounds, zero, up to the 64-bit limit): the path reads back as written or /usr/local/percona/telemetry/pbs, every interval as its default (5m / 1d / 7d) or clamped into its permitted range (20s .. 2d / 10s .. 7d / 1m .. 7d); a malformed interval (`5x`, `-1`, `1.5h`, `s`, `10 m`, empty, `1ms`, `5M`) or a numeric path is rejected on load (upstream 0.5 README 60764ed / #252; the telemetry_config code is on main) | ✅ (passes in #66) |
| D94 | `cli_property_test::PurgeOfEmptyStorageIsRefused`: an initialized empty storage (position or GTID mode); `purge_binlogs binlog.N` (N 1 - 60) gives status error with "cannot purge: binlog storage is empty" and a failure exit code; `list` afterwards still gives an empty result (upstream 0.5 README 60764ed / #252; the check is on main in storage_core::purge_binlogs()) | ✅ (passes in #66) |
| D95 | `mysql_property_test::ZeroByteMetadataObjectReadsAsEmptyOnS3MySQL`: one fetch stores 1 - 4 transactions in 1 - 3 binlogs on S3 (SeaweedFS, position or GTID mode, plain or encrypted); one binlog's `<binlog>.json` is replaced by an object of 0 bytes through the filer. `list` succeeds and lists every other binlog; `fetch` refuses the storage (exit code != 0, no crash, no object changed); neither reports an S3 InvalidRange error - a zero-byte object must read as empty content (Hrvoje's ticket 115, Low) | ✅ (confirms PBT-103 in #67) |
| D96 | `mysql_property_test::TelemetryWriteDoesNotFollowPlantedSymlinkMySQL`: pull with telemetry on (path in the case directory, grace_interval 20s, scrape_interval 10s); once the first report `<ts>-<tag>.json` exists, the temporary names `<ts>-<tag>.tmp` of the next 50 seconds are planted as symlinks to a file outside the directory (an existing file with mode 0600, or a missing one). After at least one more report attempt the target is untouched (same content and mode; a missing target is not created) and pull keeps running (Hrvoje's ticket 66, Medium) | ✅ (confirms PBT-104 in #69) |
| D97 | `mysql_property_test::PullReconnectToAnotherServerIsNotFollowedMySQL`: one pull (position or GTID mode, any options) reaches the source through a TCP proxy; once it has caught up, the second private server (reset: its own server_uuid and binlog.000001) gets 1 - 6 operations and 1 - 30 rows, the proxy sends new connections to it and closes pull's connection; pull runs on for 8 s while that server gets 0 - 3 more operations. pull may exit (no crash) or keep running; afterwards the storage is still a copy of the original source, or exactly a copy of the new server (Hrvoje's ticket 25 / PBS-141, in-run part, Medium) | ✅ (confirms PBT-069 in #69, minimal case in GTID mode) |
| D98 | `mysql_property_test::ShortS3OutageDoesNotStopPullMySQL`: pull on S3 (SeaweedFS behind a TCP proxy) with checkpoint_size 1 or checkpoint_interval 1s; after it has caught up, S3 is down for 1 - 10 s while the source commits 1 - 5 rows; pull still runs 15 s after S3 is back, catches up with 1 - 4 more operations, stops cleanly and its storage matches the source (Hrvoje's ticket 98 / PBS-176, Medium; D12 keeps the exit after a long outage) | passed in #69 (closed connections, up to 10 s); ✅ confirms PBT-105 in #70 (connection refused) |
| D99 | `mysql_property_test::S3EndpointRegionCanBeConfiguredMySQL`: an S3-compatible endpoint whose server is in region R (eu-west-1, eu-central-1, us-west-2, ap-southeast-2 or garage), emulated by a proxy in front of SeaweedFS that answers a request signed for another region with 400 AuthorizationHeaderMalformed; fetch is tried with R in `storage.region` and as `?region=R` in `storage.uri`: at least one must succeed with every request signed for R and the storage matching the server (Hrvoje's ticket 99 / PBS-186, Medium) | ✅ (confirms PBT-106 in #69) |
| D100 | `mysql_property_test::S3BufferIsNotAccessibleToOtherUsersMySQL`: pull on S3 under umask 000 / 002 / 022 / 027 with storage.fs_buffer_directory naming a missing directory (or one below a missing parent); after pull has caught up and one more row was inserted, the buffer directories PBS created and every buffer file must have mode & 0027 == 0 (Hrvoje's ticket 65, Medium; the foreign-owner part needs a second account and is not covered) | ✅ (confirms PBT-107 in #70) |
| D101 | `mysql_property_test::GtidModeWalkDoesNotStopPullMySQL`: pull in GTID mode against a gtid_mode=ON source; the source walks down to ON_PERMISSIVE / OFF_PERMISSIVE / OFF (0 - 2 GTID rows at ON_PERMISSIVE on the way down, 0 - 3 rows at the lowest mode, anonymous below ON_PERMISSIVE), its dump threads are killed, it stays there 2 - 6 s and steps back up to ON without commits, then rotates and commits 1 - 3 rows; pull must still be running, catch up and hold every GTID transaction (whole stream without anonymous rows, else exactly gtid_executed) (Hrvoje's ticket 102, Medium) | first run pending (PBT-108) |

GTID auto-positioning: the server starts a GTID dump at the newest binlog
whose PREVIOUS_GTIDS is a subset of the client's set, so binlogs without
transactions before that point are not sent. That is MySQL behaviour and
accepted by the oracle. PBT-020 / PBT-033 are tolerated in D1-D5 (exactly
those shapes, noted in the counterexample) and checked strictly by D1a /
D2a, so they do not hide other findings.

Not covered yet (later):
- GTID dumps (COM_BINLOG_DUMP_GTID) from the listener, once it supports
  them (PBT-034);

### Recommended order

1. A1 ✅
2. A2 → A4 → A3 → A5 → A6. These need no infrastructure, are high risk
   (hand-written codecs, crypto offsets) and are cheap.
3. T1 workaround in place (`pbs_test_binsrv`): B1 ✅, then B4, B3, B2,
   A9/A10.
4. Layer C, which reuses B1's generators. ✅
5. Layer D ✅ (first set; see the list of what is not covered yet).

## 5. Results

Findings so far, by severity (scale defined in `known_bugs.md`; the table
there is authoritative):

| Severity | Issues |
|---|---|
| high | PBT-015, PBT-022, PBT-040, PBT-058, PBT-060, PBT-065, PBT-066, PBT-067, PBT-069, PBT-073, PBT-074, PBT-075, PBT-077, PBT-079, PBT-080, PBT-081, PBT-082, PBT-083 |
| medium | PBT-001, PBT-002, PBT-004, PBT-012, PBT-013, PBT-016, PBT-019, PBT-029, PBT-030, PBT-031, PBT-032, PBT-033, PBT-035, PBT-036, PBT-037, PBT-041, PBT-042, PBT-045, PBT-048, PBT-050, PBT-052, PBT-054, PBT-055, PBT-056, PBT-057, PBT-061, PBT-062, PBT-068, PBT-070, PBT-071, PBT-072, PBT-076, PBT-078, PBT-084, PBT-086 |
| fixed | PBT-043 (obsolete since 4717df9, PBS-80 / PBS-98), PBT-039 (upstream PBS-150, 0e45db5), PBT-051 (upstream PBS-120, 1659166), PBT-034 (upstream PBS-10), PBT-026 and PBT-038 (upstream PBS-59), PBT-025 (upstream PBS-29), PBT-024 (upstream PBS-29 part 3, 2d7dc80), PBT-046 and PBT-047 (upstream PBS-31 part 3, 6b0960f), PBT-017 and PBT-044 (upstream PBS-68 / PBS-112, dd136e5) |
| low | PBT-003, PBT-005, PBT-006, PBT-007, PBT-008, PBT-009, PBT-010, PBT-011, PBT-014, PBT-018, PBT-020, PBT-021, PBT-023, PBT-027, PBT-028, PBT-049, PBT-053, PBT-059, PBT-063, PBT-064, PBT-085, PBT-087, PBT-088, PBT-089, PBT-090, PBT-091, PBT-092, PBT-093, PBT-094 |

### GTID sets (prototype run)

The suite has 32 properties, and 13 of them fail. They correspond to 8
distinct defects, all listed in `known_bugs.md` as `PBT-001`…`PBT-008`:
- [medium] PBT-001: the text parser accepts trailing garbage and silently
  drops later UUID sets
- [medium] PBT-002: gno overflow and out-of-range values are accepted
- [low] PBT-003: `add_interval`/`subtract_interval` do not validate the
  upper bound
- [medium] PBT-004: tags are case-sensitive, whereas MySQL lower-cases them
- [low] PBT-005…008: binary decoding creates empty entries, accepts
  intervals MySQL rejects, accepts the nil UUID, and throws `bad_alloc` for
  over-long tags

### Byte-span codecs and cipher context (sandbox run)

`byte_span_codec_property_test` has 31 properties: fixed, packed and
variable-length integers for every integer width, plus raw byte copies.
`cipher_context_property_test` has 14 properties: equivalence with
OpenSSL's EVP API, round trips, CTR random access through
`create_with_offset()`, GCM tampering, and validation. The two suites have
6 new findings, `PBT-009`…`PBT-014`:
- [low] PBT-009: the checked fixed-int functions don't validate the width
- [low] PBT-010: the byte-span copy functions pass a null pointer to
  `memcpy` for empty spans (found by UBSan)
- [low] PBT-011: the CTR offset context doesn't carry into the upper 64
  bits of the IV
- [medium] PBT-012: the CTR offset context rejects mixed-case cipher names
  that storage configuration accepts
- [medium] PBT-013: "supported" legacy ciphers can't be initialised in
  OpenSSL 3
- [low] PBT-014: `create_with_offset(0)` accepts non-CTR ciphers

The packed and variable-length integer codecs matched the MySQL reference
everywhere.

### Binlog names and events (sandbox run)

`composite_binlog_name_property_test` has 6 properties. `event_property_test`
has 12. The event properties cover:
- create → bytes → view → event round trips for 7 event types, both server
  versions, with and without checksums
- common header consistency
- CRC detection of every single-bit corruption
- rejection of truncated and extended events
- parse/encode round trips of mutated bodies
- forward compatibility of tagged GTID events

The two suites have 5 new findings, `PBT-015`…`PBT-019`:
- [high] PBT-015: 7-digit binlog names are rejected
- [medium] PBT-016: base names with line breaks or NUL are accepted
- [high] PBT-017: an unparseable FORMAT_DESCRIPTION server version
  terminates the process
- [low] PBT-018: `create_event<format_description>(include_checksum=false)`
  fails
- [medium] PBT-019: unknown trailing fields in tagged GTID events are
  rejected

From the adversarial review, waiting for later layers:
- `indexed_event_block` loops forever on `event_size < 19` (B4, needs T1)
- `binlog.index` order is not validated (B1)
- 32-bit position truncation for binlogs larger than 4 GiB: the event
  ending at 2^32 is PBT-023; resuming beyond 4 GiB is still open, because
  `collector_context` casts the storage position to 32 bits (B1 / D)
- `last_committed < sequence_number`: `rewriter` rejects violations;
  `reader_context` does not check it (low, MySQL never writes it)

### Encryption, S3, units (sandbox run)

The storage suite grew to 15 properties (`units_property_test` adds 4):
- encryption at rest:
  - the stateful model with every KEK cipher (ECB, CBC, GCM, CTR; AES,
    ARIA, CAMELLIA) and data cipher (128 / 192 / 256-bit CTR);
  - on-disk files decrypted independently with OpenSSL and the envelopes
    in the binlog metadata;
  - random-range reads;
  - the documented ECB/CBC + 192-bit rejection;
  - switching encryption on for an existing storage (switching it off by dropping the section: see D39);
  - refusing to open without the KEK;
- the S3 backend (SeaweedFS): the same stateful model, with and without
  encryption. `run_property_tests.py --s3 auto` (the default) uses
  `PBT_S3_*` or starts SeaweedFS with `extra/qa/seaweedfs.sh`, then stops
  and wipes it. `--s3 off` skips these properties. A missing endpoint is
  reported as an infrastructure error (`PBT_INFRA:`), not as a finding;
- `size_unit` / `time_unit` (A9): the documented spellings, 64-bit
  overflow and the rejection of anything else;
- a long `checkpoint_interval`.

Encryption, S3 and the unit parsers matched their documentation.
There is 1 new finding:
- [low] PBT-028: a `checkpoint_interval` of 106752 days or more overflows
  the nanosecond clock duration, and every transaction is then flushed
  immediately. This is undefined behaviour.

### First full-scale QA run (asan_gcc14-ubsan, `--cases-scale 1`)

Earlier QA runs used `--cases-scale 0.1`. At the full case count,
`event_property_test::FormatDescriptionMutationsRoundTrip` found one more
defect:
- [low] PBT-027: re-encoding a parsed event keeps its old CRC footer, so a
  FORMAT_DESCRIPTION whose `server_version` has bytes after the NUL is
  re-encoded with an invalid checksum. No production path is affected.

Nightly runs should use scale ≥ 1; scale 0.1 is a smoke test.

### Storage (sandbox run)

`storage_property_test` is the first suite linked against
`pbs_test_binsrv`. That is a test-only library that compiles the
`binlog_server` sources (except `src/app.cpp`) a second time. It is the T1
workaround: no server change, and the source list, include directories and
link libraries are read from the `binlog_server` target.

The suite has 10 properties, all on the filesystem backend in a temporary
directory under the run directory:
- a stateful model of open / write / flush / discard / close / restart,
  checking the reported state after every step and the bytes on disk after
  every restart;
- the documented `fetch_event_block()` contract;
- the `purge_binlogs()` contract;
- purged GTIDs across a restart;
- crash recovery:
  - unrecorded bytes at the tail are truncated;
  - other size mismatches are rejected;
  - a crash while a binlog is being created;
- `querying_only` mode with broken metadata;
- `indexed_event_block` splitting;
- `indexed_event_block` on damaged data, run in a forked child with a
  50 ms timer and default signal handlers.

There are 3 new findings, `PBT-024`…`PBT-026`:
- [low] PBT-024: after a restart `get_purged_gtids()` returns the first
  binlog's added GTIDs instead of its previous GTIDs
- [low] PBT-025: `indexed_event_block` loops forever (Debug: aborts) on an
  `event_size` of 0 and indexes "events" of 1..18 bytes. A damaged stored
  binlog makes the 'pull' source hang and exhaust memory.
- [medium] PBT-026: a crash while a new binlog is being created leaves an
  unlisted binlog file, and the storage can no longer be opened

From the review, not turned into properties yet:
- `close_binlog()` with an incomplete transaction keeps its timestamps for
  the next binlog (Debug: an assert in `open_binlog`). The collector closes
  only at a transaction boundary, so this is unreachable today.
- `querying_only` mode calls `binlog_records_.front()` after every record
  was dropped for broken metadata (`storage_core.cpp`, end of
  `load_and_validate_binlog_metadata_set`). This is undefined behaviour,
  but harmless with libstdc++, because the vector keeps its memory and
  the destroyed optional reads as empty. The property passes, ASan
  included.
- `binlog.index` order, base names and the `previous_gtids` chain are not
  validated when loading. This is only reachable with a damaged storage.
- The filesystem backend never fsyncs streamed binlog data, only metadata
  and the index. After a power loss the metadata can be larger than the
  file, which is rejected. This needs layer D / fault injection (T3).
- Timestamp 0 (epoch) is ignored by `ctime_timestamp_range`. The model
  draws timestamps ≥ 1.

### Stream state machine and rewriter (sandbox run)

`tests/property/common/event_stream.hpp` models what the MySQL dump thread
sends (checked against `rpl_binlog_sender.cc` of MySQL 8.4):
- one to three binlog files, each with an artificial ROTATE,
  FORMAT_DESCRIPTION and PREVIOUS_GTIDS_LOG;
- transactions with GTID_LOG, ANONYMOUS_GTID_LOG or GTID_TAGGED_LOG plus
  opaque events, and ROTATE / STOP / nothing at the end of a file;
- server versions that only go up across files;
- per-file CRC32 or none;
- for the footer of the artificial ROTATE: the client setting first, then
  the previous FORMAT_DESCRIPTION;
- resuming inside a file in both replication modes: the pseudo
  FORMAT_DESCRIPTION with log_pos 0, and the stale FORMAT_DESCRIPTION CRC
  sent with `binlog_checksum=NONE`.

`reader_context_property_test` has 5 properties:
- valid streams are accepted with the expected `info_only` / boundary /
  GTID / sequence number after every event;
- 18 kinds of single violations are each rejected at or after the
  violating event, with `std::logic_error`;
- the preamble ends at a transaction boundary;
- artificial GTID events are rejected;
- positions wrap at 4 GiB.

`rewriter_property_test` has 8 properties:
- byte-level oracles for `materialize` / `materialize_and_relocate` /
  `rewrite`;
- sequence number renumbering;
- GTID_TAGGED_LOG `transaction_length` adjustment;
- a model of `collector_context` in rewrite mode (one `reader_context`
  per connection, generated preamble, file switching at
  `rewrite.file_size`).

There are 4 new findings, `PBT-020`…`PBT-023`:
- [low] PBT-020: `is_at_transaction_boundary()` is false after the preamble
  of a new binlog, so it is not checkpointed until the first transaction
- [low] PBT-021: the artificial flag is accepted on GTID events
- [high] PBT-022: rewrite mode with `verify_checksum = false` stops at the
  first transaction of every connection. Found with the collector model;
  confirm against a real server (layer D).
- [low] PBT-023: the event that ends exactly at 4 GiB is rejected

Not modelled, so for later:
- MySQL skipping transactions in GTID mode. The client already has them,
  and heartbeats are skipped (`MYSQL_RPL_SKIP_HEARTBEAT`). The next event's
  position then jumps, which `reader_context` rejects outside rewrite
  mode. That is expected for a source with the same file layout, but it
  needs a decision for failover to a source with a different layout (D).
- Reconnects in the collector model (fresh context, non-empty storage)
  (B / D).
- Transactions larger than 4 GiB are rejected ("too large"). MySQL itself
  recommends `max_binlog_cache_size` ≤ 4 GiB, so this is documented, not
  tested.

### Configuration and command line (sandbox run)

`config_property_test` (A10) builds valid configurations from the README
reference (every section, optional keys present or absent, file and S3
backends, rewrite and encryption) and applies one rule violation at a time
(missing required key, wrong JSON type, number out of range, unknown enum,
host / port / DNS combinations, rewrite in position mode, `file_size`
< 1024, malformed checkpoint values, non-CTR ciphers). All valid
configurations load and all 5000 single violations are rejected, and
`get_masked_uri()` never contains the key id or secret. Two gaps:
- [medium] PBT-029: `rewrite.base_file_name` is not validated on load
  (`""`, `a/b`, `/abs`); the collector fails only at the first transaction.
- [medium] PBT-030: unknown / misspelled keys are silently ignored, so
  `storage.encrypton` means plaintext binlogs.

`cli_property_test` (layer C) runs the real binary on generated storages.
`list`, `search_by_gtid_set` and `purge_binlogs` agree with the README
model (minimal covering set in storage order, "cannot be covered" for
purged / unknown GTIDs, purge up to but not including the given binlog, the
last binlog kept). Malformed GTID sets and binlog names are always rejected
with `status: error`. Two findings:
- [medium] PBT-031: `search_by_timestamp` returns binlogs without events
  (min timestamp 1970-01-01) for every query.
- [medium] PBT-032: invalid ISO timestamps are normalised instead of
  rejected (`T25:00:00` is the next day 01:00, `T14:60:00`, date only, `/`
  separators).

### MySQL server (sandbox run, MySQL 8.0.46)

All layer D properties pass apart from three known shapes:
- [low] PBT-020 seen for real: a `fetch` that ends before the first
  transaction of the newest binlog stores it as the 4-byte magic. In GTID
  mode this binlog is never completed (the next dump starts at a newer
  binlog after a rotation).
- [high] PBT-022 confirmed: rewrite mode with `verify_checksum = false`
  stops at the first transaction ("extra bytes in the gtid_log event
  body").
- [medium] PBT-033 (new): GTID mode, the storage has a binlog up to its
  last transaction, the server rotates: the next `fetch` / `pull` never
  stores that binlog's ROTATE (auto-positioning starts at the new binlog),
  so the stored file is 44 bytes shorter than the server's. MTR
  `resume_streaming` runs this sequence but does not compare files.

- [medium] PBT-033 also with a server shutdown: the old binlog's final
  STOP is never stored in GTID mode (D8).
- [medium] PBT-034 (new): a MySQL replica cannot replicate from the
  listener: its I/O thread stops at "get the value of SERVER_ID variable
  from source ... Syntax error" (the listener answers only a few fixed
  statements, no COM_REGISTER_SLAVE / COM_BINLOG_DUMP_GTID).
  `mysqlbinlog`-style dumps work, and D6 shows they are exact.
- [medium] PBT-035 (new): the server is killed while its newest binlog has
  no transaction; fetch / pull from it then opens the next binlog with the
  old preamble still pending: Debug builds abort (assertion
  `incomplete_transaction_timestamps_.is_empty()`, `storage.cpp:138`),
  Release builds give the next binlog the old binlog's `min_timestamp`.

Byte-for-byte copies otherwise hold in position and GTID mode with every
checkpoint setting, through rotations, large and compressed transactions,
repeated fetches, `pull` killed with SIGKILL at random points, server
restarts and crashes during `pull`, and binlogs purged on the server. The
listener serves exactly the server's event stream from any position. The
same holds with the S3 backend (fetch, repeated fetch, `pull` killed and
restarted, the listener serving from S3): no S3-specific difference found.

### After the rebase on upstream main (PBS-10: replica support in the listener)

Upstream added the required `replication_source.server_id` /
`server_uuid` keys and the optional `auth_rsa_private_key`, and the
listener now always runs `caching_sha2_password` full authentication (its
auth cache is a stub), so clients without TLS need the RSA key. The tests'
configurations were updated (that, not a product change, caused the 28
"new issues" of the first run after the rebase).
- [fixed] PBT-034: a position-based MySQL replica now replicates from the
  listener (D7 passes). GTID replicas are documented as not supported yet.
- [medium] PBT-036 (new): `server_uuid` with upper-case hex digits is
  accepted, although the README says only the lowercase form is
  (`is_canonical_uuid()` uses `isxdigit`).
- `config_property_test` covers the new keys (valid values load, malformed
  UUIDs, an empty `auth_rsa_private_key`, wrong types are rejected).

### Encrypted storage with MySQL (sandbox run)

No encryption-specific difference: decrypted stored binlogs are
byte-identical to the server's in every MySQL property, and the listener
serves exactly the server's events from an encrypted storage. Two known
bugs showed up in MySQL properties for the first time (the new encryption
draw changed the generated sequences):
- [medium] PBT-026 with the real binary: `pull` killed while it creates a
  new binlog cannot be restarted ("storage is not empty but does not
  contain binlog index"). This was the cause of the earlier `FLAKY`
  `KilledPullResumesMySQL` failures on QA.
- [medium] PBT-035 through a server crash right after `FLUSH BINARY LOGS`
  (`ServerRestartDuringPullMySQL`).

### S3 outages (expected behaviour, agreed with the project)

PBS relies on the AWS SDK's retries; there is no application-level loop
that waits for S3 to come back. After the SDK gives up (about 20-25 s in
the sandbox):

| Where S3 fails | What happens |
|---|---|
| Reading binlogs from S3 to serve a replication client | The exception is logged and that client's session is closed. The process keeps running (if the collector does not fail too); the client must reconnect. |
| Collecting binlogs from MySQL and writing them to S3 | The error is logged, the process stops and exits with a failure exit code. |
| Reading S3 during startup | Startup fails, the process exits with a failure exit code. |

D12 checks exactly this, plus that the storage stays consistent (a fetch
after the outage resumes and matches the server). All three properties
pass (sandbox). The README does not describe it yet (todo.md T8).

Observation (not filed as a bug, within the agreed behaviour): the
listener runs every session on the one `io_context` thread of `pull` and
reads S3 synchronously, so while the SDK retries one session's read (an
outage), every other replication client waits too; new sessions work again
once the SDK gives up on that read. The D12 serving property therefore
retries its dump after the outage (up to the SDK give-up time).

- [medium] PBT-037 (new, found while writing D12): the listener answers
  invalid dump requests (unknown binlog, position beyond the end, position
  inside an event) with a dropped connection or an empty successful dump
  instead of MySQL's error 1236 (D13).

### GTID_MODE other than ON (sandbox run)

No new finding. Position-mode storages are byte-for-byte copies with
anonymous transactions and across GTID mode changes; a GTID-mode storage
against a server that is not in ON fails cleanly with the server's error
("cannot start in AUTO_POSITION mode ...", exit code 1, storage
unchanged); a GTID_MODE=OFF replica replicates from a position-mode
storage. PBT-026 (`pull` killed while creating a binlog) also shows up in
`KilledPullResumesGtidOffMySQL` (covered by the `KilledPullResumes*MySQL`
row).

Test fix from the debug asan+ubsan sandbox run:
`ListenerServesServerEventsOnS3MySQL` failed once because the listener sent
3 events fewer than the server. The workload's final insert had itself
rotated the binlog (max_binlog_size 4096), so the newest binlog had no
transaction and was stored as the 4-byte magic only (PBT-020, known). The
listener cannot send a preamble it does not have. The listener properties
now add small inserts until the newest server binlog has a transaction,
which the property's comment already intended.

### Event variety and network faults (sandbox run)

No new finding. Binlogs with `binlog_checksum=NONE` (also switched back and
forth), statement / mixed format events, XA, PARTIAL_UPDATE_ROWS, MyISAM
transactions, LOAD DATA and large compressed transactions are stored byte
for byte, served by the listener, applied by a replica of the listener and
rewritten in rewrite mode. `fetch` exits with code 1 on every fault that
hits it, `pull` reconnects after each one.

One difference that is not a bug, tolerated by the listener properties: in
a `binlog_checksum=NONE` binlog, the CRC32 field of the artificial
FORMAT_DESCRIPTION at the start of a dump (log_pos 0) is sent unchanged by
MySQL, so it no longer matches the event, while PBS recomputes it. Nobody
verifies that field, because the event itself says the binlog has no
checksums.

QA run (Percona Server 8.4.10, asan+ubsan): all D15 / D16 properties pass.
A test fix came out of it: the oracle's binlog reader required 24 bytes for
every checksummed event, but only a FORMAT_DESCRIPTION has the extra
algorithm byte; a STOP event (graceful server restart) is 23 bytes.

### Full disk (sandbox run)

Two new findings:

- [high] PBT-039: `fetch` without checkpointing exits with code 0 ("successfully fetched everything") when writing the fetched events fails. They are written by the storage's destructor, which discards the exception, after the success has been logged. The storage stays consistent but does not hold what was fetched. `pull`, and `fetch` with checkpointing, report the error.
- [medium] PBT-038: a write that fails while a new binlog is created leaves the binlog without its `binlog.index` entry; the next start refuses the storage ("storage is not empty but does not contain binlog index"). Same end state as PBT-026, reached through an error PBS handles itself.

`pull` on a full disk stops with exit code 1 in every case seen.

### Several processes on one storage (sandbox run)

- [high] PBT-040: a second writer on the same storage corrupts it in every run (6 of 6 runs of 40 cases): an earlier binlog's metadata stuck at 4 bytes, an encrypted binlog's magic encrypted with the other process's key, or a storage the next start refuses. Both processes often exit with code 0. Timing-dependent, so Hegel reports it as flaky.
- `list` while `pull` writes: consistent results, but about 1 in 5000 calls fails, because the file backend lists a `*.tmp` object that `pull` renames before `list` reads its size. That is PBT-042 (medium), first seen in QA run 20261026-124550.

### Failover (sandbox run)

- Rewrite mode continues across a failover in every case (also when the replica is ahead of the storage). Without checksum verification it fails at the first transaction, which is the known PBT-022.
- [medium] PBT-041: plain GTID mode either continues correctly (about half of the cases) or fails. When the new primary's binlog numbering is behind the old source's, the failing fetch first appends the new primary's binlog after the stored ones, and from then on neither server can resume the storage.
- A replica that lacks the storage's last transaction is accepted or refused cleanly.
- Position mode refuses a failover cleanly (exit code 1, storage unchanged) in every case.

### After the rebase onto PBS-59 (QA run)

Upstream PBS-59 (9989a4a) recovers, at startup, the objects that an interrupted binlog creation or purge leaves behind. `CrashWhileCreatingBinlogIsRecovered` and `DiskFullLeavesStorageConsistentMySQL` pass, including the saved failing examples, so PBT-026 and PBT-038 are marked `fixed`. Their rows now report a regression if the failures come back. PBT-040 (second writer) and PBT-041 (failover in plain GTID mode) are different problems and still fail.

### Recovery after interrupted operations (sandbox run)

No new finding. With the PBS-59 recovery, purges killed before or after the commit, and on a full disk, leave either all binlogs or all but the purged ones, with no leftovers. A fetch killed while it creates the first binlog is repaired; the states seen were no objects, only `metadata.json`, a `metadata.json.tmp`, and a binlog with `binlog.index.tmp`. Unindexed objects are handled as the README describes.

### After the rebase onto PBS-29 part 1 (sandbox run)

Upstream c31c880 changed two storage APIs: `fetch_event_block()` now returns a result type (full, truncated, EOF of an older binlog, EOF of the newest one) and throws for invalid requests, and `indexed_event_block`'s accessors were renamed. `storage_property_test` was adapted, and `FetchEventBlockFollowsContract` now models the new contract. The same commit fixed PBT-025: an event size below the common header is now rejected with an exception.

PBT-041 now also shows up in `FailoverToLaggingReplicaIsCorrectOrRefusedMySQL`, in a worse form: the fetch from the lagging new primary reports success after appending an out-of-order binlog, `list` then reports an empty storage, and no later fetch works.

### Live clients of the listener (sandbox run)

No new finding in 40 + 25 cases (file backend) and 8 cases (S3). Clients that join an empty storage, are cut inside an event, or lose the listener when pull is killed or stopped all resume at the right event, and their combined streams equal the stored binlogs. A real replica, also with `replica_net_timeout` = 2 s (it reconnects whenever the listener is idle, as no heartbeats are sent), catches up with the source. Note: the listener serves only flushed data (it polls the storage every 500 ms), so without checkpointing, clients see new events only when pull flushes (rotation, reconnect, stop).

QA run 20261026-151405 (11f3a5a, asan_gcc14-ubsan) found PBT-043 (high, new): in GTID mode a pull killed before the first transaction of a new binlog leaves that binlog as the 4-byte magic (PBT-020); after a rotation the listener cannot serve it ("Failed to fetch preamble block from storage") and every client that starts at it or passes through it is disconnected for ever, real replicas included. Reproduced 3 of 3 in the sandbox with the run's counterexample (S3), and with the file backend against MySQL 8.0.46. The other failure of that run was a test problem: the listener port (20000 + pid % 20000) can fall into Linux's ephemeral port range and be taken by an outgoing connection ("bind: Address already in use"); the port is now 20000 + pid % 12000.

Cross-check with another team member's findings showed that a dump from a position inside an event aborts `pull` (SIGABRT) since upstream c31c880. `ListenerRejectsInvalidDumpRequestsMySQL` saw the same requests, but Hegel shrank every run to its simpler "unknown binlog" counterexample (PBT-037), which hid the crash. The process check is now its own property, `ListenerSurvivesInvalidDumpRequestsMySQL`, which fails in the sandbox on every run: PBT-044 (high).

### TLS connections to MySQL (sandbox run)

`TlsSettingsAreHonouredMySQL` passes (180 cases): every SSL mode, CA, client certificate, TLS version and cipher setting behaves as the MySQL client library prescribes, failures are clean (exit code 1, nothing stored), and the server confirms the encryption of PBS's own session. Two things worth knowing:

- libmysqlclient checks the certificate chain whenever `ssl.ca` is set, also with `ssl.mode` = `preferred` or `required`: an unrelated CA makes the connection fail. The `mysql` command line client, which the README links for these options, drops the CA in these modes (with a warning) and connects. PBS follows the library; the property expects that. Worth a sentence in the README.
- README bug: the `<connection.tls>` reference documents `<connection.tls.ca>` with the description of `--tls-ciphersuites`; the key is `ciphersuites` (`easymysql/tls_config.hpp`, and the README's own example). Combined with PBT-030 (unknown keys are ignored), a configuration written from the reference sets nothing and gets no error.

`UnencryptedFirstLoginWorksMySQL` finds PBT-045 (medium): without TLS, `fetch` / `pull` cannot log in as a `caching_sha2_password` account the server has not cached yet (no RSA public key requested). Same as Hrvoje's ticket 23. `TlsSettingsAreHonouredMySQL` logs the account in once with the RSA key first, so that it tests the TLS settings alone.

### After the rebase onto PBS-29 part 2, PBS-30 and PBS-31 part 1 (sandbox run)

Upstream added `COM_BINLOG_DUMP_GTID` handling (PBS-29 part 2), heartbeats on idle blocking dumps (PBS-30) and TLS for the replication source listener (PBS-31 part 1). Test changes:

- `indexed_event_block` now indexes by event or by transaction; `get_number_of_events()` is `get_number_of_matching_events()` (the single-buffer constructor indexes by event, as before).
- `replication_source.require_secure_transport` is a new required key, with an optional `replication_source.ssl` section (`cert`, `key`, both non-empty) that is required when it is `true`. The fixed test configurations set it to `false`; `config_property_test` draws it, adds the `ssl` section, and checks the new rules (missing section with `true`, empty `cert` / `key`). An empty `auth_rsa_private_key` is now rejected only when secure transport is not required.
- The `PBT-042` row also matches "list during pull failed": when Hegel reports the race as flaky, the report has no counterexample text to match.

Sandbox (release, MySQL 8.0.46): all properties run; no new issue, no regression. Not covered yet: GTID-based replicas of the listener, heartbeats, and listener TLS.

### GTID dumps, heartbeats and listener TLS (sandbox run)

GTID dumps work: `GtidDumpSendsMissingTransactionsMySQL` and `GtidReplicaOfListenerMatchesSourceMySQL` pass (the listener starts every GTID dump at the first stored binlog and skips the client's transactions; MySQL starts at the newest binlog that is still needed, which the property does not require). Heartbeats with the v2 flag and real replicas with a heartbeat period work (`IdleDumpSendsHeartbeatsMySQL`, `ReplicaReceivesHeartbeatsMySQL`); this covers the heartbeat part of Hrvoje's ticket 20. New findings:

- PBT-046 (high): with `replication_source.ssl` the listener advertises TLS but has no TLS handshake (PBS-31 part 1 adds the configuration only), so every client that requests TLS - including `mysqlbinlog` and `mysql` with their default ssl-mode PREFERRED - fails to connect.
- PBT-047 (medium): `require_secure_transport` is not enforced; a client without TLS gets the binlog events.
- PBT-048 (medium): heartbeats are always HEARTBEAT_LOG_EVENT_V2, also for clients without `USE_HEARTBEAT_EVENT_V2`.

Not checked (MySQL behaviour PBS does not implement yet, marked TODO in `sender_context::get_event()`): a GTID dump from a client that has GTIDs the storage does not have (MySQL: error 1236), and a GTID dump from a position-mode storage.

### After the rebase onto PBS-29 part 3, PBS-31 parts 2/3, PBS-41, PBS-55, PBS-83, PBS-108..110 (QA run 20261106-130738)

- Configuration: `instance.local_settings_path` is a new required key and `telemetry` is on by default; the test configurations were adapted.
- Recovery (PBS-109/110, e2fdd50): a next-binlog object, or a first-binlog object whose metadata names no events, is a leftover only if it holds no events (data of at most 4 bytes, metadata `size` 4); a metadata-only object with empty metadata is garbage too. `UnindexedObjectsFollowTheRulesMySQL` reported this as a new failure; it is a behaviour change, and the property now models the new rules (the README's "Storage consistency checks" does not describe the size condition yet).
- [fixed] PBT-024 (2d7dc80): the purged GTIDs are now the first binlog's `previous_gtids`.
- [fixed] PBT-046, PBT-047 (6b0960f): the listener performs the TLS handshake and enforces `require_secure_transport`.
- New PBT-049 (low): with `require_secure_transport` the listener refuses a client without TLS by closing the connection, without error 3159 (ER_SECURE_TRANSPORT_REQUIRED); the client reports "Lost connection" and a replica retries for ever. Same as Hrvoje's ticket 48.
- PBT-041: `FailoverToLagging` passed in QA and in the sandbox, `FailoverGtidMode` still fails in the sandbox (the refused fetch appends a 4-byte binlog), so the row stays open.
- PBT-039 still fails although Hrvoje's ticket 18 (double write after a failed write) was fixed by PBS-83 (c48510f).

### Heartbeats after a rotation and unservable GTID dumps (sandbox run, D26 / D27)

Rebased onto dd136e5 (PBS-68 / PBS-112: no `noexcept` on functions that throw on malformed event data; may fix PBT-017 and PBT-044, to be confirmed by the next QA run).

- PBT-050 (medium): `HeartbeatsContinueAfterRotationMySQL` - after `FLUSH BINARY LOGS` with a quiet source the caught-up dump gets no heartbeat (0 in 3000 ms with a 250 ms period), because the new binlog holds only the magic and the sender cannot generate a heartbeat before it has read its preamble. Same as Hrvoje's ticket 40.
- PBT-051 (high): `GtidDumpMissingPurgedIsRefusedMySQL` - a client whose GTID set lacks purged transactions is served (MySQL: error 1236), so a replica silently misses them.
- PBT-052 (medium): `GtidDumpAheadOfSourceIsRefusedMySQL` - a client with GTIDs of the source's UUID the source never executed is served (MySQL: error 1236).
- `GtidDumpAfterPurgeMatchesMySQL` passes: after the same purge on both, servable GTID sets (also with GTIDs of an unknown UUID) get the same transactions from the listener and from MySQL. Note: `purge_binlogs <name>` removes `<name>` too, `PURGE BINARY LOGS TO <name>` keeps it.

### First Jenkins run (ps80 "PBS property based tests" #24, asan_gcc14-ubsan, PS 8.4.10-10)

205 properties, 156 passed, 49 failed: 48 known, 1 new, 0 regressions, 6 possibly fixed.

- [fixed] PBT-017 and PBT-044 (dd136e5, PBS-68 / PBS-112): both properties pass, `FormatDescriptionWithOddServerVersionNeverAborts` also with 300 cases in the sandbox.
- Possibly fixed but kept open: PBT-032 (fails again in the sandbox, 2 of 3 runs of 100 cases), PBT-043 and PBT-035 (need a rare sequence), PBT-041 (`FailoverToLagging` passes, `FailoverGtidMode` still fails).
- New PBT-053 (low): `ListDuringPullIsConsistentMySQL` - `pull` exited with code 1 and an empty log (flaky). Reproduced in the sandbox as `list` failing with "cannot rename instance id tmp file": two processes that load the configuration for the first time together race on the fixed name `instance_id.tmp` (PBS-41). `ConcurrentFirstLoadsAgreeOnInstanceId` (`config_property_test`) reproduces it with 2 threads. `pull_process` now keeps pull's stdout / stderr in `pull-output.log` and prints it when pull exits on its own (an error before the file logger exists, or a sanitizer report, was lost in `/dev/null`).
- D26 / D27 fail as in the sandbox (PBT-050, PBT-051, PBT-052); `GtidDumpAfterPurgeMatchesMySQL` passes.

### Clients before the first pull, stopping with an idle source (sandbox run, D28 / D29)

- PBT-054 (medium): `ClientBeforeFirstPullIsServedMySQL` - a dump of binlog.000001 at 4 that connects while the storage is empty is disconnected ("Lost connection"), blocking or not (Hrvoje's ticket 38, regression since c31c880). With no binlog name the same blocking dump waits and gets every stored event (checked with the drawing restricted to that case).
- PBT-055 (medium): `ClientBeforeFirstPullFromPositionIsServedMySQL` - the same for binlog.000001 at 126 (Hrvoje's ticket 26, PBS-96).
- PBT-056 (medium): `PullStopsPromptlyWithIdleSourceMySQL` - read_timeout 10 s: pull exits 8.2 s after SIGTERM, with or without a connected client (Hrvoje's ticket 43, PBS-116).
- `pbs_options::read_timeout` sets `connection.read_timeout` (default 1 s as before).

### Jenkins run #25 (asan_gcc14-ubsan, PS 8.4.10-10, 35e0917)

209 properties, 155 passed, 54 failed, all known; 0 new, 0 regressions; possibly fixed PBT-043, PBT-035, PBT-041 (rare sequences, kept open).

- D28 / D29 fail as in the sandbox (PBT-054, PBT-055, PBT-056; pull stopped 8205 ms after SIGTERM).
- PBT-053: pull's captured stdout shows "cannot open path for fsync: No such file or directory" while it loads the configuration - the instance_id.tmp race also hits the fsync of the temporary file. `ConcurrentFirstLoadsAgreeOnInstanceId` fails with the same message.
- PBT-032 fails again (it had passed by chance in #24).
- PBT-040 showed another symptom: with two writers a stored binlog differs from the server's from offset 0.

### Encryption keystream and S3 upload volume (sandbox run, D30 / D31)

- PBT-057 (medium): `RecoveredEncryptedBinlogNeverReusesKeystream` - after a simulated crash (data written, metadata not), recovery truncates and the next data is encrypted with the same keystream at the same offset (4 of 4 differing bytes; Hrvoje's ticket 32).
- PBT-058 (high): `S3UploadVolumeIsLinearMySQL` - checkpoint_size 1: 85797 stored bytes, 929461 uploaded in 44 PUTs (10.8x); 64K checkpoints on 600 KB: 4.8x (Hrvoje's ticket 17, PBS-82). `tcp_proxy` now counts the bytes and PUT requests it forwards to the upstream server.

### Read-only commands and large events (sandbox run, D32 / D33)

- PBT-059 (low): `ReadOnlyCommandsLeaveStorageUnchangedMySQL` - `list` with encryption added to the configuration rewrites `metadata.json` (Hrvoje's ticket 28).
- PBT-060 (high): `LargeEventsAreStoredAndServedMySQL` - a 16,800,048-byte event is stored correctly by fetch, but the listener drops the session when it reaches it (system:90, EMSGSIZE; Hrvoje's ticket 10, PBS-76).

### Jenkins run #28 (asan_gcc14-ubsan, PS 8.4.10-10, 2e0a300)

213 properties, 153 passed, 60 failed: 59 known, 1 new, 0 regressions; possibly fixed PBT-040, PBT-035 (timing / rare).

- D32 / D33 fail as in the sandbox (PBT-059, PBT-060).
- New: `ReplicaReceivesHeartbeatsMySQL` - the replica did not catch up in 30 s (GTID mode, no checkpointing, `FLUSH BINARY LOGS` + 1 insert). Not reproduced in the sandbox (MySQL 8.0.46, 6 replays). Triaged as PBT-043 reached without a kill: an idle pull's reconnect skips binlog.000001, which stays stored as the magic (PBT-020), and the listener fails at it (analysis of the Jenkins report, likely). The property now prints the listener log, the replica's coordinates and the storage when it fails, to confirm it next time.

### First binlog skipped by a reconnect; position storage of a GTID source (sandbox run, D34 / D35)

- PBT-043 confirmed without a kill: `ReconnectAfterRotationKeepsFirstBinlogServableMySQL` fails in its first case (binlog.000001 stored as 4 bytes, binlog.000002 449 bytes, a dump from binlog.000001:4 gets "Lost connection"). This is the sequence of the `ReplicaReceivesHeartbeatsMySQL` failure of Jenkins #28, now forced on MySQL 8.0.46 too.
- PBT-061 (medium): `ReplicaOfPositionStorageOfGtidSourceMySQL` - the replica refuses to start: "the source has GTID_MODE = OFF and this server has GTID_MODE = ON" (Hrvoje's ticket 30, PBS-102).
- `replica_of_listener_matches_source()` takes a `position_storage` flag.

### Jenkins run #29 (asan_gcc14-ubsan, PS 8.4.10-10, 716a224)

215 properties, 154 passed, 61 failed: 60 known, 0 new, 1 regression; possibly fixed PBT-043 (LiveClients*, ReplicaReceivesHeartbeats), PBT-041 (both failover properties).

- D34 / D35 fail as in the sandbox (PBT-043 confirmed without a kill, PBT-061).
- The regression: `DiskFullLeavesStorageConsistentMySQL` - after a full disk (limit 0) while creating binlog.000003 next to binlog.000001 (GTID mode: auto-positioning skipped the binlogs without transactions), fetch fails for good with "storage contains an object that is not referenced in the binlog index". The recovery only knows the binlog that follows the last indexed one. Not a code regression: PBS-59's fix (PBT-038) does not cover this sequence. New PBT-062 (medium), listed before the PBT-038 row.

### Interrupted creation of a later binlog; diagnostics in the log (D36 / D37, written after the sandbox reset)

The sandbox lost its builds and MySQL instances (2026-11-13); these properties were syntax-checked with GCC 14 (Boost 1.83 headers, hegel-cpp 0.13.1, reflect-cpp 0.22.0) but not run. The known_bugs rows (PBT-062 for the storage property, new PBT-063 / PBT-064) follow Hrvoje's tickets 47 / 42 and the code; the first Jenkins run confirms them.

### Jenkins run #30 (asan_gcc14-ubsan, PS 8.4.10-10, 2032940, on upstream 2b18690)

218 properties, 156 passed, 62 failed: 62 known, 0 new, 0 regressions; possibly fixed PBT-040, PBT-043, PBT-051, PBT-035, PBT-062, PBT-041.

- D36 / D37 fail as expected: `CrashWhileCreatingLaterBinlogIsRecovered` confirms PBT-062 without MySQL; PBT-063 (smallest case: a wrong password, no "Access denied" in the log) and PBT-064 confirmed.
- Upstream PBS-120 (1659166) fixes PBT-051 (row set to `fixed`). It also refuses a dump of a binlog the storage does not have with error 1236, also while the storage is empty: PBT-054 / PBT-055 now fail with "Could not find first log file name in binary log index file" instead of "Lost connection" (open question below); PBT-037 now fails only for a position inside an event.
- Upstream PBS-85 (2b18690) fsyncs binlog data before its metadata (Hrvoje's ticket 19).
- The other possibly fixed rows need rare sequences or timing and stay open.

### Listener descriptor exhaustion (D38, first of Hrvoje's open High tickets)

Hrvoje's open High tickets not yet covered by our properties: 53 (encrypted data not authenticated), 54 (storage started without an encryption section writes plaintext), 55 (EMFILE ends the accept loop), 39 (the second trigger, GTID mode). 25 is partly covered by D23 (PBT-041). D38 automates 55 end to end against the real `pull` (syntax-checked only). Ticket 53: D40 (PBT-067 storage integrity, PBT-068 sender CRC32). Ticket 54: decided (2026-11-16) to treat it as Hrvoje does - D39 (PBT-066); `EncryptionCanBeToggledButNeedsTheKek` now checks only switching encryption on and is renamed `EncryptionCanBeEnabledButNeedsTheKek`.

### Jenkins run #32 (asan_gcc14-ubsan, PS 8.4.10-10, 8108d2e; #31 did not compile)

223 properties, 155 passed, 68 failed: 67 known, 1 new, 0 regressions; possibly fixed PBT-043, PBT-035, PBT-062, PBT-041.

- #31 failed to build: `-Werror=useless-cast` in D38 (`static_cast<rlim_t>` of a `std::size_t`). Syntax checks now use the flags of `cmake/compiler_warnings.cmake`.
- D38 / D39 / D40 fail as expected (PBT-065, PBT-066, PBT-067 x 2, PBT-068); `EncryptionCanBeEnabledButNeedsTheKek` passes.
- The new issue: `FailoverGtidModeIsCorrectOrRefusedMySQL` - fetch from the promoted replica exits with code 0 but does not store its transaction (stored `<source>:1-4`, expected also `<new primary>:1`). No PBS change since #30; triaged as PBT-041 (silent data loss variant), second known_bugs row; the property now notes list before / after, the new primary's binlogs and the binlog_server log when it happens.
- PBT-040 (`SecondWriterKeepsStorageConsistentMySQL`) fails again.

### Hrvoje's High tickets 25 and 39 (D41)

- Ticket 25 (the storage does not record its source): D41 `SourceChangeIsNotFollowedSilentlyMySQL`, PBT-069. `FailoverPositionModeIsRefusedMySQL` passes because the promoted replica's binlog.000001 rarely reaches the stored offset; D41 draws the new source's workload so that it does or does not.
- Ticket 39 (dump from a position inside an event): the crash is fixed upstream (dd136e5), `ListenerSurvivesInvalidDumpRequestsMySQL` passes; the open part (the position is not refused with error 1236) is PBT-037 (`ListenerRejectsInvalidDumpRequestsMySQL`, "inside an event"). Its GTID-mode trigger (a damaged transaction_length in a stored GTID event, skipped by a GTID dump) is D42; the crash it caused is fixed by the same change, so D42 is expected to pass unless the skip streams bytes from inside an event.

### Jenkins run #33 (asan_gcc14-ubsan, PS 8.4.10-10, aa366f8)

225 properties, 155 passed, 70 failed: 69 known, 1 new, 0 regressions; possibly fixed PBT-043, PBT-035, PBT-062, PBT-041.

- D41 confirms PBT-069 in its first case: position mode, 1 insert fetched, RESET BINARY LOGS AND GTIDS, 1 insert (the new binlog.000001 has the same 450 bytes): fetch resumes at binlog.000001:450 and exits 0; the storage keeps the old server's binlog.000001.
- D42 (`GtidDumpSkippingDamagedTransactionFailsCleanlyMySQL`) passes: Hrvoje's ticket 39 GTID trigger is fixed (pull survives, no bytes from inside an event are sent).
- The new issue: `IdleDumpSendsHeartbeatsMySQL` - 0 heartbeats in 3000 ms (period 1000 ms) for a blocking dump at the end of binlog.000001 when the newest stored binlog.000002 is only the magic (PBT-020 after a size rotation). Same cause as PBT-050 (Hrvoje's ticket 40); known_bugs row matching only failures where PBT-020 was tolerated.
- `FailoverGtidModeIsCorrectOrRefusedMySQL` fails in its refused variant again (PBT-041).

### Coverage of Hrvoje's fixed High tickets (2026-11-17)

Hrvoje's High tickets fixed upstream before our properties could find them are guarded by passing properties: 2 (checkpoint settings ignored) by `StorageMatchesModel` (checkpoint_size drawn, flushes expected); 21 (the listener ignored the requested binlog / position) by `ListenerServesServerEventsMySQL` (a dump from any stored event equals MySQL's); 27 (no artificial ROTATE into a binlog without events) by the `LiveClientsFollowPull*` clients, which require that ROTATE; 33 (a purge that cannot delete every file) by `InterruptedPurgeIsRecoveredMySQL` (killed purge) and D43 (failed delete). Not covered: 19 (data not fsynced before its metadata - needs a power loss) and 9 (closed as not a bug: purging while a writer runs is unsupported).

### Hrvoje's Medium tickets 45, 56, 57 (D44 - D46); ticket 19 on the todo list

- D44 / D45 / D46 automate tickets 56 (file modes), 57 (symlinks) and 45 (log volume); new PBT-070 / 071 / 072, expected to fail.
- Ticket 19 (binlog data not synced before its metadata): `todo.md` T10 - a call-order check with strace or an LD_PRELOAD shim (Hrvoje used an fsync fault-injection shim and a simulated end state; nobody has simulated a power loss).
- Hrvoje's other open Medium tickets not automated yet: 34 (use-after-free in the AWS SDK on the final S3 upload after errors; not seen in our S3 outage properties), 41 (a transaction of 4 GiB or more), 51 (0.4.x configuration after an upgrade).

### Rebase on upstream dd6b598: GTID mode is rewrite mode (2026-11-20)

Upstream 4717df9 (PBS-80, PBS-98) makes `<replication.rewrite>` mandatory in gtid mode and forbidden in position mode (every operation validates the configuration); dd6b598 (PBS-118) moves per-event log lines to debug (Hrvoje's ticket 45, our PBT-072). The suite is adapted:

- storage / cli properties: GTID configurations get `rewrite` (base name `binlog`, file_size 1G; the storage's base name must match it - `validate_rewrite_base_file_name()`).
- config properties: the generator always adds `rewrite` in gtid mode; a new violation "no rewrite section in gtid mode".
- MySQL properties: `draw_options()` gives every GTID storage a rewrite section (base `rw`, file_size 1G / 16K / 64K) with checksum verification (without it is PBT-022). `require_storage_matches_server()` checks GTID storages transaction by transaction (`require_storage_holds_server_transactions()`: the server's transactions in order, exactly once, event by event except log_pos and CRC32, list previous / added GTIDs chained up to gtid_executed). Varied workloads leave out `SET GLOBAL binlog_checksum` in GTID mode (`for_options()`). Properties that compare with the server's binlog names / positions run in position mode only (D6 `ListenerServesServerEvents*`, D28 `ClientBeforeFirstPull*`, `ListDuringPullIsConsistentMySQL`); replicas and dumps of an empty storage start at `first_binlog_of_empty_storage()` (rw.000001 in GTID mode); `SearchByGtidSetMatchesServerMySQL` locates GTIDs in the stored binlogs; `PurgeOnServerMySQL` checks GTID storages append-only (tolerance `server_purged`).
- known_bugs: PBT-033 (GtidResumeStoresRotateEvent) and PBT-041 (the three failover rows) set to fixed as obsolete - GTID mode without rewrite no longer exists; a failure of these properties now is a rewrite-mode issue (reported as a regression).
- New for Hrvoje's significant tickets: D47 (72, a long SET crashes pull), D48 (81, rewrite mode trusts the stored GTID set), D49 (85, KEK bytes not bound to the id). Ticket 73 (failed final flush reported as success) is our PBT-039 (`DiskFullFetchSucceedsOnlyWhenCompleteMySQL`).

### Jenkins run #36 (asan_gcc14-ubsan, PS 8.4.10-10, bc0f764 on upstream dd6b598)

232 properties, 135 passed, 97 failed: 68 known, 28 new, 1 regression; possibly fixed PBT-043 (ReplicaReceivesHeartbeats, ReconnectAfterRotation), PBT-072, PBT-059.

- The 28 new issues and the regression (GtidResumeStoresRotateEventMySQL, PBT-033) are all test-harness problems of the rewrite adaptation, fixed in the working tree:
  - 26: the GTID event's last_committed / sequence_number (MySQL's logical clock, per binlog file) differ - rewrite mode recomputes them for its own files. `normalized_transactions()` now leaves those 16 bytes out of GTID_LOG / ANONYMOUS_GTID events and compares only the type of tagged GTID events.
  - `ReplicaOfListener*`: the replica named rw.000001 before pull had stored it (1236, PBT-054). `first_binlog_for_replica()` commits one transaction and waits until the storage lists its first binlog (also used by LiveClients and ReplicaReceivesHeartbeats).
  - `S3OutageWhileServingKeepsPullRunningMySQL`: compares with the server's own dump - position mode only.
  - `InterruptedPurgeIsRecoveredMySQL`: needs several stored binlogs - 4K rewrite files in GTID mode, and more rows until there are two.
- D44, D45, D47, D48, D49 confirm PBT-070, 071, 073 (pull dies after a 40,029-byte SET statement), 074, 075. D46 passes: PBT-072 fixed by PBS-118 (dd6b598).
- The failover properties pass in rewrite mode (PBT-041 obsolete as expected).

### Jenkins run #39 (asan_gcc14-ubsan, PS 8.4.10-10, cd2b614 on upstream dd6b598)

232 properties, 157 passed, 75 failed: 69 known, 6 new, 0 regressions; possibly fixed PBT-043 (LiveClients*, ReplicaReceivesHeartbeats, ReconnectAfterRotation), PBT-035, PBT-062, PBT-050.

- The harness fixes of #36 hold: the transaction comparison, GtidResumeStoresRotateEvent (PBT-033 obsolete, passes), the replica tests.
- New, a product bug: `InterruptedPurgeIsRecoveredMySQL` (GTID, rewrite 4K) still had one stored binlog after 20 fetch runs of one 5000-byte row each - rewrite mode does not rotate on the first transaction after a reconnect. New PBT-076 (medium) and D50 `RewriteFileSizeIsHonouredAcrossFetchesMySQL`.
- New, PBT-069: `FailoverPositionModeIsRefusedMySQL` - fetch followed the promoted replica (exit 0) because the storage's newest binlog.000002 is magic only (PBT-020) and the replica has a binlog.000002 too. Second known_bugs row for PBT-069.
- New, test premises (fixed): `UnindexedObjectsFollowTheRulesMySQL` (purge_binlogs of the only stored binlog - "target is the current tail binlog file"), the three D27 properties `GtidDump{AfterPurgeMatches,MissingPurgedIsRefused,AheadOfSourceIsRefused}MySQL` ("fewer than 2 binlogs"), `InterruptedPurgeIsRecoveredMySQL`. `apply_multi_binlog_workload()` now ends its segments with 5000-byte rows and these tests use rewrite file_size 1K in GTID mode (a stored binlog per row); D27 writes one 5000-byte row per source binlog and purges the source up to the first binlog whose previous GTIDs equal the stored binlog's.

### Jenkins run #40 (asan_gcc14-ubsan, PS 8.4.10-10, e64c5b8 on upstream 0e45db5)

233 properties, 161 passed, 72 failed: 70 known, 1 new, 1 regression; possibly fixed PBT-039, PBT-043 (3 properties), PBT-069 (the failover row), PBT-035, PBT-062, PBT-050.

- Upstream 0e45db5 (PBS-150, Hrvoje's ticket 83: an EOF mid-transaction left fragments in rewrite mode) also moves the final flush of fetch into the collector, before it reports success: `DiskFullFetchSucceedsOnlyWhenCompleteMySQL` passes, PBT-039 (= Hrvoje's 73) set to fixed.
- D50 confirms PBT-076 (with file_size 1K a transaction starts at rw.000001:1040). D27 (`GtidDump*`) and `InterruptedPurgeIsRecoveredMySQL` pass their premises now; `GtidDumpAheadOfSourceIsRefusedMySQL` fails as PBT-052 in rewrite mode too.
- New, test: `UnindexedObjectsFollowTheRulesMySQL` planted binlog.000004 next to rw.* binlogs (a foreign name, correctly refused). It now names the planted objects with the storage's own base name.
- Regression reported for PBT-044 (`ListenerSurvivesInvalidDumpRequestsMySQL`) is not PBT-044: pull exited at its first start with "bind: Address already in use" on the listener port (something already listened there). `listener_port()` now picks, once per process, a pid-derived port that nothing listens on (and the next one, for D18), and the binaries are started with PR_SET_PDEATHSIG(SIGKILL) so that none outlives a killed test process.

### Jenkins run #41 (asan_gcc14-ubsan, PS 8.4.10-10, 329c656 on upstream 0e45db5)

233 properties, 164 passed, 69 failed: 69 known, 0 new, 0 regressions; possibly fixed PBT-040, PBT-043 (3 properties), PBT-069 (failover row), PBT-035, PBT-062, PBT-050.

- The #40 test fixes hold (listener port, PR_SET_PDEATHSIG, UnindexedObjects base name).
- PBT-043 / 050 / 062 / 035 possibly fixed for the third run in a row: their GTID-without-rewrite sequences no longer exist; PBT-020 (magic-only binlog) still occurs in position mode, so they stay open for now.
- Closed after the run (2026-11-24, user decision): PBT-043 as obsolete (all three rows; GTID mode without rewrite no longer exists), and the GTID-only row of PBT-062 (`DiskFullLeavesStorageConsistentMySQL`). PBT-062 itself stays open: the storage-level `CrashWhileCreatingLaterBinlogIsRecovered` still fails. PBT-050 stays open: only its `IdleDumpSendsHeartbeatsMySQL` row passed, the main property `HeartbeatsContinueAfterRotationMySQL` still fails.

### Jenkins run #42 (asan_gcc14-ubsan, PS 8.4.10-10, 23d39d5 on upstream 0e45db5)

236 properties, 163 passed, 73 failed: 73 known, 0 new, 0 regressions; possibly fixed PBT-069 (failover row), PBT-035, PBT-050 (IdleDumpSendsHeartbeats row).

- D51 - D53 confirm Hrvoje's tickets 62, 92 and 88 in their first run: PBT-077 (8 appended bytes stored in plaintext after the encryption record was removed), PBT-078 (a line feed in a statement forges a log line), PBT-079 (300 gapped transactions, 85 KB at the source, stored as 507 KB in 111 binlogs).
- PBT-040 (two writers) fails again after passing in #41.

### Jenkins run #43 (asan_gcc14-ubsan, PS 8.4.10-10, aba066d on upstream 0e45db5)

238 properties, 163 passed, 75 failed: 75 known, 0 new, 0 regressions; possibly fixed PBT-069 (failover row), PBT-050 (IdleDumpSendsHeartbeats row).

- D55 confirms Hrvoje's ticket 82 (PBT-080) in its first case, in position mode with `pull`: with transaction_length 923 lowered to 79, the storage keeps the GTID event alone as the whole transaction (1 event of 5) and pull exits 1.
- D54 (connection ends inside a transaction: EOF packet, close, half an event) passes: the guard of Hrvoje's ticket 83 (PBS-150) holds.
- PBT-035 is reached again through `ServerRestartDuringPullMySQL` (the `storage.cpp:138` assertion after a server crash right after FLUSH BINARY LOGS).
- `ListDuringPullIsConsistentMySQL` fails through PBT-053 (pull exits 1 on a fresh instance id) instead of PBT-042.
- PBT-040 now fails in GTID mode ("stored rw.000001: event size 0 at offset 4").

### Jenkins run #44 (asan_gcc14-ubsan, PS 8.4.10-10, c387d40 on upstream 0e45db5)

240 properties, 164 passed, 76 failed: 75 known, 1 new (a test premise, fixed), 0 regressions; possibly fixed PBT-069 (failover row), PBT-035, PBT-042, PBT-050 (IdleDumpSendsHeartbeats row), PBT-053.

- D56 confirms Hrvoje's ticket 87 (PBT-081) in its first case: without checkpoint settings, fetching 256 MiB of 1 MiB transactions from one source binlog raises the peak RSS from 125 to 641 MiB.
- D57 confirms Hrvoje's ticket 60 (PBT-082) in its first case: without an `ssl` section, fetch accepts a certificate from a CA it was not told to trust and exits 0.
- New, a test premise: `UnindexedObjectsFollowTheRulesMySQL` drew "next binlog with metadata 'with events'", but the metadata copied from the newest binlog recorded 4 bytes (that binlog was stored as its magic only, PBT-020), so PBS rightly removed the objects as garbage. A metadata file "with events" now records 1004 bytes when the newest binlog's records only the magic.

### Jenkins run #46 (asan_gcc14-ubsan, PS 8.4.10-10, 88cc334 on upstream 0e45db5)

244 properties, 164 passed, 80 failed: 79 known, 1 new (a test premise, fixed), 0 regressions; possibly fixed PBT-069 (failover row), PBT-035, PBT-050 (IdleDumpSendsHeartbeats row).

- D58 - D60 confirm Hrvoje's tickets 59, 69 and 70 in their first case (position mode, the next binlog renamed by the proxy, fetch exits 0 each time): 'binlog.000001\0.000002' truncates binlog.000001 from 452 to 125 bytes (PBT-083); the current binlog announced again gets a second FORMAT_DESCRIPTION (PBT-084); 'binlog.000002' after binlog.000005 is stored and the next fetch refuses the storage (PBT-085).
- New, a test premise: D61 drew a workload without operations in GTID mode, so fetch stored nothing and no metadata was written ("2 fsync calls, 0 metadata renames"); its 7 earlier cases passed, so the trace library works and found no ordering problem. Every round now commits at least one transaction.
- `ListDuringPullIsConsistentMySQL` fails again through PBT-053.

### Jenkins run #47 (asan_gcc14-ubsan, PS 8.4.10-10, 5ac89b9 on upstream 0e45db5)

244 properties, 165 passed, 79 failed: 79 known, 0 new, 0 regressions; possibly fixed PBT-069 (failover row), PBT-035, PBT-050 (IdleDumpSendsHeartbeats row) - the same three as in #46, again because the runs did not draw the sequences that reach them; PBT-050 and PBT-069 still fail through other properties.

- D61 (`BinlogDataIsDurableBeforeItsMetadataMySQL`, guard for Hrvoje's ticket 19 / PBS-85) passes a whole run (32 s) after the premise fix: no binlog metadata was renamed into place before its data was synced. Ticket 19 now counts as guarded.
- No upstream change since 0e45db5; the run verifies pbt-init-tomislav 5ac89b9 (the D61 premise fix and the automation scripts).
- Same failing set as #46; messages that changed are other counterexamples of the same rows. Worth noting: PBT-022 (`CollectorRewriteFlowIsAccepted`) now fails on a gtid_tagged_log event ("invalid serializable_field_size") instead of a gtid_log one; PBT-040 (`SecondWriterKeepsStorageConsistentMySQL`) as "stored rw.000001: binlog magic" instead of a failing fetch; PBT-053 (`ConcurrentFirstLoadsAgreeOnInstanceId`) as "cannot open path for fsync" instead of a failed rename.
- Bookkeeping: the "First run pending." notes of PBT-065 - PBT-068 (and the plan's "first run pending" marks of PBT-062 - PBT-068) were stale; they are replaced with the counterexamples of #47.

### Jenkins run #48 (asan_gcc14-ubsan, PS 8.4.10-10, a23d9d6 on upstream 0e45db5)

Started by hand after the Manish commit. 253 properties, 166 passed, 87 failed: 87 known, 0 new, 0 regressions; possibly fixed PBT-040, PBT-069 (failover row), PBT-035, PBT-050 (IdleDumpSendsHeartbeats row), all still open.

- D62 - D70 all fail on their first run as expected: PBT-086 - PBT-094 confirmed (the "First run pending." notes are replaced with the counterexamples, see known_bugs.md).

### Jenkins run #49 (asan_gcc14-ubsan, PS 8.4.10-10, bf8979d on upstream 6ce888c)

First run with upstream PBS-140 (a95936c / dd29e75: the listener matches the handshake statements with Boost.Regex, leading whitespace before SET tolerated) and PBS-155 (6ce888c: a heartbeat period below 1 ms means no heartbeats). 258 properties, 171 passed, 87 failed: 87 known, 0 new, 0 regressions.

- PBT-073 (Hrvoje's ticket 72) is fixed: `ListenerSurvivesLongStatementsMySQL` passes (15 cases, up to 300,000 bytes); its only row, so the issue is closed (fixed in dd29e75).
- D71 `SubMillisecondHeartbeatPeriodSendsNoHeartbeatsMySQL` passes (28 s): Hrvoje's ticket 75 is fixed and now guarded.
- D72 `LeadingWhitespaceHeartbeatRequestIsHonouredMySQL` and D73 `HeartbeatPeriodIsCapturedWhateverTheSpacing` / `LongStatementsAreMatchedWithoutCrashing` pass.
- D73 `HandshakePatternsMatchOnlyAtStatementStart` fails as expected: PBT-095 (low) confirmed, "SELECT 1\nSET @master_heartbeat_period = 1000000000" is recognized as a heartbeat request (Boost.Regex `^` matches after a line feed).
- PBT-086 - PBT-094 fail again as in #48.
- Possibly fixed (kept open, not drawn this run): PBT-069 (failover row), PBT-032 (`MalformedArgumentsAreRejected`, failed in #48), PBT-035, PBT-050 (IdleDump row; the rotation row still fails).
- Changed messages: `ListDuringPullIsConsistentMySQL` matched PBT-042 ("list during pull failed") instead of PBT-053 (#48); PBT-040 fails again after passing in #48.

### Jenkins run #50 (asan_gcc14-ubsan, PS 8.4.10-10, 931e310 on upstream ffdaf38)

- 263 properties: 174 passed, 89 failed, all of them known. No new issues and no regressions.
- This is the first run with upstream PBS-180 (b626301) and PBS-142 (ffdaf38).
  - The rewriter properties adapted to the translator pass. CollectorRewriteFlowIsAccepted still fails, first on PBT-022, as before.
  - The storage model with the restored last sequence number passes: StorageMatchesModel, EncryptedStorageMatchesModel and StorageMatchesModelOnS3.
- D74 passes: TranslatorKeepsEveryDependency and TranslatorKeepsDistanceInGapFreeFile.
- D75 passes: TranslatorRejectsNonIncreasingSequenceNumber and RewriteRejectsRepeatedSequenceNumber. This guards the part of Hrvoje's ticket 81 that PBS-180 fixed. PBT-074 still fails, so it stays open.
- D76 passes: ListenerLoginFailureRevealsNoUserNameMySQL, 10 cases. Hrvoje's ticket 67 (PBS-142) is fixed and guarded.
- Failing again after "possibly fixed" in #49:
  - PBT-032: MalformedArgumentsAreRejected, an invalid ISO timestamp accepted.
  - PBT-035: ServerRestartDuringPullMySQL, the same `storage::open_binlog()` assertion, now at storage.cpp:141.
  - Both depend on which input the run draws.
- Possibly fixed, kept open, because their other rows still fail:
  - PBT-069: FailoverPositionModeIsRefusedMySQL passed; SourceChangeIsNotFollowedSilentlyMySQL fails.
  - PBT-050: IdleDumpSendsHeartbeatsMySQL passed; HeartbeatsContinueAfterRotationMySQL fails.
- Changed messages:
  - ListDuringPullIsConsistentMySQL matched PBT-053 ("pull exited on its own"), as in #48. In #49 it matched PBT-042.
  - PBT-040 failed on the server's binlog list rather than on the stored file contents.
  - PBT-058 failed with 8.6 MB uploaded for 373 KB stored (checkpoint_size 4K).

### Manish's findings automated and his list retired (2026-11-30)

D62 - D70 cover the nine of Manish's ten remaining findings that code can check (finding 19 is a wrong comment in reader_context.hpp). Each is a unit-level property of src/util, src/binsrv/gtids or src/binsrv/events, with a known_bugs row PBT-086 - PBT-094 marked "First run pending.": the code still has every defect. New executable `util_property_test` (binsrv::lib_util). His static PDF list is no longer compared on the dashboard: the issues that matched only his findings (PBT-001, 004, 012, 018, 029) are listed as found only by us, with a note naming his finding.

### Upstream PBS-180 and PBS-142 (2026-12-02, pbt-auto/2026-12-02)

- percona/main 6ce888c..ffdaf38: b626301 (PBS-180: in rewrite mode the
  remote last_committed is translated by the new
  `transaction_dependency_translator` instead of keeping the distance;
  a remote sequence_number that does not increase within a remote binlog
  file is an error; `storage` starts from the metadata's last
  sequence_number) and ffdaf38 (PBS-142: once the authentication cache is
  populated the listener tries fast authentication for every user name and
  falls back to full authentication; an empty password gets
  ER_ACCESS_DENIED_ERROR right away).
- Fixed for PBS-180: `rewriter::rewrite()` takes the translator, so the
  rewrite properties now prime a translator (a reconnection plus 0 - 6
  earlier transactions of the same remote file) and check the rewritten
  pair against it; `RewriteRelocatesNonGtidEvents` checks the translator
  does not advance; the storage model of `storage_property_test` restarts
  from the newest binlog's last_sequence_number instead of 0.
- Added D74 - D76. Hrvoje's ticket 81 (PBT-074) is only partly fixed:
  repeated sequence numbers are refused (D75), arriving GTIDs are still
  not compared with the stored ones, so PBT-074 stays open. Hrvoje's ticket
  67 is guarded by D76.

### Hrvoje's ticket 94 automated (2026-12-03, pbt-auto/2026-12-03)

- No upstream change (percona/main still ffdaf38).
- Added D77 `QuietSourceTransactionIsCheckpointedMySQL` (H#94, PBS-167):
  `storage::write_event()` is the only place that checks
  `checkpoint_interval`, so a transaction that arrives less than the
  interval after the last checkpoint stays in the event buffer while the
  source is quiet. The property uses a long source read_timeout (10 / 30 s)
  so that pull's reconnect does not write the buffer. Expected to fail:
  known_bugs row PBT-096 (medium); confirmed in Jenkins #51.

### Jenkins run #51 (asan_gcc14-ubsan, PS 8.4.10-10, 42d6898 on upstream ffdaf38)

- 264 properties: 175 passed, 89 failed, all of them known. No new issues and no regressions.
- D77 confirms PBT-096 (Hrvoje's ticket 94, PBS-167) in its first case: position mode, checkpoint_interval 1s, S3 storage (encrypted, AES-128-CTR), source read_timeout 10 s; one insert, pull, then one more insert with no quiet gap. 4 s after the last commit, with pull still running, the storage held binlog.000001 at 450 bytes while the server's was 742 bytes: the second transaction was still in the event buffer. Shrinking stopped after 300 s (slow MySQL cases); the shrunk case is the same without encryption.
- Possibly fixed, kept open, because their other rows still fail:
  - PBT-035: ServerRestartDuringPullMySQL passed; CrashInBinlogWithoutTransactionsMySQL still fails (fetch killed by signal 6). The restart case depends on the drawn input (it failed in #50).
  - PBT-069: FailoverPositionModeIsRefusedMySQL passed; SourceChangeIsNotFollowedSilentlyMySQL fails.
  - PBT-050: IdleDumpSendsHeartbeatsMySQL passed; HeartbeatsContinueAfterRotationMySQL fails.
- Changed messages (same issues, other counterexamples): PBT-040 failed on the stored file contents again (in #50 on the binlog list); PBT-058 uploaded 10.3 MB for 570 KB stored; PBT-060 failed with a 16.8 MB event; PBT-028's overflow is reported at chrono.h:702; PBT-089 with "162.21.172".

### Upstream PBS-153 guarded (2026-12-04, pbt-auto/2026-12-04)

- Upstream percona/main ffdaf38..25cadfc: PBS-153 (Hrvoje's ticket 77, low):
  the listener's SSL/TLS context now sets no_sslv2 / no_sslv3 / no_tlsv1 /
  no_tlsv1_1, so only TLSv1.2 / TLSv1.3 can be negotiated whatever the
  host's OpenSSL policy. Cipher suites are still left to the host policy
  (boost::asio::ssl::context cannot set them); that part of H#77 stays
  open, and no property covers it.
- No existing property is affected: D25 / D76 clients use libmysqlclient,
  which only offers TLSv1.2 / TLSv1.3.
- Added D78 `ListenerRefusesLegacyTlsVersionsMySQL`: a raw MySQL client
  (greeting, SSL request, OpenSSL handshake at security level 0 with one
  fixed protocol version), against pull started with the host's or a legacy
  OpenSSL configuration (OPENSSL_CONF). The test binary now also links
  OpenSSL::SSL. A refused legacy version can also come from the client's
  own OpenSSL build; the log note shows the error text.

### Jenkins run #52 (asan_gcc14-ubsan, 66fb74c on upstream 25cadfc)

- 265 properties: 176 passed, 89 failed, all of them known. No new issues and no regressions.
- D78 `ListenerRefusesLegacyTlsVersionsMySQL` passes in its first run (15 cases, 21.7 s): TLSv1 / TLSv1.1 refused, TLSv1.2 / TLSv1.3 negotiated, with the host's or a legacy OpenSSL configuration for pull. Hrvoje's ticket 77 is partly fixed (PBS-153: protocol versions); cipher suites still follow the host policy and are not covered.
- Possibly fixed, kept open (same as #51): PBT-035 (ServerRestartDuringPullMySQL passed; CrashInBinlogWithoutTransactionsMySQL fails), PBT-069 (FailoverPositionModeIsRefusedMySQL passed; SourceChangeIsNotFollowedSilentlyMySQL fails), PBT-050 (IdleDumpSendsHeartbeatsMySQL passed; HeartbeatsContinueAfterRotationMySQL fails).
- Changed messages (same issues, other counterexamples): PBT-058 now with checkpoint_size 64K (3.7 MB uploaded for 733 KB stored); PBT-028 overflows at chrono.h:227 (86400 s * 1e9 ns); PBT-037 with a position beyond the end of the binlog; PBT-089 with "7.189.251"; other values for PBT-040, PBT-074, PBT-081, PBT-004, PBT-031, PBT-070, PBT-011, PBT-059.

### Upstream PBS-165 and PBS-132 (2026-12-07, pbt-auto/2026-12-07)

- Upstream percona/main 25cadfc..2b818b5:
  - cb2e46c / aaa11e9 PBS-165 (Hrvoje's ticket 89, medium): in rewrite mode
    every run starts a new binlog at its first transaction (a binlog with
    events is never appended to after a restart; only a last binlog without
    events is continued); `collector_context::finalize()` closes the binlog
    of a controlled stop (fetch end, SIGINT / SIGTERM) with a STOP event.
    Reconnections within one pull keep writing to the current binlog.
  - 2b818b5 PBS-132 (Hrvoje's ticket 84 / PBS-151, medium): the generated
    FORMAT_DESCRIPTION / PREVIOUS_GTIDS / ROTATE / STOP get timestamps of the
    replicated data instead of the current time, so `list` max_timestamp
    and search_by_timestamp reflect the data.
- D5 `RewriteModeKeepsTransactionsMySQL` adapted: with 2 - 3 fetch rounds a
  binlog may now be closed before file_size, but then by a STOP; non-last
  binlogs end with ROTATE or STOP, the last one with STOP.
- PBT-076 (D50, file_size not honoured across fetch runs) should be fixed
  for fetch runs by PBS-165 (each run starts a new binlog); kept open until
  a run confirms it. Pull reconnects within one run are not covered by D50.
- Added D79 (H#89 guard) and D80 (H#84 guard). The case of a last binlog
  deleted by hand (also named in PBS-165) is not generated.
- The other rewrite-mode properties compare transactions (STOP closes a
  transaction in the oracles) or list timestamps against the stored events,
  so the extra binlogs and STOP events do not affect them.

### Jenkins run #53 (asan_gcc14-ubsan, 91f13bb on upstream 2b818b5)

- 267 properties: 179 passed, 88 failed, all of them known. No new issues and no regressions.
- Upstream PBS-165 / PBS-132 broke nothing else: the adapted D5 `RewriteModeKeepsTransactionsMySQL` passes (28.6 s), and so do `RewriteModeKeepsVariedTransactionsMySQL`, `FailoverRewriteModeContinuesMySQL` and the killed / stopped pull properties.
- D79 `RewriteRunNeverAppendsToEarlierBinlogMySQL` passes in its first run (20 cases, 104.6 s): no event after a ROTATE / STOP, earlier runs' binlogs unchanged, a new binlog per run and a STOP after every controlled stop. Hrvoje's ticket 89 (PBS-165) guarded.
- D80 `RewriteGeneratedEventsCarryReplicatedTimestampsMySQL` passes in its first run (20 cases, 39.8 s): FORMAT_DESCRIPTION / PREVIOUS_GTIDS carry the first replicated event's time, ROTATE / STOP the latest before them, `list` min / max = the replicated range. Hrvoje's ticket 84 (PBS-151 / PBS-132) guarded.
- PBT-076: D50 `RewriteFileSizeIsHonouredAcrossFetchesMySQL` passes (15 cases, 13.1 s) - every fetch run now starts a new binlog. It is the issue's only test, but the issue also names pull reconnects within one run, which PBS-165 keeps writing to the current binlog and no property generates: kept open (possibly fixed) pending the owner's decision.
- Possibly fixed, kept open (same as #52): PBT-035, PBT-069, PBT-050 (their other rows still fail).
- Changed messages (same issues, other counterexamples): PBT-079 now 507,053 bytes (+23: the STOP event PBS-165 adds at the end of the fetch); PBT-058 with checkpoint_size 1 (10.6 MB uploaded for 414 KB stored); PBT-042 as "list during pull failed"; PBT-088 as an unparsable FORMAT_DESCRIPTION; PBT-037 inside an event; other values for PBT-040, 074, 075, 080, 081, 004, 031, 070, 011, 059, 087, 089.

### Jenkins run #54 (asan_gcc14-ubsan, 2da6a83 on upstream 2b818b5)

- 268 properties: 179 passed, 89 failed, all of them known. No new issues and no regressions.
- D81 `RewriteFileSizeIsHonouredAcrossPullReconnectsMySQL` (added for the owner's decision on PBT-076) fails in its first case: file_size 1K, one pull, two 600-byte rows each followed by a 2.5 s quiet period - the second transaction starts at rw.000001:1040 (one 1945-byte binlog). collector_context continues the current binlog after a reconnect within one run without a size check, so PBT-076 stays open, narrowed to pull reconnects. D50 (fetch runs) passes again (15 cases).
- Possibly fixed, kept open: PBT-035, PBT-069, PBT-050 (as before), PBT-076 (D50 passes, D81 fails).
- Changed messages (same issues, other counterexamples): ListDuringPullIsConsistentMySQL now matches PBT-053 (pull exited) instead of PBT-042; PBT-056 pull took 8.2 s to stop (read_timeout 10 s); PBT-060 a 20 MB event dump lost the connection; PBT-040 "stored rw.000001: binlog magic"; PBT-022 "extra bytes in the gtid_log event body"; other values for PBT-058, 074, 075, 080, 004, 031, 037, 070, 011, 059, 087, 088, 089.

### Upstream PBS-160 and Hrvoje's ticket 103 (2026-12-08, pbt-auto/2026-12-08)

- Upstream percona/main 2b818b5..488d41c: 488d41c PBS-160 (Hrvoje's ticket
  52, low): the sample `keyring_data.json` and the README keyring example
  had a 31-byte key for AES-256-GCM in record 'beta' (the whole keyring was
  rejected); fixed to 32 bytes. `keyring_record::validate()` now names both
  sizes ("key data length mismatch in keyring record 'beta': 31 bytes,
  AES-256-GCM needs 32"); the README documents that the whole keyring is
  validated when it is loaded. No existing property is affected (our
  keyrings are generated with the right sizes and no property matched the
  old message).
- Added D82 (keyring validation with wrong key sizes and the new message)
  and D83 (the repository's sample keyrings load; H#52 guard).
  storage_property_test gets `PBS_SOURCE_DIR` from CMake (preflight passes a
  dummy value).
- Added D84 for Hrvoje's ticket 103 (PBS-185, open upstream): unknown
  system variables must get 1193, not 1064. Expected to fail: PBT-097
  (medium), first run pending.

### Jenkins run #55 (asan_gcc14-ubsan, PS 8.4.10-10, 12adf8c on upstream 488d41c)

- 271 properties: 181 passed, 90 failed, all of them known. No new issues and no regressions.
- Upstream PBS-160 broke nothing: every encryption / keyring property passes or fails as in #54.
- D82 `KeyringLoadsOnlyIfEveryKeySizeMatchesItsCipher` (200 cases) and D83 `RepositorySampleKeyringsLoad` pass in their first run: a keyring loads iff every key size matches its cipher, the error names the first invalid record with both sizes, and the repository's sample keyrings load. Hrvoje's ticket 52 (PBS-160) guarded.
- D84 `ListenerAnswersUnknownSystemVariablesLikeMySQL` confirms PBT-097 (medium, Hrvoje's ticket 103 / PBS-185) in its first case: `SELECT @@global.rpl_semi_sync_source_enabled` got 1064 "Syntax error" instead of 1193; the session stayed usable (SERVER_ID answered) and pull kept running.
- Possibly fixed, kept open (same as #54): PBT-035, PBT-069, PBT-050, PBT-076 (their other rows still fail).
- Changed messages (same issues, other counterexamples): PBT-040 now a stored binlog.000001 differing from the server's at offset 0 (was the rw.000001 magic); PBT-060 a 16.8 MB event; PBT-028 the overflow at chrono.h:702 (addition) instead of :227; PBT-058 5.2 MB uploaded for 765 KB with checkpoint_size 64K; PBT-059 metadata.json 31 -> 54 bytes; PBT-075 binlog.000003; other values for PBT-004, 011, 031, 070, 074, 080, 087, 089.

### Hrvoje's ticket 107 automated (2026-12-09, pbt-auto/2026-12-09)

- No upstream change since 488d41c (percona/main unchanged on 2026-12-09).
- Added D85 for Hrvoje's ticket 107 (high, no Jira key yet): after a source
  crash right after a rotation the stored binlog N stays the binlog magic
  only, and a dump that reaches it ends with "Failed to fetch preamble block
  from storage" (`sender_single_file_context::populate_preamble()`).
  Expected to fail: PBT-098 (high), first run pending. A debug pull that
  aborts on PBT-035 first is restarted once so that the reader side is
  checked on its own.
- Hrvoje's tickets 108 (GTID mode stops for good after a binlog_checksum
  NONE binlog; README documents CRC32 as a rewrite-mode requirement) and
  109 (PBS-165 regression: a GTID-mode start no longer validates the last
  binlog's encryption record) noted as candidates.

### Hrvoje's ticket 109 automated (2026-12-09, pbt-auto/2026-12-09-d86)

- Added D86 for Hrvoje's ticket 109 (medium, no Jira key yet), a regression
  from upstream PBS-165: a GTID-mode start no longer validates the last
  binlog's encryption record nor unwraps its file key, so damaged records
  and (GCM KEK) a wrong keyring are accepted and fetch writes new binlogs.
  Expected to fail: PBT-099 (medium), first run pending. Wrong bytes of a
  CTR / CBC / ECB KEK are not drawn (undetectable without a key check
  value: PBT-075).
- Open owner decisions, left open on request: file Hrvoje's ticket 107
  (PBT-098) in Jira; ticket 108 (binlog_checksum NONE in GTID mode) bug or
  documented limitation.

### Jenkins run #56 (asan_gcc14-ubsan, PS 8.4.10-10, db5c2a0 on upstream 488d41c)

- 272 properties: 181 passed, 91 failed, all of them known. No new issues and no regressions.
- D85 `ListenerReadsPastBinlogLeftEmptyByCrashMySQL` confirms PBT-098 (high, Hrvoje's ticket 107) in its first case: one insert, FLUSH BINARY LOGS, the source killed 200 ms later; the server has binlog.000001 (1 transaction), .000002 (0) and .000003 (4); the debug pull first aborted on PBT-035 and was restarted; a listener dump from binlog.000001:4 sent 9 events (1 transaction) and a ROTATE to binlog.000002, then the session ended with "Failed to fetch preamble block from storage".
- Possibly fixed, kept open (same as #55): PBT-035, PBT-069, PBT-050, PBT-076 (their other rows still fail).
- Changed messages (same issues, other counterexamples): PBT-031 a too-old timestamp answered with success instead of "Timestamp is too old"; PBT-040 list previous_gtids of rw.000002; PBT-022 invalid serializable_field_size in gtid_tagged_log; PBT-088 the materialized FORMAT_DESCRIPTION cannot be parsed; PBT-037 a dump request inside an event; PBT-060 a 20 MB event; PBT-058 4.9 MB uploaded for 197 KB (checkpoint_size 1); other values for PBT-004, 011, 028, 056, 070, 074, 080, 087, 089.

### Jenkins run #58 (filtered: D86 only; asan_gcc14-ubsan, PS 8.4.13-13, 193b24f on upstream 488d41c)

- `--filter GtidStartValidatesLastBinlogEncryption`: 1 property, failed as known (PBT-099). No other property ran; the dashboard stays on #56 until the next full run.
- D86 confirms PBT-099 (medium, Hrvoje's ticket 109) in its first case: KEK AES-128-ECB, data AES-128-CTR; one transaction fetched into rw.000001, `file_data_envelope.cipher` changed to AES-128-CBC in rw.000001.json, one more transaction: fetch exits 0 and creates rw.000002 instead of refusing to start.
- First run against PS 8.4.13-13 (earlier runs: 8.4.10-10).

### Daily cycle 2026-12-10 (pbt-auto/2026-12-10)

- Upstream: percona/main 488d41c..6924845, one commit: "Version bumped to
  0.5.0 (updated release notes)" (#247) - packaging/debian/changelog and
  packaging/rpm/binlog-server.spec only (release notes for PBS 0.5.0; tag
  pbs-0.5.0, branch 0.5). No source change, no property affected.
- Added D87 for the 2026-12-04 update of Hrvoje's ticket 3 (PBS-70):
  MySQL's largest gno is 2^63-2, PBS accepts 2^63-1. Expected to fail as
  PBT-002 (medium), first run pending. A separate property instead of a
  change of the model's `max_gno`, so the existing gtid_set properties keep
  their oracle.
- Hrvoje's page has a new ticket 110 (PBS-60, low): a failed first start
  locks an empty storage to its replication mode. Candidate.

### Jenkins run #60 (asan_gcc14-ubsan, PS 8.4.13-13, 4316819 on upstream 488d41c)

- First full run on PS 8.4.13-13 (#56 and earlier: 8.4.10-10). #59 (c40f843,
  without D87) was aborted by the owner.
- 274 properties: 181 passed, 93 failed: 92 known, 1 new, 0 regressions.
- New, triaged as PBT-020 (low, existing issue, new row):
  `ReplicaOfPositionStorageGtidOffMySQL` - the source rotated at
  max_binlog_size 4096 after the last transaction and has binlog.000002
  without transactions (source at binlog.000002:158); a MySQL replica of the
  listener stays at binlog.000002:4 for 30 s, consistent with PBT-020 (the
  preamble of a new binlog is not checkpointed, so it is not served until
  the first transaction). First seen in this run (a rare workload shape: the
  last insert has to end exactly at a size rotation); not a PS 8.4.13
  change as far as the counterexample shows. The row's match requires the
  replica to sit at position 4 of the source's current binlog, so other
  catch-up failures stay new.
- D87 `GnoInt64MaxIsRejectedLikeMySQL` confirms PBT-002 (medium, Hrvoje's
  ticket 3 update): `11111111-aaaa-1111-aaaa-111111111111:9223372036854775807`
  is parsed without an exception.
- Possibly fixed, kept open: PBT-035, PBT-069, PBT-050, PBT-076 (same as
  #55 / #56; their other rows still fail) and PBT-011
  (`CtrOffsetHandlesCounterCarry` passed this time: it needs an IV within a
  file's length of a 64-bit wrap, which random cases rarely draw).
- Changed messages (same issues, other counterexamples; PS version strings
  and sizes): PBT-040 `stored rw.000001: binlog magic` (was previous_gtids of
  rw.000002); PBT-058 5.3 MB uploaded for 407 KB stored (checkpoint_size
  4K); PBT-060 16.8 MB event; PBT-031 a timestamp search returns
  binlog.000044 and .000045 instead of .000044; PBT-088 the materialized FDE
  loses its footer (123 -> 119 bytes); PBT-056, PBT-089 numbers only.
- Upstream on this day: 6924845 (version 0.5.0, packaging only) is not in
  4316819; no source change since 488d41c.

### Daily cycle 2026-12-11 (pbt-auto/2026-12-11)

- Upstream: no change (percona/main still 6924845, the 0.5.0 version bump).
  The branch continues pbt-auto/2026-12-10-triage60 (Jenkins #60 triage),
  which was not yet on origin.
- Added D88 for Hrvoje's ticket 110 (PBS-60, low): a first start that fails
  before storing anything locks the empty storage to its replication mode.
  Expected to fail: PBT-100 (low), first run pending.
- ReplicaOfPositionStorageGtidOffMySQL: on a catch-up timeout the property
  now notes the storage objects (name and size) and the source's binlogs, to
  confirm the PBT-020 inference from run #60 (listener serves a new binlog
  without its preamble).
- Hrvoje's page has tickets 111 - 114 (0.5.0 packaging and release notes):
  not property material.

### Jenkins run #61 (asan_gcc14-ubsan, PS 8.4.10-10, a039fb4 on upstream 488d41c)

- 275 properties: 181 passed, 94 failed, all known (high 20, medium 35,
  low 39); 0 new, 0 regressions. Run on PS 8.4.10-10 (the job default; #60
  used 8.4.13-13); no version-related change seen.
- D88 (first run) confirms PBT-100 (low, Hrvoje's ticket 110 / PBS-60) in
  both directions: gtid -> position (first case, nothing listening,
  encrypted storage; metadata.json 50 bytes left) and position -> gtid
  (shrunk; metadata.json 31 bytes): fetch with the other mode is refused
  with "replication mode provided to initialize storage differs from the
  one stored in metadata".
- ReplicaOfPositionStorageGtidOffMySQL passed (the #60 PBT-020 listener
  effect needs a size rotation right after the last transaction): its row
  is listed as possibly fixed, PBT-020 kept open. The new storage listing
  on timeout has not fired yet.
- PBT-011 CtrOffsetHandlesCounterCarry fails again (passed in #60).
- Possibly fixed, kept open as before: PBT-069, PBT-035, PBT-050, PBT-076.
- Changed messages only: PBT-004, 074, 037 (inside an event instead of
  beyond the end), 058, 040 (position-mode variant), 028, 070.

### Daily cycle 2026-12-15 (pbt-auto/2026-12-15)

- Upstream: no change (percona/main still 6924845). No daily_sync.json
  (launchd still not installed); fetched by hand. The branch continues
  pbt-auto/2026-12-11-triage61 (Jenkins #61 triage), not yet on origin.
- Added D89 (the quick add-on to D55 from the candidate list): Hrvoje's
  ticket 82 update of 2026-12-07 - in GTID mode the next fetch after the
  stub reports success and opens a new binlog, so consumers meet a dangling
  BEGIN followed by a FORMAT_DESCRIPTION and roll the transaction back
  silently (64 of 72 rows). D55 stops at the stub; D89 checks what the next
  successful run leaves for consumers. Expected to fail: PBT-080 (high,
  existing issue), first run pending.
- Hrvoje's page (last update 2026-12-12): no new tickets. Jira links: PBS-198
  = ticket 107 (PBT-098), PBS-199 = PBT-036, PBS-200 = PBT-037 (related to
  PBS-112 / ticket 39), PBS-202 = the pull-reconnect part of PBT-076 (D81),
  PBS-193 = the refused cipher name in the error message.
- PBS-201 (Manish, Medium): a 4-byte binlog with a gap after the last
  indexed one (binlog.000003 / .000010 after .000001) makes fetch fail with
  "storage contains an object that is not referenced in the binlog index";
  the ticket expects it to be removed like the following binlog. The README
  ("Storage consistency checks") makes only the following binlog garbage, and
  D20 `UnindexedObjectsFollowTheRulesMySQL` (gap_binlog) models the README
  and passes. Open decision: change the oracle only if upstream accepts
  PBS-201 (PBS never creates a non-consecutive binlog, so a gap file is not
  a leftover of an interrupted rotation).

### Jenkins run #62 (asan_gcc14-ubsan, PS 8.4.13-13, a000567 on upstream 488d41c)

- 276 properties: 181 passed, 95 failed, all known (high 21, medium 35,
  low 39); 0 new, 0 regressions. The only change in the failure list is
  D89 (first run).
- D89 `LoweredTransactionLengthLeavesNoDanglingTransactionMySQL` confirms the
  consumer view of PBT-080 (high, Hrvoje's ticket 82 update of 2026-12-07).
  Minimal case: GTID mode, pull with checkpoint_size 1, transaction_length
  923 lowered to 79 (the GTID event alone), all 5 events sent. The attacked
  pull exits 1 and leaves rw.000002 ending with the GTID event of
  transaction :4. The next fetch exits 0 and starts rw.000003, so rw.000002
  still ends inside that transaction (no XID / COMMIT), which consumers roll
  back silently. The first failing case (before shrinking; lie after_gtid,
  then EOF, encrypted storage) failed at the final storage comparison:
  stored transaction :4 has 1 event, the server's has 5.
- Possibly fixed, kept open as before: PBT-069, PBT-035, PBT-050, PBT-076
  (fetch-run property; D81 for pull reconnects still fails), PBT-020
  (ReplicaOfPositionStorageGtidOffMySQL row).
- PBT-011 CtrOffsetHandlesCounterCarry fails again (as in #61).
- Changed messages only: PBT-040 (GTID-mode variant: "stored rw.000001:
  binlog magic"), PBT-022 (CollectorRewriteFlowIsAccepted: tagged GTID event
  "invalid serializable_field_size"), PBT-058 (checkpoint_size 16K), PBT-004,
  011, 074, 070 (other values).

### Daily cycle 2026-12-16 (pbt-auto/2026-12-16)

- Upstream: no change (percona/main still 6924845). No daily_sync.json
  (launchd still not installed); fetched by hand. The branch continues
  pbt-auto/2026-12-15-triage62 (Jenkins #62 triage), not yet on origin.
- Added D90 (candidate 2 of the ticket watch of 2026-12-15): Hrvoje's ticket
  86 (PBS-162, Medium) - after encryption is switched on for a plain
  storage, the binlog open for append keeps being written in plaintext
  until the next rotation. Storage-level property in position mode (the
  update of 2026-12-08 limits the ticket to position mode). Expected to
  fail: PBT-101 (medium, new row), first run pending.
- Hrvoje's page: still 114 tickets, no new ones.

### Jenkins run #63 (asan_gcc14-ubsan, PS 8.4.13-13, d740c08 on upstream 488d41c)

- 277 properties: 181 passed, 96 failed, all known (high 21, medium 36,
  low 39); 0 new, 0 regressions. The only change in the failure list is
  D90 (first run).
- D90 `EnabledEncryptionAppendsNoPlaintextToOpenBinlog` confirms PBT-101
  (medium, Hrvoje's ticket 86 / PBS-162) on its first test case: a plain
  storage, binlog.000001 (5 bytes) open for append, encryption switched on
  (KEK AES-128-ECB, data AES-128-CTR); the writer resumed it and appended
  8 bytes in plaintext without an error.
- Possibly fixed, kept open (same set as #62): PBT-069, PBT-035, PBT-050,
  PBT-076 (D81 still fails), PBT-020 (replica row). PBT-011 fails again.
- Changed messages only: PBT-022 (CollectorRewriteFlowIsAccepted back to
  "extra bytes in the gtid_log event body"), PBT-058 (checkpoint_size 1,
  5.27 MB uploaded for 282 KB), PBT-060 (16.8 MB event), PBT-031
  ("Timestamp is too old" answered with success), PBT-037 (beyond the end),
  PBT-075 (binlog.000002), PBT-004, 011, 070, 074, 080, 089.

### Daily cycle 2026-12-17 (pbt-auto/2026-12-17)

- Upstream: no change (percona/main still 6924845). No daily_sync.json
  (launchd still not installed); fetched by hand. pbt-init-tomislav on
  origin is 946adad (includes the Jenkins #63 triage); the branch starts there.
- Added D91 (ticket watch candidate list, effort S): Hrvoje's ticket 93
  (Medium) - every COM_PING / COM_QUERY of a logged-in listener client
  writes two info lines (print_client_command + print_generic), with no
  limit. Oracle: the log grows by at most 32 + commands / 10 lines for
  200 - 1000 commands. Expected to fail: PBT-102 (medium, new row), first
  run pending.
- Hrvoje's page: still 114 tickets, no new ones.

### Jenkins run #64 (asan_gcc14-ubsan, PS 8.4.13-13, 45122b9 on upstream 488d41c)

- 278 properties: 181 passed, 97 failed, all known (high 21, medium 37,
  low 39); 0 new, 0 regressions. The only change in the failure list is
  D91 (first run).
- D91 `ClientCommandsDoNotFloodListenerLogMySQL` confirms PBT-102 (medium,
  Hrvoje's ticket 93) on its first test case: 200 COM_PING on one logged-in
  session in about 100 ms grew pull's log by 412 lines (41,327 bytes): two
  info lines per command, about 0.4 MB/s from one client.
- Possibly fixed, kept open (same set as #62 / #63): PBT-069, PBT-035,
  PBT-050, PBT-076 (D81 still fails), PBT-020 (replica row). PBT-011 fails
  again.
- Changed messages only: PBT-022 (CollectorRewriteFlowIsAccepted: tagged GTID
  "invalid serializable_field_size"), PBT-058 (checkpoint_size 64K, 3.6 MB
  uploaded for 700 KB), PBT-060 (20 MB event), PBT-075 (binlog.000003),
  PBT-037 (inside an event), PBT-004, 011, 070, 074, 080, 081, 087, 089.

### Daily cycle 2026-12-18 (pbt-auto/2026-12-18)

- Upstream main: no change (percona/main still 6924845). No daily_sync.json
  (launchd still not installed); fetched by hand. pbt-init-tomislav on
  origin is d9b6320 (includes the Jenkins #64 triage); the branch starts there.
- Upstream release branch 0.5 (6924845 + 3 commits, not on main):
  a2e27b2 "Updated URLs after GitHub repository move" (README / packaging:
  the repository is now github.com/percona/percona-binlog-server; nothing in
  tests/property or extra/qa refers to the old URL) and f057bdb "PBS-100 bug:
  Query operations rewrite metadata.json when the configuration adds
  encryption" (storage_core.cpp: no metadata save in querying_only mode) -
  the fix of PBT-059 / Hrvoje's ticket 28, guarded by D32 once it reaches
  main.
- Added D92 `QueriesKeepPlainStorageUntilEncryptedFetchMySQL`: the PBS-100
  scenario end to end (D32 draws "encryption added" in about a quarter of
  its cases and does not check the next fetch). Expected to fail on main:
  PBT-059 (low, existing issue, new known_bugs row), first run pending.

### Jenkins run #65 (asan_gcc14-ubsan, PS 8.4.13-13, e45ee64 on upstream 488d41c)

- 279 properties: 180 passed, 99 failed: 98 known (high 21, medium 37,
  low 40), 1 new (a test premise, fixed), 0 regressions. Tests 08:16 - 12:03
  UTC (3 h 47 min).
- D92 `QueriesKeepPlainStorageUntilEncryptedFetchMySQL` confirms PBT-059
  (low, Hrvoje's ticket 28 / PBS-100) on its first test case: position mode,
  one inserted row, KEK AES-256-GCM / data AES-128-CTR added to the
  configuration; one `list` rewrote metadata.json 31 -> 54 bytes. The fix
  (f057bdb) is on the upstream 0.5 branch only; D32 and D92 should pass once
  it reaches main.
- New, test premise (fixed): `InterruptedPurgeIsRecoveredMySQL` - Hegel
  stopped with "data generation is non-deterministic" (an integer draw's
  range changed from 0..1 to 0..2 at the same position). The "target" draw
  used `before.size() - 2` as its maximum, and the number of stored binlogs
  depends on the server's rotations, so a replayed example from the Hegel
  database (PBT_DATABASE) met a different range. Now a fixed range 0..15
  taken modulo the number of candidate binlogs. No PBS bug.
- Possibly fixed, kept open (same set as #62 - #64): PBT-069, PBT-035,
  PBT-050, PBT-076 (D81 still fails), PBT-020 (replica row).
- Changed messages only: PBT-031 (now the listed binlogs differ, not
  "Timestamp is too old"), PBT-058 (checkpoint_size 1, 4.4 MB uploaded for
  257 KB), PBT-060 (16.8 MB event), PBT-037 (beyond the end), PBT-028
  (overflow of 86400000000 * 10^9), PBT-059 D32 (27 -> 50 bytes), PBT-011,
  070, 074, 080, 081, 089.

### Daily cycle 2026-12-21 (pbt-auto/2026-12-21)

- No .qa-results/daily_sync.json (launchd still not installed); fetched by
  hand: percona/main unchanged (6924845), already behind
  pbt-init-tomislav's tests (3cd2e22) only by the 0.5.0 version bump.
- Upstream branch 0.5 gained two README-only commits (no code):
  a8ff196 "PBS-192 fix: Fix readme for encryption cipher" (ARIA, not AREA;
  other algorithms "can be supported") and 60764ed "Fixed README.md
  discrepancies and typos". The second documents behaviour that main's code
  already has: the telemetry keys `path`, `grace_interval`,
  `scrape_interval`, `history_keep_interval` with defaults, permitted
  ranges and clamping; `replication_source.port` / `read_timeout` /
  `write_timeout` must be greater than 0 (already in
  InvalidConfigurationIsRejected); an empty `auth_rsa_private_key` is
  refused without secure transport (already covered); `replication_source`
  is mandatory in every mode (covered: missing required key); the purge
  reason "cannot purge: binlog storage is empty"; `uptime` in telemetry
  reports is a JSON string; and it drops "lowercase" from the
  `replication_source.server_uuid` rule.
- The server_uuid change resolves PBT-036 (PBS-199) as documentation:
  upper-case hex digits become acceptable. main's README still says
  "lowercase", so `UpperCaseServerUuidIsRejected` stays as it is; when
  60764ed reaches main, replace it with "upper-case is accepted and read
  back unchanged" and close PBT-036 as fixed by documentation.
- Added D93 `TelemetrySettingsFollowReadme` (no property read the telemetry
  path or intervals) and D94 `PurgeOfEmptyStorageIsRefused`
  (PurgeBinlogsFollowsReadme assumes a non-empty storage). Both are new
  properties, so no stored Hegel example replays against changed draws.
  Expected to pass.
- Not added: a telemetry report property (pull with a short grace interval,
  report JSON has db_instance_id = the instance_id file, pillar_version and
  `uptime` as a string of digits) - effort M, at least 20 s per case; a
  candidate for a later day.

### Jenkins run #66 (asan_gcc14-ubsan, PS 8.4.13-13, 9cef030 on upstream 488d41c)

- 281 properties: 183 passed, 98 failed, all known (high 21, medium 37,
  low 40); 0 new, 0 regressions. Tests 09:00 - 12:45 UTC (3 h 45 min).
- The failure list is the same as in #65 (98 known), so no confirmations:
  D93 `TelemetrySettingsFollowReadme` and D94 `PurgeOfEmptyStorageIsRefused`
  pass on their first run, and `InterruptedPurgeIsRecoveredMySQL` passes
  after the premise fix of #65.
- PBT-036 (`UpperCaseServerUuidIsRejected`) still fails; upstream's 0.5
  README (60764ed) makes upper-case acceptable, to be applied once it
  reaches main.
- Possibly fixed, kept open (same set as #62 - #65): PBT-069, PBT-035,
  PBT-050, PBT-076 (D81 still fails), PBT-020 (replica row).
- Changed messages only: PBT-058 (checkpoint_size 4K, 11.0 MB uploaded for
  414 KB), PBT-031 (binlog.000045 / .000046), PBT-037 (inside an event),
  PBT-004, 011, 070, 074, 089.

### Daily cycle 2026-12-22 (pbt-auto/2026-12-22)

- No .qa-results/daily_sync.json (launchd still not installed); fetched by
  hand: percona/main unchanged (6924845), percona/0.5 unchanged (60764ed);
  origin/pbt-init-tomislav = 6998489 (triage of #66 merged). No upstream
  change, so no property needed fixing.
- Added D95 `ZeroByteMetadataObjectReadsAsEmptyOnS3MySQL` from the
  candidate list (Hrvoje's ticket 115, Low, effort S): a binlog metadata
  object truncated to 0 bytes on S3 must be reported as damaged metadata,
  not as an S3 InvalidRange error. Our S3 backend is SeaweedFS, one of the
  servers the ticket names, so it is expected to fail: known_bugs row
  PBT-103 (low, new), first run pending. The damaged binlog is drawn as an
  index modulo the listed count (no draw range depends on storage state).
  If the filer cannot store a zero-byte object the property ends with an
  infrastructure error (a test premise to fix, not a PBS bug).

### Jenkins run #67 (asan_gcc14-ubsan, PS 8.4.13-13, ca16610 on upstream 488d41c)

- 282 properties: 183 passed, 99 failed, all known (high 21, medium 37,
  low 41); 0 new, 0 regressions. Tests 08:00 - 11:51 UTC (3 h 51 min).
- The only change in the failure list: D95
  `ZeroByteMetadataObjectReadsAsEmptyOnS3MySQL` confirms PBT-103 (low,
  Hrvoje's ticket 115) on its first case: position mode, encrypted S3
  storage, binlog.000001 (450 bytes) with its .json replaced by 0 bytes;
  `list` exits 0, `fetch` exits 1 with "cannot get object from S3 bucket:
  <InvalidRange> ... ResponseCode 416". The filer stored the zero-byte
  object as intended (no infrastructure error).
- Possibly fixed, kept open (same set as #62 - #66): PBT-069, PBT-035,
  PBT-050, PBT-076 (D81 still fails), PBT-020 (replica row).
- Changed messages only: PBT-022 (back to "extra bytes in the gtid_log
  event body"), 040 (list: previous_gtids of rw.000002), 058
  (checkpoint_size 1, 11.1 MB for 414 KB), 031 (binlog.000047 / .000048),
  037 (beyond the end), 004, 011, 028, 056, 070, 074, 080, 089.

### Daily cycle 2026-12-29 (pbt-auto/2026-12-29)

- The run scheduled for 2026-12-24 could not reach the owner's computer
  until 2026-12-29 07:14 UTC (holidays). No .qa-results/daily_sync.json
  (launchd still not installed); fetched by hand: percona/main unchanged
  (6924845), percona/0.5 unchanged (60764ed); origin/pbt-init-tomislav =
  3725d7d (triage of #67 merged). No upstream change, so no property needed
  fixing. Hrvoje's page unchanged since 2026-12-18.
- Added D96 `TelemetryWriteDoesNotFollowPlantedSymlinkMySQL` from the
  candidate list (Hrvoje's ticket 66, Medium, effort S): telemetry.cpp
  writes `<ts>-<tag>.tmp` with std::ofstream (O_CREAT | O_TRUNC, follows
  symlinks); the tag is visible in the first report's name, so the next
  names are predictable. Expected to fail: known_bugs row PBT-104 (medium,
  new), first run pending. About 45 s per case (grace_interval 20s), 5 cases.

### Ticket watch follow-up 2026-12-29 (pbt-auto/2026-12-29-watch)

- The owner asked for the top three candidates of the 2026-12-28 ticket
  watch before the next Jenkins run. Branch from origin/pbt-init-tomislav
  ec741da (D96 merged).
- tcp_proxy: set_upstream_port() (new connections go to another port: a
  different server at the same address), a count of HTTP requests, the
  regions of the SigV4 credential scopes, and require_region() (a request
  signed for another region is answered 400 AuthorizationHeaderMalformed
  by the proxy, as an S3 server in that region would).
- D97 `PullReconnectToAnotherServerIsNotFollowedMySQL` (Hrvoje's ticket
  25, in-run part): the MySQL proxy is pointed at the second private
  server while one pull runs. Expected to fail in position mode (known
  issue PBT-069, new row); in GTID mode the other server should refuse the
  auto-position dump with ER 1236, so that mode may pass. ~20 s per case,
  12 cases.
- D98 `ShortS3OutageDoesNotStopPullMySQL` (ticket 98): 1 - 10 s S3 outage
  during pull; pull must survive it. Expected to fail (PBT-105, medium,
  new); Hegel should shrink the outage to the shortest one that stops pull,
  which measures the SDK's retry window. Note the tension with D12's
  `S3OutageWhileCollectingStopsPullMySQL` (agreed: exit after the SDK gives
  up on a long outage): a fix that retries without limit changes D12 too.
  ~35 s per case, 8 cases.
- D99 `S3EndpointRegionCanBeConfiguredMySQL` (ticket 99): no form names a
  region for an endpoint storage today. Expected to fail (PBT-106, medium,
  new). Premise to check once upstream adds a form: SeaweedFS must accept a
  signature whose scope names another region; if a fixed PBS then fails
  with an S3 auth error from SeaweedFS, it is the test's premise. ~10 s per
  case, 6 cases.
- Pre-flight (mysql_property_test.cpp) passed first try.

### Jenkins run #69 (asan_gcc14-ubsan, PS 8.4.13-13, 5826cc4 on upstream 488d41c)

- #68 (ec741da, started by the daily run's push check without D97 - D99)
  was aborted on the owner's request after ~25 min; #69 ran on the merged
  watch branch. Tests 08:19 - 12:22 UTC (4 h 03 min).
- 286 tests: 184 passed, 102 failed - all known (high 22, medium 39, low
  41), 0 new, 0 regressions. The failure list differs from #67 only by D96,
  D97 and D99.
- D96 `TelemetryWriteDoesNotFollowPlantedSymlinkMySQL` confirms PBT-104
  (medium) on the first case: an existing 0600 file outside the telemetry
  directory was overwritten with the 96-byte report; shrunk: a missing
  target is created.
- D97 `PullReconnectToAnotherServerIsNotFollowedMySQL` confirms PBT-069
  (high) for a reconnect within one pull, and in GTID mode, not position
  mode as expected: MySQL checks the client's set only against its own
  server_uuid, so the other server accepts the auto-position dump and pull
  appends all its transactions (minimal: one row on each server, rw.000001
  765 bytes holds both; first failure: 8 stored for 2). Shrinking stopped
  after 300 s (slow progress), the reported case is already minimal.
- D99 `S3EndpointRegionCanBeConfiguredMySQL` confirms PBT-106 (medium):
  region eu-west-1; storage.region ignored (one request signed for
  us-east-1, AuthorizationHeaderMalformed from the proxy), ?region= refused
  before any request ("s3 URI must not have query").
- D98 `ShortS3OutageDoesNotStopPullMySQL` passed all 8 cases (PBT-105
  listed as possibly fixed): outages of up to 10 s in which the proxy
  accepted and closed every connection are covered by the AWS SDK's
  retries. Hrvoje's reproduction stopped the S3 server, so connections were
  refused. Test change on pbt-auto/2026-12-29-triage69: tcp_proxy gains
  set_refusing() (closes its listening socket and the open connections,
  listens again on the same port), and D98 draws the outage kind
  ("connections closed" / "connection refused"). PBT-105 stays open with
  first-run status until a run with refused connections.
- Possibly fixed, kept open (as in #62 - #67): PBT-069 (failover row; D97
  and D41 still fail), 035, 050, 076 (D81 still fails), 020 (replica row);
  new: PBT-105 (see above).
- Changed messages only: PBT-022, 040, 058 (checkpoint_size 16K, 5.8 MB
  for 414 KB), 074, 080, 081, 004, 031 (binlog.000012 / .000013), 037
  (inside an event), 056 (8.2 s), 070, 011, 028, 059, 089.

### Daily cycle 2026-12-30 (pbt-auto/2026-12-30)

- The run fired 07:39 UTC but reached the owner's computer only at ~10:39
  UTC. No .qa-results/daily_sync.json (launchd still not installed);
  fetched by hand: percona/main unchanged (6924845), percona/0.5 unchanged
  (60764ed). origin/pbt-init-tomislav = 5826cc4: the #69 triage branch
  (pbt-auto/2026-12-29-triage69, fb5aafb, with the D98 refused-connection
  change) is not merged yet, so today's branch continues from it. No
  upstream change, so no property needed fixing.
- Added D100 `S3BufferIsNotAccessibleToOtherUsersMySQL` (Hrvoje's ticket
  65, Medium, effort S, second of the 2026-12-29 watch's top three):
  s3_storage_backend.cpp creates the buffer directory and files without an
  explicit mode. Expected to fail for umask 000 / 002 / 022 and pass for
  027: known_bugs row PBT-107 (medium, new), first run pending. About 10 s
  per case, 8 cases.
- The run of this branch is also the first with D98's refused-connection
  outages (PBT-105).

### Jenkins run #70 (asan_gcc14-ubsan, PS 8.4.13-13, 0cddeb8 on upstream 488d41c)

- pbt-init-tomislav 0cddeb8 = the #69 triage (D98 refused-connection
  outages) + D100. Tests 10:51 - 15:01 UTC (4 h 10 min).
- 287 tests: 183 passed, 104 failed - 103 known (high 22, medium 40, low
  41), 1 new, 0 regressions. The failure list differs from #69 only by D98
  and D100.
- D100 `S3BufferIsNotAccessibleToOtherUsersMySQL` confirms PBT-107
  (medium) on the first case: umask 000, position mode, encrypted; the
  buffer directory PBS created is 0777, the buffer file of the open binlog
  0666.
- New (triaged as PBT-105, medium, existing row): D98
  `ShortS3OutageDoesNotStopPullMySQL` with a "connection refused" outage
  (4.9 s, shrunk 3.0 s; position mode, checkpoint_interval 1s). pull
  survived the outage and the 15 s after it, then exited 1 about 40 s
  after its reconnect: "cannot put object into S3 bucket: ... failure to
  meet throughput minimum (AWS_ERROR_HTTP_CHANNEL_THROUGHPUT_FAILURE)".
  The exit was caught by the post-outage catch-up (`require_running`:
  "binlog_server pull exited on its own"), which the PBT-105 row did not
  match; its match now also takes that message. Not ruled out: a
  contribution of the test proxy (set_refusing closes the listener and
  the open connections, then listens again) to the stalled PUT; pull
  ending on an S3 error is the reported bug either way. Shrinking stopped
  after 300 s.
- Possibly fixed, kept open (as in #69): PBT-069 (failover row; D97 and
  D41 still fail), 035, 050, 076 (D81 still fails), 020 (replica row).
- Changed messages only: PBT-040 (stored rw.000001: binlog magic), 058
  (checkpoint_size 4K, 2.46 MB for 141 KB), 088, 089.

### Daily cycle 2026-12-31 (pbt-auto/2026-12-31)

- No .qa-results/daily_sync.json (launchd still not installed); fetched
  by hand: percona/main unchanged (6924845), percona/0.5 unchanged
  (60764ed). origin/pbt-init-tomislav = 2deceff (the #70 triage is
  merged), so today's branch starts from it. No upstream change, so no
  property needed fixing.
- Added D101 `GtidModeWalkDoesNotStopPullMySQL` (Hrvoje's ticket 102,
  Medium, effort M, first of the 2026-12-29 watch's remaining top
  candidates): pull in GTID mode across a gtid_mode walk of the source
  (ON -> ON_PERMISSIVE / OFF_PERMISSIVE / OFF -> ON). Its reconnect while
  the source is below ON gets ER 1236 "... cannot start in AUTO_POSITION
  mode: this server has GTID_MODE = ... instead of ON", which
  connection::fetch_binlog_event() raises, so pull exits 1. Expected to
  fail on every case: known_bugs row PBT-108 (medium, new), first run
  pending. About 15 - 25 s per case, 8 cases. Premise: the test server has
  no replication channel with SOURCE_AUTO_POSITION (that would refuse
  stepping below ON).

## 6. Open questions

See the hand-over message; the answers will be folded in here.
