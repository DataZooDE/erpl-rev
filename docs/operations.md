# Running erpl-rev

The day-to-day runbook. Anything here that makes SAP *do* something goes through the
SAP command queue, so it needs no right to create ABAP and no generated ABAP, and it is
recorded. It does need the right to
[start the driver class](security.md#6a-two-different-users-two-different-authorisations),
except with `--queue-only`. The read-only ones — `sync ls`, `sync show`, `top` — read DuckDB directly,
do not contact SAP at all, and never prompt for SAP credentials.

## Registering a target

Before you begin: the server must be installed and reachable ([INSTALL.md](INSTALL.md)),
and you need a source you can read. Register, run once, verify rows match —
then automate.

```bash
erpl-rev sync create sales \
    --method WATERMARK --source VBAK --keys MANDT,VBELN \
    --chg-col AEDAT --wm-kind DATE --cadence hourly \
    --log
```

`sync create` is **create-or-update**: re-running it on an existing target
updates it, which is what makes registration scriptable. A field you do not name
on the command line is left as it was — so changing a cadence does not silently
turn off a target's change log.

Registration writes **intent**; it never writes engine state. The watermark, the
status, the failure count and the run history belong to the engine, and
registration cannot overwrite them. See [control-tables.md](control-tables.md)
for which column is which.

Registration checks configuration syntax only -- the method enum, required
flags, APE subscription shape. Whether the SAP source exists (a typo'd table
or CDS name) is proven at the first cycle: it registers, then the first run
fails with an SAP error naming the source. `--dry-run` reports the same
syntax-only verdict without writing anything.

For the APE methods (`APE_FULL`/`APE_DELTA` over CDS views) add
`--subscriber-process <NAME>` plus `--chunk-size`, `--wireformat`,
`--allow-unreleased`, and `--columns` as needed — see
[`delta.md`](delta.md#ape-path-details-apefull--apedelta-sap-dhape-extraction).
Retire an APE target with `erpl-rev sync drop <target>`; the reply says
`erase confirmed` only when SAP erasure is verified, otherwise
`erase unverified` (local registration is removed either way).

## Seeding and repairing

The ordinary first cycle is a `D` delta (or an initial load where the method
needs one); reach for the others only to repair. There are four load types —
`D` delta, `I` adopt a position, `L` initial load then
delta, `F` repair — and `F`, `I` and `L` are **one-shot**: set as a target's default
they run once and the target reverts to delta. What each does to the watermark, which
is the part that catches people out, is in
[`delta.md`](delta.md#load-types).

```bash
erpl-rev sync run sales --load-type F        # repair now
erpl-rev sync set-wm sales --wm-value 20260101000000   # re-deliver a window
```

`set-wm` records a run of its own. A watermark that moved with no record of who
moved it is the hardest kind of replication question to answer later.

**A reload will not empty a target by accident**: a `replicate`, a `mass run` and an
`F`, `SNAPSHOT` or `APE_FULL` run whose read gave no rows, or less than half of what the
target holds, is refused, because a wrong filter or a missing right looks the same. Use
`--allow-empty-reload` when the source really shrank — the rule is in
[`delta.md`](delta.md).

## Checking the data

```bash
erpl-rev sync preview sales --rows 20     # what a subscriber would see
erpl-rev sync validate sales              # compare against SAP, cell by cell
erpl-rev sync validate sales --full
```

`validate` compares canonical text per column, not row counts: a replica that is
the right size and the wrong content passes every count check there is. A
differing row count is itself a mismatch. The default comparison samples
(`--sample-rows`); reach for `--full` (cell-by-cell over the whole table)
only when counts match but content is suspect.

## Publishing

```bash
erpl-rev sub create warehouse --target sales --sink "PARQUET:/data/sales.parquet:FULL"
erpl-rev sub advance warehouse
erpl-rev sub ls
erpl-rev retain --target sales --window-days 7
```

A subscription's publish and its offset advance are one transaction: a failed
publish leaves the offset where it was, so nothing is skipped. Retention prunes
the change log to behind the slowest subscriber, or to the window when nothing
is subscribed.

The log appears on a target's first successful cycle. Before that there is no
log table, and every reader treats absence as "nothing logged yet".

## Mass loads

```bash
erpl-rev mass run --target hist --source BSEG --part-col BELNR \
    --split records --limit-rows 100000
```

The server cuts the portions and persists them before any worker starts, and
ABAP supplies only facts — the partition column's bounds and a row count — so
one code path cuts every strategy. At the end the run compares the rows in the target
with the source, counted before and after the load. Fewer than both is an error
("is not complete"), and the target stays as it is for you to look at.

**A mass load is parallel, not resumable.** If it dies part-way, re-run it: the
target is rebuilt from scratch. The persisted portion list records what was
planned, and nothing yet reads it back to resume — so a half-finished load is
not something to recover, it is something to repeat.

## Trigger targets

```bash
erpl-rev cdc provision --target sales --mode KEYS_IUD   # create the triggers
erpl-rev cdc status --target sales
erpl-rev cdc repair --target sales
```

Status is **derived from the database catalogue**, not read from the registry. A
trigger dropped out of band — a system copy, a transport, a DBA — leaves the
registry saying `ACTIVE` while nothing is captured, and nobody finds out until
rows are missing.

`repair` recreates only the objects the probe found missing. It does not re-run
the provisioning, which would recreate the shadow table and reset the position,
discarding every change captured since. For that reason `cdc provision` refuses a
target that captures already, unless you add `--replace`.

## Adding and removing a server

Adding is described in [`server.md`](server.md#a-second-server-at-the-same-sap-system).
To remove `ERPL_REV_QA`, in this order, with the server still running:

```bash
erpl-rev sync schedule --remove --destination ERPL_REV_QA
erpl-rev daemon stop --destination ERPL_REV_QA
erpl-rev sync drop <target> --destination ERPL_REV_QA     # APE targets: erases the subscription
```

Then tear down its trigger targets (ABAP lines in [`cdc.md`](cdc.md#with-a-second-server)),
stop the server, delete the destination in SM59 and its `reginfo` line.

## Watching it

A healthy target: the daemon is ticking (or the periodic job runs), status is
`IDLE`, the last run succeeded with no warning/error, and validation passes.
Check that first; the graph below is for throughput questions, not health.

```bash
erpl-rev top                      # the monitor: worst target first, refreshed every 2s
erpl-rev top --once               # one frame, for a script, a ticket or a log
erpl-rev top --once --graph --refreshes 3   # …with the throughput graph
```

**`LAG` is not freshness.** It is the time since that target last applied
something — on an idle target it grows, correctly. For how far behind the data
actually is, compare `_commit_ts` with `_applied_at` in the change log.

Keys: `q` quit, `r` refresh, **`g` throughput graph**, `n` run the selected target now,
`u` unpark it, `↑`/`↓` select.

### What the throughput graph measures, and what it does not

`g` opens a stacked graph of rows arriving per second, so several concurrent
replications read as contributions to one total. Two things are encoded at once:

| | |
|---|---|
| **Colour** | which target — one band colour per replication, keyed to its name |
| **Glyph** | which operation — `▲` insert, `◆` update, `▼` delete |

Colour cannot also carry the operation, and the operation cannot be a colour without
giving up the one thing the graph exists for, so the operation is a shape. The same
rule holds in the target table, where the `LAST CYCLE` column prints the three counts
the last completed cycle reported, in that target's own band colour.

It is **sampled, not instrumented**. erpl-rev has no internal throughput meter — a full
load writes one statistics row, at the end, so a graph fed from those would sit flat
and then jump. Instead the monitor counts each target's rows on every refresh and
differentiates. Consequences worth knowing before you read anything into it:

- **A rate needs two samples**, so a target draws nothing on its first one. A target
  that already holds a million rows is not replicating a million rows per second, and
  the graph deliberately refuses to say so.
- **The resolution is the refresh interval**, not the engine's real granularity. A
  burst finishing between two samples is spread across the interval.
- **Colour means which target, not how high.** That is a deliberate departure from the
  tool this borrows its look from, which spends colour on magnitude — one area cannot
  encode both, and showing concurrent targets is the point here. The height gradients
  are kept for the lag meter, where magnitude is the only thing being said.
- **Nothing is truncated, and a bucket that did anything is never drawn as nothing.**
  A bulk load and the change traffic after it differ by five orders of magnitude, so on
  an axis set by the load every ordinary change rounds to zero cells and the graph reads
  as idle while replication is working. Such a bucket is rounded **up** to a single cell
  at the baseline. That cell is an indicator — "some, below the resolution of this
  scale" — not a measured height; the legend carries the figure it stands for. The floor
  is on the bar, not on the bands inside it, so a trickle beside a bulk load *in the same
  bucket* still rounds to nothing.
- **The axis is the tallest bar in the window, and comes down when that bar leaves it.**
  There is no rule deciding when to rescale: the scale is the peak of the buckets
  actually drawn, so a load holds the axis up for as long as it is on screen and the axis
  drops on its own once it scrolls off the left. Everything drawn is honestly in
  proportion to the top of the axis.
- **Within one bucket the split is net.** Inserts and deletes come from the row count,
  which is the only signal that moves *during* a load; updates come from the cycle's
  own report, because an update changes no row count and counting cannot see it at
  all. So an interval that inserted three rows and deleted one draws two inserts. The
  `LAST CYCLE` column carries the exact figures — read that when the split matters.
- **Reported inserts and deletes are deliberately ignored.** Differentiating them as
  well would draw the same rows twice: once as they arrived, and again as one
  fabricated spike in whichever bucket the cycle happened to finish in.

The sampling costs one small count per target per refresh plus one aggregate over the
run statistics, and runs only while the graph is open. That is why it is a key rather
than always on.

`--refreshes N` runs N cycles at the real cadence **inside one process** and prints the
final frame. That is what makes the graph testable: a rate needs two samples, so a loop
of separate `--once` runs can never draw a band and would pass over a broken binary.

## Before a release

The release gate and the full test lanes are in [`testing.md`](testing.md).

## When something is wrong

| Symptom | Likely cause | What to do |
|---|---|---|
| Target never runs | `status = BLOCKED` | the registration cannot run; fix it and re-register |
| Target runs, no rows | cadence is `manual`, or nothing changed | `sync run <target>` to force one |
| `parked_until` set | repeated failures | read `last_error`, fix, then `sync unpark` |
| Reload, snapshot or `replicate` refused | the source gave no rows, or less than half of what the target holds | check the source filter, the client and the rights of the SAP user; allow it with `--allow-empty-reload` if the source really shrank |
| Subscriber sees nothing | the target has no change log | register with `--log`; the log starts at the next cycle |
| `cdc status` INCONSISTENT | a trigger is missing or invalid | `cdc repair --target T` — the position survives |
| Validation FAILED | the replica diverged | the run names the first mismatching row; repair with `--load-type F` |
| APE quiet new subscription warns | preparation is slow, CDC jobs lag, or the source is empty | `last_warning` on the row; check `S_DHCDC*` jobs, re-run converges when data arrives |
| APE FULL preparation timeout | no stream data after 60 polls | check CDC background jobs and authorisations |
| APE FULL stream stalled | no rows for 360 polls after first data, target untouched | the scan never got `lastBatch`; investigate the engine side, re-run |
| APE stale batch index | a cycle counter restarted below the merged position | do not retry blindly — check for a second server/DB writing the same target |
| APE subset drift | registered `--columns` changed since the target was built | `sync drop` + re-register with the intended set |
| `erase unverified` after drop | SAP erasure could not be confirmed | local registration is removed; verify the subscription in SAP (`DHAPE_SUBSCR`) and erase it there if it survives |
| "SAP did not start the driver class" | the user may not start `ZCL_ERPL_REV_CLIDRV` | grant the [two rights](security.md#6a-two-different-users-two-different-authorisations), or use `--queue-only`; the command was taken back, so run it again |
| Daemon not ticking | see [daemon.md](daemon.md) | |
| `Table ... __snap does not exist`, or rows in the wrong database | two servers under one program ID | stop one, or [give it its own name](server.md#a-second-server-at-the-same-sap-system) |

Everything above is visible in `erpl_rev_run_stats` and
`_erpl_rev_delta_state`; [control-tables.md](control-tables.md) documents both.
