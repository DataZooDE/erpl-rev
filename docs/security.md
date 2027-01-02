# erpl-rev — Security & Basis hardening

erpl-rev is a **registered external RFC server**: a C++ process registers a
PROGRAM_ID at the SAP gateway, and ABAP calls it via a type-T RFC destination.
This is the part SAP Basis scrutinises most. The guidance below is what makes the
solution **safe to run in production** (and not the dev shortcut we used while
building it).

> ⚠️ The dev/test setup used `gw/acl_mode=0` (open gateway). **Never do that in
> production.** Use an explicit `reginfo` allow-list as below.

## 1. Components & trust boundary
| Piece | What it is |
|---|---|
| `erpl_rev_server` | external C++ process, registers `PROGRAM_ID=ERPL_REV` at the gateway |
| RFC destination `ERPL_REV` | type **T**, **registration mode** (`method='R'`), points at the gateway |
| Function group `ZERPL_REV` | the 9 RFC FMs ABAP calls (`Z_DUCKDB_QUERY/INGEST/SNAPSHOT_MERGE/OPEN/FETCH/CLOSE/PLAN/CDC_PLAN/CDC_APPLY`) |
| RFC user | the ABAP-side identity for calls into the function group. **Not** a login for the server: a registered RFC server supplies no SAP credentials — it presents a PROGRAM_ID and the gateway's `reginfo` decides |

ABAP→server traffic carries **table data** (SAP business data leaving the system),
so it must be access-controlled and, off-box, encrypted (SNC).

## 2. Gateway registration ACL — `reginfo` (mandatory)
Allow **only** this program to register, **only** from the server's host. Maintain
via **SMGW → Goto → Expert Functions → External Security → Maintain ACL Files**
(or the files referenced by `gw/reg_info`).

