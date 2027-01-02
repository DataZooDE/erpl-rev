# Upgrading

What changes for a system that is **already replicating**, in the order it will hit
you. If you are installing for the first time, read [`INSTALL.md`](INSTALL.md)
instead — none of this applies to an empty system.

## A driver that SAP does not start is reported, and its command taken back

`sync`, `replicate` and the like start `ZCL_ERPL_REV_CLIDRV` in SAP. A user who may
not do that saw only `erpl-rev: PENDING`. The command stayed in the queue, and a
later run of the driver executed it. Now the CLI prints what SAP answered and which
rights to check, and takes the command back. It does the same when the driver starts
but cannot reach the server.

- Before the upgrade, look for such commands:
  `erpl-rev sql "SELECT * FROM _erpl_rev_cli_cmd WHERE status = 'PENDING'"`.
- `doctor` checks the rights (`sap.driver`). For that, `setup` writes
  `ZCL_ERPL_REV_DIAG` again. The rights are in
  [`security.md`](security.md#6a-two-different-users-two-different-authorisations).

## A load needs the right to display its source

Before it reads a table or view, the ABAP side now checks whether the user of the
load may display it: `S_TABU_NAM` or `S_TABU_DIS`, as `SE16` does. A native source
needs `S_TABU_SQL`. The rights are in
[`security.md`](security.md#6a-two-different-users-two-different-authorisations).

**Do this before you upgrade the ABAP objects:** give these rights to each user whose
loads run in SAP, above all the users of the `ERPL_REV_*` background jobs. Without
them a load that worked until now fails with `… may not display <table>`, which names
the right to add. It changes nothing in the target.

The trigger tier also refuses statements from the server that are not its own. The
ones of this and earlier releases are accepted.

## `setup` of 2026.12.27 and 2026.12.28 does not notice changed objects

If SAP has the objects of 2026.12.27 or later, `setup` of these two releases says
"nothing" and writes none of the changed ones. `doctor` says nothing either.

Later releases compare each object in SAP with their own. `doctor` names the
ones that differ or are missing (the check `sap.objects`), and `setup` writes
those and no others. `setup --dry-run` shows the list and writes nothing.

`setup` also notes in SAP which release wrote the objects. An older release does
not write over newer ones: upgrade the program. A build without a release number
cannot compare, and says so.

If you use 2026.12.28 today, write its three changed classes by hand, in this
order:

```bash
erpl-rev abap export abap-out
export SAP_PASSWORD=...
adt() { uvx erpl-adt --host <host> --port <port> --client <client> \
        --user <user> --password-env SAP_PASSWORD --timeout 600 "$@"; }
adt source write ZCL_ERPL_REV_UTIL  --file abap-out/zcl_erpl_rev_util.abap  --activate
adt source write ZCL_ERPL_REV_DELTA --file abap-out/zcl_erpl_rev_delta.abap --activate
adt source write ZCL_ERPL_REV_CDC   --file abap-out/zcl_erpl_rev_cdc.abap   --activate
```

Add `--transport <request>` if the objects are in a transportable package.
Do it at a quiet moment, because activating can end a running job.

## An empty read no longer empties a `SNAPSHOT` or `APE_FULL` target

Before, a run whose source gave no rows deleted every row of the target. Now the
run fails and the target stays as it was, because a wrong filter or a missing
right looks exactly like an empty source.

- If a source of yours is really empty at times, allow it for that target before
  the upgrade or after the first failed run: run its `sync create` command again
  with `--allow-empty-reload` added. Give `--cadence` again, or it falls back to
  `nightly`. Targets that already have the flag (set for full
  reloads) are allowed.
- The change is in the server, so it applies as soon as you upgrade the binary.

Upgrade the ABAP objects too (`erpl-rev setup`). They keep the text of a CDS view
that is read and refuse triggers on a view. The control database gets a new table,
`_erpl_rev_source_def` (version 12).

## A read with far fewer rows is refused too

Before, only a read without any row was refused, and only by `SNAPSHOT`, `APE_FULL`
and the full reload `F`. A user who may see only some rows of a source gets those
rows and no error, and the run removed the others from the target. `replicate` and
`mass run` replaced their target with whatever they read.

Now all of them keep the target when the read gives no rows, or less than half of
the rows in a target of 100 rows or more
([the rule](delta.md#load-types)).

- **If a target of yours may really shrink that much**, register it with
  `--allow-empty-reload`. Targets that have the option keep working as before.
- **If you load smaller and smaller samples into one table** with `replicate`, add
  `--allow-empty-reload`, or tick **Target may shrink** in the report. With a filter
  or a row limit only an empty read is refused.
- `SNAPSHOT`, `APE_FULL` and `F` change with the server. `replicate` and `mass run`
  need the new ABAP objects as well (`erpl-rev setup`).

## `replicate --parallel` loads in parallel

`--parallel`, `--jobs` and `--part-col` had no effect when the command ran through the
driver class, which is the normal way: the load ran in one job. Now they work, so such a
command needs free background work processes in SAP. With `--no-truncate` or
`--maxrows` they are refused. Upgrade the ABAP objects as well.

## The APE methods are a class of their own

`APE_FULL` and `APE_DELTA` use SAP's replication engine (DHAPE), which ECC and older
S/4HANA releases do not have. Their code was in `ZCL_ERPL_REV_DELTA`, and there SAP
could not activate that class, so no delta method worked at all. Now it is in
`ZCL_ERPL_REV_APE`, and the delta class calls it only for a target with one of the two
methods.

- **With the engine:** upgrade the ABAP objects (`erpl-rev setup`). It writes the new
  class as well. Registered targets and their subscriptions stay as they are.
- **Without it:** `setup` leaves the class out and says so. The other methods work.
  This was tried with the engine's names taken out of the source, not on an ECC
  system.
- **If you import a transport** into a system without the engine, take
  `ZCL_ERPL_REV_APE` out of the request. Otherwise the import reports an error for
  this one class.

## A load no longer tries to read and send at the same time

Each package but the first was offered to SAP as an asynchronous call. SAP refuses such
a call at an external server, so the package was then sent in the normal way. Now it
is sent once. The data are the same. For a faster load, use `--parallel`.

## Several servers at one SAP system

Nothing to do for a single server: names, jobs and triggers stay as they are.

The ABAP objects are shared, so upgrade them once, first, with plain
`erpl-rev setup` at a quiet moment (activating can end a running job). Then
upgrade each server. There is nothing to migrate. `setup` writes the objects that
differ or are missing. It regenerates the function modules if some are missing,
if no server answers and no other one is there, or if `ZCL_ERPL_REV_MKFM`
changed and no other server is there. With another server there it tells you to
run that class yourself. Saved report variants keep working: in a variant saved
before, the new field **Destination** means `ERPL_REV` and **Target may shrink** is
off. `setup` changes an existing `ERPL_REV` destination only with
`--program-id` or `--gwserv`. `setup --destination` never writes over the shared
objects. Releases before 2026.12.27 did not upgrade a working system at all.
A second server is added with
[`setup --destination`](server.md#a-second-server-at-the-same-sap-system).

## Columns named like an SQL word, and names with a slash

Columns such as `PRIMARY`, `ORDER` or `GROUP`, and columns such as `/BIC/ZFIELD`,
can now be replicated. SAP's unit table `T006` is an example.

- Upgrade both the binary and the ABAP objects (`erpl-rev setup`). The repair
  needs both. The order does not matter.
- Existing targets need nothing. No reload, and column names stay as they are.
  If you registered the keys or the change column of a target in quotes, register
  it again: the same command, without the quotes. Otherwise its next cycle stops
  with an error.
- With only the ABAP side new, a full load of `T006` leaves an empty table and
  fails at the first package. The next full load with the new binary replaces it.
- With only the binary new, such a table fails as before.
- In your own SQL, write these names in quotes. See
  [`sql-console.md`](sql-console.md#column-names-that-need-quotes).

## Parallel and mass loads could leave out rows with small letters

The background worker turned its filter into capital letters. A key range up to
`ttj` ended at `TTJ`, and the rows behind it were missing without an error. This is
repaired in the report `Z_ERPL_REV_REPL_WORKER`, so upgrade the ABAP objects.

Load a table again if both hold:

- you loaded it with `mass run`, or in parallel (`--parallel`, `--jobs`), and
- it was cut on a text column with small letters in its values, or `--where` holds
  a value with small letters.

To see whether rows are missing, compare the number of rows with SAP. Loads cut on a
number, without such a value in `--where`, were not affected.

## SNAPSHOT schema changes, change log, and concurrent runs

For anyone coming from 2026.9.26.1 or earlier:

- Upgrade both the binary and the ABAP objects (`erpl-rev setup`). The ABAP change
  is in `ZCL_ERPL_REV_DELTA`: it takes the per-target lease in one statement. With
  the new binary and the old class, two runs of the **same** target started at the
  same instant can both take the lease.
- The first run of a `SNAPSHOT` target **adds the source columns it was missing**,
  including those left out by an earlier `replicate --columns` seed.
- A `SNAPSHOT` (or `APE_FULL`) target registered with `--log` starts writing its
  change log at its next run. The log begins with the changes of that run; it holds
  no baseline of the rows already in the target.

## Do this first: upgrade the ABAP side before the binary

The server and the ABAP objects are one interface split across two release
vehicles. This release **adds a function module and a report**:

| Object | What it is |
|---|---|
| `Z_DUCKDB_PLAN` | one generic FM the server calls for every new action (`BEGIN_CYCLE`, `CYCLE_COMMIT`, `TICK`, `VALIDATE`, `SPLIT`, `CDC_STATUS`, …) |
| `Z_ERPL_REV_DAEMON` | the polling report that runs replication continuously in one background work process |

and **adds optional parameters** to two existing interfaces (`IV_IMAGES` on
`Z_DUCKDB_CDC_APPLY`, `p_portid` on `Z_ERPL_REV_REPL_WORKER`). They are optional
precisely so that the order below is recoverable rather than fatal.

```bash
erpl-rev setup      # writes the ABAP objects that changed, and the function modules
erpl-rev doctor     # names objects that differ from the ones of the program
```

> **`doctor` does not check the SIGNATURES of the function modules.** A system
> with an older `Z_DUCKDB_PLAN` (the name present, the parameters not) passes
> `doctor` and then fails at run time with an RFC parameter error that names the
> parameter but not the cause. If you see one, run the class that generates the
> modules: `uvx erpl-adt object run ZCL_ERPL_REV_MKFM`, with the connection
> options shown above. `setup` runs it only when the class itself changed or
> modules are missing.

## The control database migrates itself, and only forwards

On first open the binary applies migrations **v2 through v12** to your existing
`.duckdb` file. It is in place and automatic; there is no export/import step.
(v9 adds the APE subscription/spill state, v10 the release-gate override and
warning, v11 the registered column subset, v12 the texts of the views read.)

- **A file is never downgraded.** An *older* binary opening a *newer* file refuses
  to open it and names both versions, rather than failing deep inside a query for a
  column it does not know about. So roll the binary forward on every machine that
  shares a control database, and **back up the file before the first upgraded
  start** if you want the option to roll back.
- `_erpl_rev_schema_version` is a history table, one row per migration, recording
  which binary applied what and when. After an upgrade incident that is the first
  thing to read. See [`control-tables.md`](control-tables.md).

## Your first cycle after upgrading will read more rows than usual

This is expected, it is not a fault, and it is the whole point of the release.

Previously the watermark advanced to a `max(chg_col)` taken *after* the read
finished. Any row committing during the read carried a value below that maximum and
was therefore below the next cycle's floor — **lost, permanently**. `safety_secs`
was a column, a parameter, a CLI flag and a screen field that nothing read.

Now every cycle reads a half-open window `(floor, ceiling]` where the ceiling is
`read_start − safety_secs`, and **the watermark advances to that ceiling, never to
the maximum of the rows that happened to be delivered**. Two consequences:

- The first cycle re-reads roughly `safety_secs` worth of already-delivered rows,
  and every cycle after it keeps re-reading that overlap. Re-delivery is harmless —
  the merge is a keyed upsert, so a row that arrives twice lands once. It shows up in
  `_erpl_rev_run_stats` as a `rows_read` that covers more than the interval's real
  changes, with `wm_from`/`wm_to` recording the window each cycle actually read. It
  is not a bug report.
- If you had a target running with a large `safety_secs`, its first upgraded cycle
  is correspondingly large. Nothing breaks; it may just take a while.

**Rows lost before the upgrade are not recovered by it.** The fix stops the bleeding;
it cannot know what already went missing. If a target's completeness matters, run
`sync validate` against it, or re-seed it with load type `L`. See
[`delta.md`](delta.md) for both.

## Throughput has moved, deliberately

Every cycle now **stages unconditionally**, so the merge, the change-log append and
the watermark advance are one transaction for every target rather than only some.
That costs a full write-and-read of the delta per cycle, and the previously published
per-cycle throughput number no longer describes this build.

The guarantee bought with it is the one worth having: a cycle that dies leaves the
watermark unmoved and an orphaned staging table that is free to discard, so it is
simply replayed. There is no half-applied state to reason about.

Re-measure on your own hardware before quoting a number.

## Trigger CDC: a rename, and a new mode you have to ask for

- **`FULL_IUD` is now `IMAGE_IUD`.** Migration v3 rewrites stored values, and the old
  spelling is accepted on read permanently. Nothing to do.
- **`KEYS_IUD` is new** — `AFTER INSERT/UPDATE/DELETE` logging keys only, with the
  cycle re-reading the source for the values.
- **Existing registrations keep the mode they have, and are never silently
  re-provisioned.** Changing a target's mode re-creates its triggers, so it is
  something you ask for, not something an upgrade does to you.
- The default for a *new* provision is still `DELETE_ONLY`.
- **`cdc provision` no longer starts over by itself.** On a target that captures
  already it used to drop the triggers and the log, with the changes not fetched yet.
  It is now refused; `--replace` does it, and the target needs a new load afterwards.
  If a script of yours provisions before each start, take that step out of it. The
  refusal comes from the server, so it applies as soon as you upgrade the binary;
  `--replace` needs the new ABAP objects.

See [`cdc.md`](cdc.md).

## Things that are new but optional

None of these run unless you start them.

| | |
|---|---|
| **The daemon** | `erpl-rev daemon start` — continuous replication at a per-target cadence, in one background work process. Until you start it, the existing periodic report drives replication exactly as before. [`daemon.md`](daemon.md) |
| **Monitoring** | `erpl-rev top` (a terminal monitor), a Prometheus text endpoint (`erpl-rev serve --metrics-port`), and an ALV report — all three read the same two views, so they cannot disagree. [`operations.md`](operations.md) |
| **Operator verbs** | `sync set-wm`, `sync preview`, `sync validate`, `sync unpark`, `cdc status`, `cdc repair`, `mass run`, `sub` — all queued through the command table, so none of them need the right to create ABAP. |

## Known limits, stated plainly

- **Customer-written conversion exits are not supported by the SQL path.** The
  built-in transformations (`erpl_rev_alpha_in/out`, `erpl_rev_curr_amount`,
  `erpl_rev_xfeld`) are DuckDB macros; an exit written in ABAP has no equivalent and
  is not called. If a field depends on one, transform it downstream.
- **`doctor` does not verify function-module signatures** (above).
- **`KEYS_IUD` was unusable before this release** — five defects, three of them
  silent data loss, in a mode no test had ever exercised. It is now covered by a
  live end-to-end arm and measured; see [`perf-results.md`](perf-results.md). If you
  provisioned a `KEYS_IUD` target on an earlier build, re-seed it: its cycles
  deleted rows they should have updated.
- **Trigger CDC is HANA only.** The dialect seam exists; Oracle/Db2/MSSQL/ASE refuse.
