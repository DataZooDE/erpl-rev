# Running the server

The server is the process that registers at the SAP gateway and holds the DuckDB
file open. Everything else — the CLI, the ABAP reports — talks to it or to the file.

## Where your data is

```
./erpl-rev.duckdb
./erpl-rev-ERPL_REV_QA.duckdb     # a server with the destination ERPL_REV_QA
```

A plain DuckDB file, in the working directory unless you say otherwise with
`--db` (or `ERPL_REV_DB_PATH`). `--db :memory:` throws it away on exit.

A file belongs to the server that used it. A server with another name refuses to
start on it. If it is a copy that you made on purpose, take the old name out
first: `erpl-rev sql --db <file> --destination <old name> "DROP VIEW erpl_rev_server"`.

Three ways to read it:

```bash
erpl-rev sql "SELECT * FROM mara LIMIT 10"   # while the server runs, through quack
duckdb erpl-rev.duckdb                       # once the server has stopped
```

…and from anything that speaks DuckDB — a notebook, a BI tool — by attaching over
quack while the server is up. Only one process may have a DuckDB file open for
writing, which is why `erpl-rev sql` goes through the server rather than around it.

## The quack listener, and its token

`quack` is a DuckDB network server the process runs **on by default, bound to
loopback** (`quack:localhost`, port 9494). The CLI uses it to read the live database.

It generates a random auth token at boot and writes the connection details to:

```
$XDG_RUNTIME_DIR/erpl-rev/server.json      # else $XDG_STATE_HOME, else ~/.local/state
                                           # server-<destination>.json for another one
```

`erpl-rev sql` and `sync ls|show` find it there themselves. You only need the token
to connect from something else:

```sql
-- from another DuckDB
SELECT * FROM quack_query('quack:localhost', 'SELECT 42', token => '<token>');
```

erpl-rev embeds DuckDB 2.0.1. To hand data to an offline reader as a file, have the server write it out instead:

```bash
erpl-rev sql "COPY (SELECT * FROM mara) TO 'mara.parquet' (FORMAT parquet)"
```

The **server** process writes the file, so a relative path is resolved against its
working directory; give an absolute path if in doubt.

Pin it with `--quack-token` if you would rather it not change on restart, widen the
bind with `--quack-listen quack:0.0.0.0:9494` (see [`security.md`](security.md) before
you do), or turn it off entirely with `--no-quack` — after which `erpl-rev sql` needs
the server stopped so it can open the file directly.

## Connecting to SAP

| flag | env | default | |
|---|---|---|---|
| `--gwhost` | `ERPL_REV_GWHOST` | `localhost` | gateway host |
| `--gwserv` | `ERPL_REV_GWSERV` | `3300` | gateway service, i.e. `sapgw<NN>` |
| `--destination` | `ERPL_REV_DESTINATION` | `ERPL_REV` | the name ABAP calls this server by |
| `--program-id` | `ERPL_REV_PROGRAM_ID` | the destination | must match the `reginfo` line |

Registration is **outbound**: the server dials the gateway. Nothing needs to reach
*it*, and it supplies no SAP credentials — the gateway's `reginfo` decides whether the
program ID may register from this host.

Watch for the registration state, not just the listening line:

```
INFO [server] registration state from="starting" to="running"
```

`broken` means the gateway refused it, almost always a `reginfo` that does not name
this host and program ID.

## A second server at the same SAP system

Each server has one name, its **destination**: `ERPL_REV`, or a name that starts
with `ERPL_REV_` (at most 25 of A-Z, 0-9 and `_`, no `__`, not ending in `_`). Three
steps add a second one:

```bash
erpl-rev setup --destination ERPL_REV_QA                 # one new line in SM59
# add the reginfo line from the handout, then:
erpl-rev --destination ERPL_REV_QA --db erpl-rev-qa.duckdb
erpl-rev doctor --destination ERPL_REV_QA
```

The program ID is the destination, unless a program ID is given at the same or a
higher level (command line, then environment, then config file). The program ID
`ERPL_REV` is refused for every other server, and `setup` refuses a program ID that
another destination already uses.

**Separate:** the database file, the targets and their state, the schedule and
daemon jobs, the triggers and their log tables, the APE subscriptions, the state
file (`server-ERPL_REV_QA.json`) and the quack port (a free one, unless
`--quack-listen` says otherwise).

**Shared:** the ABAP objects, the function group `ZERPL_REV` and the gateway.
Upgrading the ABAP upgrades every server's ABAP at once.

Commands find the name by asking the server they talk to. `--destination` (or
`ERPL_REV_DESTINATION`) says which server is meant; without it, `ERPL_REV` is
meant. If only other servers run, a command without a name stops and says which
run. A command that asks for one server and reaches another stops and changes
nothing. A command for a named server that does not run here and has no database
file stops too, and creates no file.

`--dry-run` and `--print-abap` take the name you give. Without one they ask the
server or the database file, as the command itself would. They contact no SAP
system, queue no command, and create or change no file.

Never start two servers under one program ID: the gateway spreads the calls over
both, and loads fail or land in the wrong database. Every load, cycle, queued
command and change of triggers pings the server first and stops if two answer.
`doctor` says so too. The gateway goes round all registrations in a ring, so they
ask once more than a server registered itself (`ERPL_REV_REG_COUNT`). Two servers
older than this version cannot be told apart.

`setup --destination` creates the destination and nothing else. It never changes
`ERPL_REV`. It stops if the ABAP objects are older than the command line or do not
run, and if the destination exists with other values (`--program-id` or `--gwserv`
change it). Plain `setup` changes an existing `ERPL_REV` only with those two.
To remove a server, see [`operations.md`](operations.md#adding-and-removing-a-server).

If this host has no route to the gateway at all, there is a tunnel —
[`tunnel.md`](tunnel.md), which opens by telling you that you probably do not need it.

## Boot SQL: publishing targets and secrets

`--init-sql` / `--init-file` run once at boot on a global connection. This is where
`INSTALL`/`LOAD`, `CREATE SECRET` and `ATTACH` go, so replication can write to
parquet, Postgres, DuckLake, Iceberg or BigQuery — see
[`publishing.md`](publishing.md).

Keep the file `0600`: it holds credentials.

## Logging

Environment only — there are no flags for these:

| env | |
|---|---|
| `ERPL_REV_LOG_LEVEL` | `info` by default; `debug` is very verbose |
| `ERPL_REV_LOG_FORMAT` | `text` or `json` |

## Running it as a service

`deploy/erpl-rev.service` is a systemd unit to start from. The two things it needs
that a shell does not give you: a working directory the service account can write the
DuckDB file into, and the gateway settings in the environment.

Container users: [`docker.md`](docker.md). Everything above is the same, configured
through `ERPL_REV_*` variables, with `/data` as the volume.

## Full flag list

```bash
erpl-rev --help
```

This page covers what an operator needs. `--help` is the complete surface, including
the tunnel flags and the metrics port.