```
# reginfo — one line, no wildcards on TP/HOST
P TP=ERPL_REV HOST=<server-host-or-ip> ACCESS=<as-host> CANCEL=<as-host>
# deny everything else
P TP=* HOST=*local* ACCESS=*local* CANCEL=*local*
D TP=*
```
- `TP` = the PROGRAM_ID (exact, no `*`).
- [A second server](server.md#a-second-server-at-the-same-sap-system) gets a second
  line of its own, before `D TP=*`, and may run under its own service user. The
  ABAP objects and the `S_RFC` role are the same for all. Its jobs and its state
  file carry its name.
- `HOST` = the host(s) the server runs on (FQDN/IP; comma-list if HA). No `*`.
- `CANCEL` = who may cancel the registration (keep tight).
- Keep `gw/acl_mode=1` (default) so the ACL is enforced.

`secinfo` is for *started* programs; our server is *registered*, so `secinfo`
needs no entry for it (leave it restrictive for everything else).

## 3. Transport-layer encryption — SNC (recommended; required off-box)
If the server runs on a different host than the gateway, protect the channel with
**SNC** (SAP CommonCryptoLib on both ends, X.509 key pairs/PSE):
- Server: NW RFC SDK SNC params (`SNC_LIB`, `SNC_MYNAME`, `SNC_PARTNERNAME`).
- Gateway: `snc/enable=1`, and require SNC for the registration.
- Same-host loopback only → SNC optional but still recommended.

> **Known gap, stated plainly.** erpl-rev does not configure SNC itself — the RFC
> connection parameters it passes are `program_id`, `gwhost`, `gwserv` and
> `reg_count`, with no SNC pass-through. Setting the variables above therefore
> means configuring the NW RFC SDK out of band (`sapnwrfc.ini` / its own
> environment), and `doctor` cannot confirm it took effect. **Until that is
> implemented, an off-box deployment carries SAP business data in cleartext
> unless something else encrypts the leg.**
>
> An optional [tunnel](tunnel.md) (`--tunnel-secret`) is one such something: a
> WireGuard mesh or SSH forward encrypts the pipe. It is **not** a substitute for
> SNC — the mesh protects the channel, SNC proves the identity at each end — and
> it must not be presented to a Basis team as one.

### What runs on the server host
The §7 assurances below are about the SAP system, and all of them hold. They say
nothing about this machine, so for completeness:

| Component | Provenance | Outbound |
|---|---|---|
| `erpl_rev_server` | this project; single static binary, DuckDB linked in | the SAP gateway; PostHog telemetry unless opted out |
| `quack` extension | DuckDB signed extension repository, over HTTPS | none (it listens) |
| `erpl_tunnel` extension — **only with `--tunnel-secret`** | DuckDB **community** repository, signed, over HTTPS | its control plane (self-hostable), DERP relay, UDP 41641/STUN with 443 fallback |
| `httpfs` / `motherduck` / catalog extensions — only if your init SQL loads them | DuckDB signed extension repositories | your object store / warehouse |

Nothing here needs `allow_unsigned_extensions`, and erpl-rev never enables it.

A mesh control plane is **new audit surface**: enrollment, key minting and ACL
edits appear in none of SMGW, `gw/logging` or UCON, and whoever administers the
tailnet can grant reachability to the gateway. Put it under the same change
control as the gateway itself, prefer a self-hosted control plane, and ship its
logs where the SAP logs go.

## 4. RFC user — least privilege
Create a dedicated **Communications**-type user (no dialog logon) for the FM calls
and give it only the delivered role:
- Role **`ZERPL_REV_RFC`** → `S_RFC` for **function group `ZERPL_REV` only**
  (`RFC_TYPE=FUGR`, `RFC_NAME=ZERPL_REV`, `ACTVT=16`). Nothing else.
- The replicator/console reports run under the *end user's* own authorizations,
  gated by who may execute them (`S_PROGRAM` / transaction). **CDS views enforce
  their DCL automatically**; for tables and views erpl-rev checks the user's
  display right before it reads ([6a](#6a-two-different-users-two-different-authorisations)).
  The **native (ADBC)** BW calc-view path reads **cross-client** and needs
  `S_TABU_SQL` — treat it as privileged.
- Do **not** grant `S_RFC = *`. Do **not** reuse `DDIC`/`SAP*`.

Minimal `S_RFC` authorization (PFCG):
```
S_RFC: ACTVT=16, RFC_TYPE=FUGR, RFC_NAME=ZERPL_REV
```

## 5. UCON & monitoring
- Put the FMs on a **UCON** communication assembly (enforcement mode) so only
  explicitly exposed FMs are RFC-callable.
- Enable **gateway security logging** (`gw/logging`) and alert on denied
  registrations/calls. Review `SMGW` regularly.

## 6. Server host hardening
- Run as a non-root service account; see `deploy/erpl-rev.service`.
- Credentials for external publish targets (Postgres/DuckLake/object store) go in
  the server's **`--init-file`** (CREATE SECRET / ATTACH), never on the RFC wire,
  never in ABAP. Restrict that file to the service account (`chmod 600`).
- **The quack network listener is ON by default**, bound to loopback
  (`quack:localhost:9494`) and always token-protected. It is what the
  `erpl-rev sql` / `sync` subcommands use to reach a running server, so turning
  it off means those commands only work while the server is stopped.
  - `--no-quack` (or `ERPL_REV_NO_QUACK=1`) disables it entirely.
  - Exposing it beyond loopback requires an explicit non-loopback
    `--quack-listen`; only then is `allow_other_hostname` passed.
  - Pin the token with `--quack-token` and treat it as a secret. When quack
    generates one, it is written to the runtime state file below rather than
    only logged.
- **The runtime state file** (`$XDG_RUNTIME_DIR/erpl-rev/server.json`, mode
  `0600`) records the listen URI, the quack token and the pid so a CLI process
  on the same host can find the server. It holds a secret: it is written
  atomically, never world-readable, and removed at shutdown. On a shared host,
  anyone who can read it can query the DuckDB — which is the same trust boundary
  as the DuckDB file itself.

## 6a. Two different users, two different authorisations
- The **RFC user** needs only `S_RFC`
  (`ACTVT=16`, `RFC_TYPE=FUGR`, `RFC_NAME=ZERPL_REV`) — the nine `Z_DUCKDB_*`
  modules and nothing else. It needs **no** developer rights.
- The user who runs **`erpl-rev setup`** needs **`S_DEVELOP`** (`OBJTYPE=CLAS`,
  `ACTVT` 01 and 02, plus PROG/INTF/TABL), because setup creates and activates
  ABAP. This is a developer authorisation; do not grant it to the service user.
  On a production system, import the transport instead (docs/INSTALL.md) and
  never run setup there at all.
- The `sync` and `replicate` subcommands, and the others that SAP executes, need
  **no right to create or change ABAP** once `ZCL_ERPL_REV_CLIDRV` is deployed.
  They write the command into a DuckDB table and the driver executes it, so the
  parameters travel as data and nothing is created in SAP. What they need
  depends on who starts the driver:
  - **With `--queue-only`: nothing.** The CLI does not contact SAP at all, and the
    periodic `ERPL_REV_DELTA` job drains the queue.
  - **Without it, the right to start that one class.** The CLI starts it through
    ADT, so its user needs, beside the rights for ADT itself:

    | Object | Values |
    |---|---|
    | `S_DEVELOP` | `ACTVT` 03 and 16, `OBJTYPE` `CLAS`, `OBJNAME` `ZCL_ERPL_REV_CLIDRV` (and `ZCL_ERPL_REV_DIAG`, for `doctor`) |
    | `S_ABPLNGVS` | `ACTVT` 16, `ABP_LNG_VS` one blank (standard ABAP); older systems do not have this object |

    If SAP does not start the class, the CLI prints SAP's answer, takes the
    command back so that it does not run later, and ends with exit code 1.
    `doctor` checks these rights (`sap.driver`).
  - **Without the driver class, or for a server other than `ERPL_REV`**, they
    generate a temporary class `ZCL_ERPL_REV_CLI_*`, which needs `S_DEVELOP` and
    `S_ABPLNGVS` with `ACTVT` 01 and 02 as well.
- **Every load needs the right to display its source**, for the user in whose name
  it runs: the one who starts the driver or a report, or the user of the background
  job. The rights are those of `SE16`, either one is enough:

  | Object | Values |
  |---|---|
  | `S_TABU_NAM` | `ACTVT` 03, `TABLE` the table, view or CDS view |
  | `S_TABU_DIS` | `ACTVT` 03, `DICBERCLS` the authorisation group of the table (`&NC&` if it has none) |

  A table named in a condition or a CDS parameter needs them too. The check comes
  before each load, `sync run`, `sync validate`, `mass run` and trigger cycle, and
  the message names the missing right. A **native** source needs `S_TABU_SQL`
  with `ACTVT` 33 and `*` for `TABLE` and `TABOWNER`, because its text can name
  anything.
- **The trigger tier** runs statements in the database that the server writes. SAP
  runs only those of this tier: the sequence, the log table and the triggers of this
  server, their removal, reading and pruning the log, and looking for them in the
  catalogue. It refuses any other text. Setting up a trigger needs the display
  right on its table.
- `erpl-rev doctor` needs no developer right: it only reads, and it reports whether
  `S_DEVELOP` is present so the gap is visible before anyone tries to deploy.

## 6b. Sending only some rows and columns
A CDS view with a condition, replicated instead of its table, sends only the rows
and columns it returns, however it is loaded
([recipe](delta.md#only-the-wanted-rows-a-view-in-sap)).

- **Rights.** The user who runs the load needs the display right for the view, not
  for the table under it. For rights on rows, add an access control (DCL) to the
  view; SAP applies it to every read of the view, for the user who runs the load.
  Without that right SAP returns **no rows and no error**. A `SNAPSHOT` run or a
  `replicate` then fails and keeps the target. A user with a right
  for only some rows gets only those. The load is refused when that is less than
  half of what the target holds ([the rule](delta.md#load-types)). When the hidden
  part is smaller, the load removes it from the target: give the user of the loads
  the right for all rows that the target should have.
- **Keep the table itself closed.** A user who may display the table can still
  replicate it as a whole. Give the user of the loads the right for the view only.
- **It does not clean up.** Rows loaded from the table before stay on the server
  until you drop that target.
- **The record of the text** in `_erpl_rev_source_def` is written by the ABAP side
  just before a load. It holds the text of the view itself, not of anything below
  it, and it is no tamper-proof log. It holds whatever values the condition names.

## 7. What erpl-rev does NOT do (assurances for Basis)
- **Non-modifying**: ships only `Z*` objects in package `ZERPL_CORE`; modifies **no** SAP
  standard repository/customizing objects; no kernel/core changes.
- No background daemons inside SAP; the only persistent process is the external
  server you control.
- Uninstall = delete the `ZERPL` package (transport of copies / object deletion),
  remove the destination + reginfo line, stop the server.
