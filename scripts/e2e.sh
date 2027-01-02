#!/bin/bash
# End-to-end test for erpl-rev against the live A4H docker system.
#
# Assumes one-time setup (see README / docs/enable-rfc-registration.md):
#   - A4H up with gw/acl_mode=0                 (scripts/start-sap.sh)
#   - the ABAP of this tree is deployed         (scripts/deploy-abap.sh)
#   - FMs Z_DUCKDB_QUERY / Z_DUCKDB_INGEST exist (deploy+run zcl_erpl_rev_mkfm)
#
# Builds, starts the server, deploys+runs the caller classruns, asserts results.
#
# THE SERVER'S NAME
# -----------------
# The run uses a server name of its own, so that it does not get in the way of an
# erpl-rev server that already works for somebody at the same SAP system:
#
#   ERPL_REV_E2E_DESTINATION  ERPL_REV or ERPL_REV_<something>, default ERPL_REV_E2E.
#                             If SAP has no such destination, it is created, and
#                             removed at the end.
#
# The ABAP classes are still shared: this runs with those that are deployed.
#
# REMOTE SERVER (proving a platform this box is not, issue #87)
# ------------------------------------------------------------
# The server does not have to run here. It registers at the SAP gateway over the
# network, so it can sit on a Mac or a Windows box while SAP and this script stay
# put -- which is the only way a Linux workstation can prove the registered-server
# path on another platform, and the gap CI cannot close.
#
#   ERPL_REV_E2E_REMOTE=mac \
#   ERPL_REV_E2E_REMOTE_BIN='~/erpl-rev/erpl-rev-macos-arm64' \
#   ERPL_REV_E2E_GWHOST=100.119.230.107 \
#   SAP_PASSWORD=... scripts/e2e.sh
#
#   ERPL_REV_E2E_REMOTE      ssh target the server runs on. Unset = this machine.
#   ERPL_REV_E2E_VBOX        VirtualBox VM name for a Windows server driven via
#                            VBoxManage guestcontrol (alternative to SSH).
#   ERPL_REV_E2E_VBOX_USER   Windows guest username (default: $USER).
#   ERPL_REV_E2E_VBOX_PWFILE Path to guest password file (default: ~/.vbox-guest-pw).
#   ERPL_REV_E2E_REMOTE_BIN  path to the erpl-rev binary THERE (already installed;
#                            this script cannot cross-compile one for it).
#   ERPL_REV_E2E_GWHOST      gateway address as the REMOTE host reaches it. The
#                            default `localhost` is this box, so remote runs must
#                            set it. Ports 3300 (gateway) and 50000 (ADT) have to
#                            be reachable from there.
#
# Remote mode skips the local build and the unit suite (they say nothing about the
# other platform's binary) and runs `--smoke` there instead; the ABAP stages are
# unchanged, because they are driven through SAP either way.
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# The RFC C ABI is erpl-proto's, from the pinned submodule. There is no SDK
# arm any more: this lane used to default to SAP's SDK, so the suite that is
# meant to accept the product exercised an implementation it does not ship.
ERPL_PROTO_ROOT="${ERPL_PROTO_ROOT:-$HERE/erpl-proto}"
# shared or static. Static puts the shim inside the binary, so `ldd` shows no
# RFC library at all -- which is what the released bundles do.
RFC_LINK="${RFC_LINK:-static}"
RFC_LIB_DIR="$ERPL_PROTO_ROOT/target/release"
VCPKG="${VCPKG_ROOT:-$HOME/.local/share/vcpkg}"
TRIPLET="${VCPKG_TRIPLET:-x64-linux}"
# Credentials come from the environment — never hardcode. Export SAP_PASSWORD before
# running (for the A4H trial it's the SAP-published developer-edition default).
: "${SAP_PASSWORD:?set SAP_PASSWORD in the environment before running}"
ADT=(--host localhost --port 50000 --user DEVELOPER --client 001 --password-env SAP_PASSWORD --timeout 600)

# The name of the server under test. Exported: the server and the CLI read it.
DEST="${ERPL_REV_E2E_DESTINATION:-ERPL_REV_E2E}"
[[ "$DEST" =~ ^ERPL_REV(_[A-Z0-9]+)*$ ]] && [ "${#DEST}" -le 25 ] \
  || { echo "ERPL_REV_E2E_DESTINATION: $DEST is not ERPL_REV or ERPL_REV_<name>" >&2; exit 2; }
export ERPL_REV_DESTINATION="$DEST"
STATE_FILE=server.json
[ "$DEST" = ERPL_REV ] || STATE_FILE="server-$DEST.json"

cd "$HERE"

# --- where the server runs -------------------------------------------------
REMOTE="${ERPL_REV_E2E_REMOTE:-}"
VBOX="${ERPL_REV_E2E_VBOX:-}"
VBOX_USER="${ERPL_REV_E2E_VBOX_USER:-${USER:-}}"
VBOX_PWFILE="${ERPL_REV_E2E_VBOX_PWFILE:-$HOME/.vbox-guest-pw}"
REMOTE_BIN="${ERPL_REV_E2E_REMOTE_BIN:-}"
GWHOST="${ERPL_REV_E2E_GWHOST:-localhost}"
LOCAL_BIN=./build/erpl_rev_server
SRV=""            # local pid, or the remote pid when REMOTE/VBOX is set

if [ -n "$REMOTE" ] && [ -n "$VBOX" ]; then
  echo "set either ERPL_REV_E2E_REMOTE or ERPL_REV_E2E_VBOX, not both" >&2; exit 2
fi
IS_REMOTE=""
[ -n "$REMOTE" ] || [ -n "$VBOX" ] && IS_REMOTE=1
TARGET_LABEL="${REMOTE:-$VBOX}"

if [ -n "$IS_REMOTE" ]; then
  [ -n "$REMOTE_BIN" ] || { echo "set ERPL_REV_E2E_REMOTE_BIN too" >&2; exit 2; }
  [ "$GWHOST" = localhost ] && { echo "set ERPL_REV_E2E_GWHOST: 'localhost' is this box, not $TARGET_LABEL" >&2; exit 2; }
fi
if [ -n "$VBOX" ] && [ -z "$VBOX_USER" ]; then
  echo "set ERPL_REV_E2E_VBOX_USER" >&2; exit 2
fi
if [ -n "$VBOX" ] && [ ! -r "$VBOX_PWFILE" ]; then
  echo "ERPL_REV_E2E_VBOX_PWFILE not readable: $VBOX_PWFILE" >&2; exit 2
fi

ps_quote() {
  printf "'%s'" "${1//\'/\'\'}"
}

# Run a PowerShell script inside the Windows VirtualBox guest via a per-user
# temp .ps1 file (deleted in the same invocation) because VBoxManage guestcontrol
# does not deliver stdin EOF to `powershell -Command -`, while still keeping
# SAP_PASSWORD out of argv and process listings.
vbox_ps() {
  local script="$1"
  local host_ps
  host_ps="$(mktemp /tmp/erpl_e2e_ps_XXXXXX.ps1)"
  local guest_ps="C:\\Users\\${VBOX_USER}\\AppData\\Local\\Temp\\erpl_e2e_cmd_$$_${RANDOM}.ps1"
  cat > "$host_ps" <<EOF
try {
$script
} finally {
  Remove-Item -Force -ErrorAction SilentlyContinue $(ps_quote "$guest_ps")
}
EOF
  VBoxManage guestcontrol "$VBOX" copyto --username "$VBOX_USER" --passwordfile "$VBOX_PWFILE" \
    "$host_ps" "$guest_ps" >/dev/null || { rm -f "$host_ps"; return 1; }
  rm -f "$host_ps"
  VBoxManage guestcontrol "$VBOX" run \
    --exe 'C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe' \
    --username "$VBOX_USER" --passwordfile "$VBOX_PWFILE" -- \
    -NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File "$guest_ps" | tr -d '\r'
  local rc="${PIPESTATUS[0]}"
  # VirtualBox guestcontrol encodes non-zero guest exit codes as 32 + code.
  if [ "$rc" -ge 33 ] && [ "$rc" -le 125 ]; then
    rc=$((rc - 32))
  fi
  return "$rc"
}

# Run a command where the server is. The command goes over ssh/guestcontrol on
# STDIN rather than in argv, so SAP_PASSWORD -- which the CLI stages need on the
# server's host -- never appears in the remote machine's process list.
on_server() {
  if [ -n "$REMOTE" ]; then
    printf '%s%s\n' "$REMOTE_ENV" "$(printf '%q ' "$@")" | ssh "$REMOTE" bash -s
  elif [ -n "$VBOX" ]; then
    local exe="$1"
    shift
    local ps_args=""
    local arg
    for arg in "$@"; do
      [ -n "$ps_args" ] && ps_args+=","
      ps_args+="$(ps_quote "$arg")"
    done
    # Invoke native Windows executables via ProcessStartInfo with exact
    # CommandLineToArgvW quoting so embedded double quotes and newlines survive
    # PowerShell 5.1 intact.
    vbox_ps "${VBOX_ENV}
function Quote-WinArg([string]\$a) {
  if (\$a.Length -eq 0) { return '\"\"' }
  if (\$a -notmatch '[\\s\"]') { return \$a }
  \$sb = New-Object System.Text.StringBuilder '\"'
  \$bs = 0
  foreach (\$ch in \$a.ToCharArray()) {
    if (\$ch -eq [char]'\\') { \$bs++ }
    elseif (\$ch -eq [char]'\"') {
      [void]\$sb.Append([char]'\\', \$bs * 2 + 1)
      [void]\$sb.Append([char]'\"')
      \$bs = 0
    } else {
      if (\$bs -gt 0) { [void]\$sb.Append([char]'\\', \$bs); \$bs = 0 }
      [void]\$sb.Append(\$ch)
    }
  }
  if (\$bs -gt 0) { [void]\$sb.Append([char]'\\', \$bs * 2) }
  [void]\$sb.Append('\"')
  return \$sb.ToString()
}
\$argv = [string[]]@(${ps_args})
\$psi = New-Object System.Diagnostics.ProcessStartInfo
\$psi.FileName = $(ps_quote "$exe")
\$psi.Arguments = (\$argv | ForEach-Object { Quote-WinArg \$_ }) -join ' '
\$psi.UseShellExecute = \$false
\$psi.RedirectStandardOutput = \$true
\$psi.RedirectStandardError = \$true
\$p = [System.Diagnostics.Process]::Start(\$psi)
\$outTask = \$p.StandardOutput.ReadToEndAsync()
\$errTask = \$p.StandardError.ReadToEndAsync()
\$p.WaitForExit()
[Console]::Out.Write(\$outTask.Result)
[Console]::Error.Write(\$errTask.Result)
exit \$p.ExitCode"
  else
    "$@"
  fi
}
# What the CLI needs to reach SAP from the server's host. Locally it is already
# in this shell's environment; remotely it has to travel.
REMOTE_ENV=""
[ -n "$REMOTE" ] && REMOTE_ENV="export SAP_HOST=$GWHOST SAP_PORT=50000 \
SAP_CLIENT=001 SAP_USER=DEVELOPER SAP_PASSWORD=$(printf '%q' "$SAP_PASSWORD") \
ERPL_REV_DESTINATION=$DEST; "
VBOX_ENV=""
[ -n "$VBOX" ] && VBOX_ENV="\$env:SAP_HOST=$(ps_quote "$GWHOST"); \$env:SAP_PORT='50000'; \$env:SAP_CLIENT='001'; \$env:SAP_USER='DEVELOPER'; \$env:SAP_PASSWORD=$(ps_quote "$SAP_PASSWORD"); \$env:ERPL_REV_DESTINATION=$(ps_quote "$DEST"); "
# The same connection details for a LOCAL run. They used to be set only in the
# remote case, so the CLI stages silently depended on the operator happening to
# have a saved erpl-rev config -- and failed with an empty --user on any machine
# that did not. The ABAP stages never noticed, because they go through erpl-adt.
if [ -z "$IS_REMOTE" ]; then
  export SAP_HOST="${SAP_HOST:-localhost}" SAP_PORT="${SAP_PORT:-50000}" \
         SAP_CLIENT="${SAP_CLIENT:-001}" SAP_USER="${SAP_USER:-DEVELOPER}"
fi
# The erpl-rev CLI, wherever the server is. `sql`/`sync`/`replicate` reach the
# server through its loopback quack listener, so they must run on its host.
cli() {
  if [ -n "$IS_REMOTE" ]; then on_server "$REMOTE_BIN" "$@"; else "$LOCAL_BIN" "$@"; fi
}
srv_kill() {
  [ -n "$SRV" ] || return 0
  if [ -n "$REMOTE" ]; then ssh "$REMOTE" "kill $SRV" 2>/dev/null
  elif [ -n "$VBOX" ]; then vbox_ps "taskkill /F /T /PID $SRV | Out-Null" >/dev/null 2>&1
  else kill "$SRV" 2>/dev/null; fi
}
fail() { echo "E2E FAIL: $*" >&2; srv_kill; exit 1; }

# Write a class from stdin, activate it and run it; its output goes to stdout.
run_class() {  # NAME
  local src; src="$(mktemp)"; cat > "$src"
  uvx erpl-adt "${ADT[@]}" object create --type CLAS/OC --name "$1" \
      --package '$TMP' --description 'erpl-rev e2e (temporary)' >/dev/null 2>&1
  uvx erpl-adt "${ADT[@]}" source write "$1" --file "$src" --activate 2>&1 \
      | grep -qE "Activated|Nothing to activate" || { rm -f "$src"; echo "$1 did not activate"; return 1; }
  rm -f "$src"
  uvx erpl-adt "${ADT[@]}" object run "$1" 2>&1
}
drop_class() {  # name in lower case
  uvx erpl-adt "${ADT[@]}" object delete "/sap/bc/adt/oo/classes/$1" >/dev/null 2>&1 || true
}
# $1: make | drop. Prints DEST THERE, DEST MADE or DEST GONE.
destination() {
  run_class ZCL_ERPL_E2E_DEST <<ABAPDEST
CLASS zcl_erpl_e2e_dest DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.
CLASS zcl_erpl_e2e_dest IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    SELECT SINGLE rfcdest FROM rfcdes WHERE rfcdest = '$DEST' INTO @DATA(lv_dest).
    IF sy-subrc = 0 AND '$1' = 'make'.
      out->write( 'DEST THERE' ).
      RETURN.
    ENDIF.
    IF '$1' = 'make'.
      CALL FUNCTION 'RFC_MODIFY_TCPIP_DESTINATION'
        EXPORTING destination = '$DEST' action = 'I' program = '$DEST'
                  gwservice = 'sapgw00' method = 'R' EXCEPTIONS OTHERS = 9.
      " Not made here, so not ours to delete at the end.
      IF sy-subrc <> 0.
        out->write( |DEST FAILED subrc={ sy-subrc }| ).
        RETURN.
      ENDIF.
    ELSE.
      CALL FUNCTION 'RFC_MODIFY_TCPIP_DESTINATION'
        EXPORTING destination = '$DEST' action = 'D' EXCEPTIONS OTHERS = 9.
    ENDIF.
    COMMIT WORK AND WAIT.
    SELECT SINGLE rfcdest FROM rfcdes WHERE rfcdest = '$DEST' INTO @lv_dest.
    out->write( COND string( WHEN sy-subrc = 0 THEN \`DEST MADE\` ELSE \`DEST GONE\` ) ).
  ENDMETHOD.
ENDCLASS.
ABAPDEST
  local rc=$?
  drop_class zcl_erpl_e2e_dest
  return $rc
}
# The subscription of the APE_DELTA suites stays in SAP between cycles. A run with a
# new database that found the one of an earlier run would get only what came since.
erase_subscription() {
  run_class ZCL_ERPL_E2E_SUBS <<ABAPSUBS
CLASS zcl_erpl_e2e_subs DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.
CLASS zcl_erpl_e2e_subs IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    DATA(lv_no) = zcl_erpl_rev_util=>use_destination( '$DEST' ).
    IF lv_no IS INITIAL.
      lv_no = zcl_erpl_rev_ape=>drop_subscription(
        iv_cds = 'ZERPL_APE_D' iv_sub = zcl_erpl_rev_delta=>ape_sub_name( 'ERPLREV99' ) ).
    ENDIF.
    out->write( lv_no ).
  ENDMETHOD.
ENDCLASS.
ABAPSUBS
  drop_class zcl_erpl_e2e_subs
}
MADE_DEST=""
MADE_SUB=""
cleanup() {
  trap - EXIT
  srv_kill; SRV=""
  if [ -n "$MADE_SUB" ]; then
    erase_subscription | grep -qE 'no live subscription|erase confirmed' \
      || echo "WARNING: the subscription ERPLREV99 of $DEST may be left in SAP (DHAPE_SUBSCR)" >&2
  fi
  drop_class zcl_erpl_e2e_run
  if [ -n "$MADE_DEST" ]; then
    destination drop | grep -q 'DEST GONE' \
      || echo "WARNING: the destination $DEST is left in SAP; delete it in SM59" >&2
  fi
}

# Static gates first: they need no SAP, no build and no credentials, so a
# violation should cost a second rather than a full e2e run.
echo "== compliance (static) =="
"$HERE/scripts/compliance-scan.sh" || fail "compliance scan"
# The transport must deliver exactly what the footprint says we deliver. Static,
# so it runs before anything is built or connected to.
"$HERE/scripts/check-transport-complete.sh" || fail "transport does not match the delivered footprint"

echo "== build =="
if [ -n "$IS_REMOTE" ]; then
  # Nothing here can build or test the other platform's binary; that is CI's job
  # and the reason this mode exists. Check the one thing that is checkable from
  # here: the binary is present, runs, and its RFC backend and DuckDB load.
  on_server "$REMOTE_BIN" --smoke || fail "--smoke on $TARGET_LABEL"
  echo "   remote binary smoke OK on $TARGET_LABEL (build + unit tests are CI's, not ours)"
else
  [ -f "$ERPL_PROTO_ROOT/Cargo.toml" ] \
    || fail "erpl-proto is missing at $ERPL_PROTO_ROOT (git submodule update --init erpl-proto)"
  cargo build --release -p erpl-proto-nwrfc \
        --manifest-path "$ERPL_PROTO_ROOT/Cargo.toml" >/dev/null 2>&1 \
    || fail "build erpl-proto's nwrfc shim"
  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DRFC_LINK="$RFC_LINK" -DERPL_PROTO_ROOT="$ERPL_PROTO_ROOT" \
        -DCMAKE_TOOLCHAIN_FILE="$VCPKG/scripts/buildsystems/vcpkg.cmake" \
        -DVCPKG_TARGET_TRIPLET="$TRIPLET" -DVCPKG_HOST_TRIPLET="$TRIPLET" \
        >/dev/null 2>&1 || fail "configure"
  cmake --build build >/dev/null 2>&1 || fail "build"
  ./build/erpl_rev_tests >/dev/null 2>&1 || fail "unit tests"
  echo "   build + unit tests OK (incl. delta merge/snapshot/state cases)"
fi

echo "== destination $DEST =="
trap cleanup EXIT
OUT="$(destination make)"
case "$OUT" in
  *"DEST THERE"*) echo "   it is there already, and stays" ;;
  *"DEST MADE"*) MADE_DEST=1; echo "   created for this run" ;;
  *) fail "no destination $DEST ($OUT)" ;;
esac

echo "== start server =="
if [ -n "$VBOX" ]; then
  vbox_ps "New-Item -ItemType Directory -Force -Path 'C:\tmp' | Out-Null; Remove-Item -Force -ErrorAction SilentlyContinue 'C:\tmp\erpl_rev_sap_export.parquet'" >/dev/null
else
  on_server rm -f /tmp/erpl_rev_sap_export.parquet
fi
# The taxi fixture is read by DuckDB, so it has to exist on the SERVER's disk,
# not this one. Ship it there every run rather than assume: it is 654 bytes, and
# a stale copy is a confusing failure three stages later.
if [ -n "$REMOTE" ]; then
  scp -q "$HERE/data/taxi.parquet" "$REMOTE:/tmp/erpl_taxi.parquet" \
    || fail "copy the taxi fixture to $REMOTE"
elif [ -n "$VBOX" ]; then
  VBoxManage guestcontrol "$VBOX" copyto --username "$VBOX_USER" --passwordfile "$VBOX_PWFILE" \
    "$HERE/data/taxi.parquet" 'C:\tmp\erpl_taxi.parquet' \
    || fail "copy the taxi fixture to $VBOX"
else
  cp "$HERE/data/taxi.parquet" /tmp/erpl_taxi.parquet || fail "stage the taxi fixture"
fi
# Isolate the DB: the server is now file-backed by default, so give e2e a fresh
# throwaway file (removed around the run) — never the persistent default.
E2E_DB="/tmp/erpl_e2e_$$.duckdb"
# A per-run port, so two e2e runs on one machine do not fight over it.
ERPL_REV_METRICS_PORT="${ERPL_REV_METRICS_PORT:-$(( 19000 + ($$ % 1000) ))}"
if [ -n "$VBOX" ]; then
  E2E_DB_WIN="C:\\tmp\\erpl_e2e_$$.duckdb"
  vbox_ps "Remove-Item -Force -ErrorAction SilentlyContinue $(ps_quote "$E2E_DB_WIN"),$(ps_quote "${E2E_DB_WIN}.wal"),'C:\tmp\erpl_e2e_srv.log'" >/dev/null
  # Launch detached via cmd.exe through WMI Win32_Process.Create so VBoxManage
  # guestcontrol does not wait on inherited stdout/stderr handles.
  # WorkingDirectory C:\ lets DuckDB resolve ABAP /tmp/*.parquet literals to C:\tmp\*.parquet.
  WIN_CMD="cmd.exe /c \"set ERPL_REV_DESTINATION=${DEST}&& set ERPL_REV_GWHOST=${GWHOST}&& set ERPL_REV_GWSERV=3300&& \"\"${REMOTE_BIN}\"\" --db \"\"${E2E_DB_WIN}\"\" > C:\\tmp\\erpl_e2e_srv.log 2>&1\""
  SRV=$(vbox_ps "\$r = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{ CommandLine = $(ps_quote "$WIN_CMD"); CurrentDirectory = 'C:\' }; if (\$r.ReturnValue -ne 0) { Write-Error \"WMI Create failed: \$(\$r.ReturnValue)\"; exit 1 }; \$r.ProcessId" | grep -oE '[0-9]+' | tail -1)
  [ -n "$SRV" ] || fail "start the server on $VBOX"
  sleep 8
  vbox_ps "if (Get-Process -Id $SRV -ErrorAction SilentlyContinue) { exit 0 } else { exit 1 }" \
    || { vbox_ps "Get-Content 'C:\tmp\erpl_e2e_srv.log' -ErrorAction SilentlyContinue"; SRV=""; fail "server died on $VBOX"; }
  echo "   server up on $VBOX (pid $SRV), registered at gateway $GWHOST:3300"
else
  on_server rm -f "$E2E_DB" "$E2E_DB".wal
  if [ -n "$REMOTE" ]; then
    # Detached, and its pid comes back so srv_kill can reach it. `ssh -n` keeps the
    # remote process off this script's stdin.
    SRV=$(ssh -n "$REMOTE" "ERPL_REV_DESTINATION=$DEST ERPL_REV_GWHOST=$GWHOST ERPL_REV_GWSERV=3300 \
          nohup $(printf '%q' "$REMOTE_BIN") --db $E2E_DB \
          > /tmp/erpl_e2e_srv.log 2>&1 & echo \$!") \
      || fail "start the server on $REMOTE"
    sleep 8
    ssh "$REMOTE" "kill -0 $SRV" 2>/dev/null \
      || { ssh "$REMOTE" "cat /tmp/erpl_e2e_srv.log"; SRV=""; fail "server died on $REMOTE"; }
    echo "   server up on $REMOTE (pid $SRV), registered at gateway $GWHOST:3300"
  else
    LD_LIBRARY_PATH="$RFC_LIB_DIR" "$LOCAL_BIN" --db "$E2E_DB" \
        --metrics-port "$ERPL_REV_METRICS_PORT" >/tmp/erpl_e2e_srv.log 2>&1 &
    SRV=$!
    sleep 6
    ps -p "$SRV" >/dev/null || { cat /tmp/erpl_e2e_srv.log; fail "server died"; }
  fi
fi


# --- suite runner ------------------------------------------------------------
# Every ABAP suite is one line in the table below: NAME|CLASS|file|marker|tag.
# Selection is by environment, not by flags, because this script deliberately
# refuses unknown flags:
#
#   ERPL_REV_E2E_ONLY='delta|cdc'   run only suites whose NAME or tag matches
#   ERPL_REV_E2E_SKIP='soak|perf'   skip suites whose NAME or tag matches
#
# The marker convention is `<NAME> RESULT pass=<n> fail=0`. The assertion is
# ALWAYS fail=0 plus an optional minimum pass count -- never an exact count.
# Eight suites used to assert exact totals, so every added assertion inside a
# suite meant hand-bumping a number here; those are the most rubber-stamped
# lines in the file and the first to be "fixed" by making them match.
ONLY="${ERPL_REV_E2E_ONLY:-}"
# The default skip keeps the long lanes out of an ordinary run. But asking for a
# suite BY NAME and being told "skipped" is a gate that silently runs nothing --
# so an explicit ONLY beats the DEFAULT skip. An explicit SKIP still wins, which
# is how a soak lane excludes one suite from the set it asked for.
if [ -n "$ONLY" ]; then SKIP="${ERPL_REV_E2E_SKIP:-}"
else SKIP="${ERPL_REV_E2E_SKIP:-@soak|@perf}"; fi

suite() {  # NAME CLASS file marker-prefix min-pass tag description
  local name="$1" cls="$2" file="$3" marker="$4" minpass="${5:-1}" tag="${6:-}" desc="${7:-}"
  if [ -n "$ONLY" ] && ! printf '%s %s' "$name" "$tag" | grep -qiE "$ONLY"; then return 0; fi
  if [ -n "$SKIP" ] &&   printf '%s %s' "$name" "$tag" | grep -qiE "$SKIP";  then
    echo "== $name (skipped) =="; return 0
  fi
  if [ "$name" = apedlta ]; then
    OUT="$(erase_subscription)"
    grep -qE 'no live subscription|erase confirmed' <<<"$OUT" || fail "an earlier subscription: $OUT"
    MADE_SUB=1
  fi
  echo "== $name =="
  [ -n "$desc" ] && echo "   $desc"
  run "$cls" "$file"
  echo "$OUT" | grep -qE "$marker RESULT pass=[0-9]+ fail=0" \
    || fail "$name ($OUT)"
  local got
  got=$(echo "$OUT" | grep -oE "$marker RESULT pass=[0-9]+" | grep -oE '[0-9]+$' | head -1)
  if [ -n "$got" ] && [ "$got" -lt "$minpass" ]; then
    fail "$name ran only $got assertions, expected at least $minpass"
  fi
  echo "   $name OK ($got assertions)"
  # A @perf suite exists to produce NUMBERS; swallowing its output on success
  # would leave the lane green and the measurement invisible.
  case " $tag " in *@perf*) echo "$OUT" | sed -n '/mode  /,/^ *$/p' | sed 's/^/   /' ;; esac
}

run() {  # cls file -> $OUT (cleaned). Uses ABSOLUTE --file path.
  local cls="$1" file="$HERE/$2"
  uvx erpl-adt "${ADT[@]}" object create --type CLAS/OC --name "$cls" \
      --package '$TMP' --description e2e >/dev/null 2>&1
  uvx erpl-adt "${ADT[@]}" source write "$cls" --file "$file" --activate >/dev/null 2>&1 \
      || fail "activate $cls"
  # Through a class that first chooses the server, as the reports do with p_rfcd.
  OUT=$(run_class ZCL_ERPL_E2E_RUN <<ABAPRUN | tr -cd 'a-zA-Z0-9 =_:.,;{}[]()"/ \n*-'
CLASS zcl_erpl_e2e_run DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.
CLASS zcl_erpl_e2e_run IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    DATA(lv_no) = zcl_erpl_rev_util=>use_destination( '$DEST' ).
    IF lv_no IS NOT INITIAL.
      out->write( |DUMP: { lv_no }| ).
      RETURN.
    ENDIF.
    DATA lo TYPE REF TO if_oo_adt_classrun.
    lo = NEW $cls( ).
    lo->main( out ).
  ENDMETHOD.
ENDCLASS.
ABAPRUN
)
}

echo "== Query E2E (taxi parquet) =="
run ZCL_ERPL_REV_QUERY abap/zcl_erpl_rev_query.abap
echo "$OUT" | grep -q 'ROW_COUNT=2' || fail "query row_count ($OUT)"
echo "$OUT" | grep -q '"payment_type":"CARD","c":4,"s":86.00' || fail "query CARD"
echo "$OUT" | grep -q '"payment_type":"CASH","c":2,"s":12.50' || fail "query CASH"
echo "   query OK"

echo "== Ingest E2E (SAP T000 -> parquet, UPSERT) =="
run ZCL_ERPL_REV_INGEST abap/zcl_erpl_rev_ingest.abap
echo "$OUT" | grep -q 'ERPL-REV-UPSERT' || fail "ingest upsert verify ($OUT)"
echo "$OUT" | grep -q 'affected=' || fail "ingest affected"
if [ -n "$VBOX" ]; then
  vbox_ps "if (Test-Path 'C:\tmp\erpl_rev_sap_export.parquet') { exit 0 } else { exit 1 }" || fail "parquet not written"
else
  on_server test -f /tmp/erpl_rev_sap_export.parquet || fail "parquet not written"
fi
echo "   ingest OK (parquet written, upsert verified)"

suite console ZCL_ERPL_REV_CONSOLETEST abap/zcl_erpl_rev_consoletest.abap CONSOLE 9 "" \
  "arbitrary SQL to arbitrary result column names, without a dump"


suite slt ZCL_ERPL_REV_SLTTEST abap/zcl_erpl_rev_slttest.abap SLT 46 "" \
  "projection, source filter, key retention, error safety"


suite diff ZCL_ERPL_REV_DIFFTEST abap/zcl_erpl_rev_difftest.abap DIFF 4 "" \
  "every replicated cell equals the SAP source; corruption is detected"


suite delta ZCL_ERPL_REV_DELTATEST abap/zcl_erpl_rev_deltatest.abap DELTA 54 "" \
  "watermark, snapshot delete, real change documents, orchestration"


# Trigger-CDC (opt-in physical-delete tier, ADR-0004): provisions REAL HANA triggers
# on the source via the server-generated DDL, physically deletes rows, and proves one
# CDC cycle reflects the deletes in the DuckDB target; idempotent re-run; teardown
# Parity: every incremental method against an independent full load of the same
# source, diffed cell by cell by anofox-tabular's diff_joindiff over a
# type-spanning corpus (negative decimals, NUMC leading zeros, empty vs null,
# unicode, DATS/TIMS boundaries). Every defect found in KEYS_IUD was type- or
# key-specific while the row counts matched, which is exactly what a count
# cannot see; a diff NAMES the offending key and column.
#
# Each method is held to what it CLAIMS, not to a blanket parity rule:
# KEYS_IUD, IMAGE_IUD and SNAPSHOT to exact parity after inserts, updates and
# physical deletes; WATERMARK to exact parity after inserts and updates, and to
# DIVERGING after a delete -- the reason the trigger tier exists, asserted
# rather than documented.
#
# Carries its own negative controls: a tampered cell and a tampered key must
# both be caught, or a diff that returns zero has proved nothing.
# Needs network, for INSTALL ... FROM community.
suite parity ZCL_ERPL_REV_PARITYTEST abap/zcl_erpl_rev_paritytest.abap PARITY 10 "" \
  "every method against a full load, cell by cell -- and the watermark's blindness"

# leaves no orphan objects. Needs ZCL_ERPL_REV_CDC[TEST] + the CDC FMs (mkfm).
suite cdc ZCL_ERPL_REV_CDCTEST abap/zcl_erpl_rev_cdctest.abap CDC 53 "" \
  "real HANA triggers capture physical deletes; a RAW column survives the log as bytes"

# APE (DoD AC-1..AC-5): FR-2 fail-fast gates, release gate, FULL scan (m1-m3);
# the DELTA/volume/negative milestones run under the APEDLTA/B/C/V/N split
# drivers (same milestones as ZCL_ERPL_REV_APETEST run_dlta/dltb/dltc/dltv/ac4).
suite ape ZCL_ERPL_REV_APETEST abap/zcl_erpl_rev_apetest.abap APE 14 "" \
  "APE gates + FULL: fail-fast refusals, release gate, knob round-trip, scan"


# The DELTA cycle, the spill, the stale graph, the drop and 100k rows. Minutes each,
# because the engine prepares a subscription in background jobs of its own.
suite apedlta ZCL_ERPL_REV_APEDLTA abap/zcl_erpl_rev_apedlta.abap APEDLTA 12 "@soak" \
  "APE_DELTA: a first cycle, then changes, then nothing new"
suite apedltb ZCL_ERPL_REV_APEDLTB abap/zcl_erpl_rev_apedltb.abap APEDLTB 16 "@soak" \
  "APE_DELTA: changes between two cycles arrive, also after a lost one"
suite apedltc ZCL_ERPL_REV_APEDLTC abap/zcl_erpl_rev_apedltc.abap APEDLTC 28 "@soak" \
  "APE_DELTA: replay of the spill, a stale graph, drop erases the subscription"
suite apedltn ZCL_ERPL_REV_APEDLTN abap/zcl_erpl_rev_apedltn.abap APEDLTN 22 "@soak" \
  "APE: refusals, and a target with some columns only"
suite apedltv ZCL_ERPL_REV_APEDLTV abap/zcl_erpl_rev_apedltv.abap APEDLTV 13 "@soak" \
  "APE_FULL: 100,000 rows"

suite repl ZCL_ERPL_REV_REPLTEST abap/zcl_erpl_rev_repltest.abap REPL 10 "" \
  "typed full load, and T006 with its column PRIMARY"


suite partition ZCL_ERPL_REV_PARTEST abap/zcl_erpl_rev_partest.abap PARTITION 10 "" \
  "disjoint workers into one heap, PK built once"


suite replrun ZCL_ERPL_REV_REPLRUN abap/zcl_erpl_rev_replrun.abap REPLRUN 6 "" \
  "the end-user report's parallel branch, with real background jobs"


suite publish ZCL_ERPL_REV_PUBTEST abap/zcl_erpl_rev_pubtest.abap PUBTEST 6 "" \
  "parquet file and dataset, attached catalog full and append"


suite watermark ZCL_ERPL_REV_WMTEST abap/zcl_erpl_rev_wmtest.abap WM 15 "" \
  "the corrections: a late commit below the observed max is delivered, DATE never reads today, a DATS+TIMS pair survives midnight, load types I and F"

# The soak reads its duration from the database, so the same suite runs for two
# minutes here and for twenty-four hours before a release:
#
#   erpl-rev sql "DELETE FROM _erpl_rev_soak; INSERT INTO _erpl_rev_soak VALUES (86400)"
#   ERPL_REV_E2E_ONLY=soak ./scripts/e2e.sh
#
# A soak that can only run for its full length never gets run, and one that can
# only run short is not a soak.
#
# The daemon runs every target that is due, and earlier suites leave some. One
# cycle of an APE target takes a minute, which would count as a stall.
cli sql "UPDATE _erpl_rev_delta_state SET cadence='manual'" >/dev/null 2>&1 \
  || fail "could not take the earlier suites' targets off the daemon"
suite soak ZCL_ERPL_REV_SOAKTEST abap/zcl_erpl_rev_soaktest.abap SOAK 6 "@soak" \
  "the daemon under continuous change: no stall, no parking, nothing lost"

suite daemon ZCL_ERPL_REV_DAEMONTEST abap/zcl_erpl_rev_daemontest.abap DAEMON 28 "@soak" \
  "the daemon as a real background job: it ticks, it replicates with nobody calling run(), a second one refuses to start, and the stop flag ends it"

suite stress ZCL_ERPL_REV_STREAMSTRESS abap/zcl_erpl_rev_streamstress.abap STRESS 25 "@soak" \
  "a real change workload, then the two anti-joins: nothing lost, nothing invented, nothing stale"

# The @perf lane. Tagged, so it is excluded from the default gate: these arms
# move real volume through a ~400-column table and the numbers only mean
# something on a quiet box. Run it deliberately:
#   ERPL_REV_E2E_ONLY='perf' ./scripts/e2e.sh
suite perf ZCL_ERPL_REV_PERFTEST abap/zcl_erpl_rev_perftest.abap PERF 7 "@perf" \
  "P-KEYS: KEYS_IUD vs IMAGE_IUD on a wide table -- timings reported, correctness asserted"

suite cds ZCL_ERPL_REV_CDSTEST abap/zcl_erpl_rev_cdstest.abap CDS 18 "" \
  "CDS view entity as a source: keys, parity, parameters, a view with a join"


suite bw ZCL_ERPL_REV_BWTEST abap/zcl_erpl_rev_bwtest.abap BW 5 "" \
  "replicate_native over ADBC: a HANA view stands in for a calc view"

# ---------------------------------------------------------------------------
echo "== CLI E2E (operate the server from the shell) =="
# The commands that replace the SAP GUI reports. The server started above is
# still running with quack on the default loopback listener, so the CLI should
# find it through the runtime state file with no flags at all.
adt() { uvx erpl-adt "${ADT[@]}" "$@"; }
# Run the CLI with every SAP credential removed, wherever the server is. Step 7
# turns on this, and unsetting them in THIS shell says nothing about the remote
# one -- the whole point is a caller who cannot log into SAP at all.
cli_nocreds() {
  if [ -n "$REMOTE" ]; then
    # Append rather than replace, so this strips exactly what `env -u` strips
    # below: the credentials, not SAP_HOST/PORT/CLIENT. Removing those too would
    # make the command fail for want of an address and look like it passed.
    REMOTE_ENV="${REMOTE_ENV}unset SAP_USER SAP_PASSWORD ERPL_REV_SAP_PASSWORD; " cli "$@"
  elif [ -n "$VBOX" ]; then
    local saved_env="$VBOX_ENV"
    VBOX_ENV="${VBOX_ENV}Remove-Item Env:SAP_USER,Env:SAP_PASSWORD,Env:ERPL_REV_SAP_PASSWORD -ErrorAction SilentlyContinue; "
    cli "$@"
    local rc=$?
    VBOX_ENV="$saved_env"
    return $rc
  else
    env -u SAP_USER -u SAP_PASSWORD -u ERPL_REV_SAP_PASSWORD "$LOCAL_BIN" "$@"
  fi
}

# The state file lives next to the server, so it is checked next to the server.
if [ -n "$VBOX" ]; then
  vbox_ps "\$p = Join-Path \$env:LOCALAPPDATA 'erpl-rev\$STATE_FILE'; if (-not (Test-Path \$p)) { Write-Error \"no server state file at \$p\"; exit 1 }; \$acl = Get-Acl \$p; \$bad = \$acl.Access | Where-Object { \$_.AccessControlType -eq 'Allow' -and \$_.IdentityReference.Value -match '(^|\\\\)(Everyone|Users|Authenticated Users)$' }; if (\$bad) { Write-Error \"state file ACL too broad: \$(\$bad.IdentityReference.Value -join ', ')\"; exit 1 }; exit 0" \
    || fail "server runtime state file"
else
  on_server sh -c 'S="${XDG_RUNTIME_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}}/erpl-rev/'"$STATE_FILE"'"
    [ -f "$S" ] || { echo "no server state file at $S" >&2; exit 1; }
    M=$(stat -c %a "$S" 2>/dev/null || stat -f %Lp "$S")
    [ "$M" = 600 ] || { echo "state file is $M, not 0600 -- it holds the quack token" >&2; exit 1; }' \
    || fail "server runtime state file"
fi

# 1. Zero-config: no flags, finds the running server.
OUT="$(cli sql "SELECT 42 AS answer" 2>&1)" || fail "sql failed: $OUT"
grep -q "using the running server" <<<"$OUT" || fail "sql did not use quack: $OUT"
grep -q "42" <<<"$OUT" || fail "sql returned no answer: $OUT"

# 2. Formats.
[ "$(cli sql "SELECT 1 AS n" --format csv 2>/dev/null)" = "n
1" ] || fail "csv output wrong"
cli sql "SELECT 1 AS n" --format json 2>/dev/null | grep -q '"rows":\[{"n":1}\]' \
  || fail "json output wrong"

# 3. --print-abap contacts nothing and produces activatable ABAP. This is the
#    only compile check the generated skeletons ever get.
GEN="/tmp/erpl_cli_gen_$$.abap"
cli replicate --table T000 --target t000_cli --print-abap > "$GEN" 2>/dev/null \
  || fail "--print-abap failed"
grep -q "SUBMIT z_erpl_rev_replicate" "$GEN" || fail "generated ABAP has no SUBMIT"
# Deploy it under a stable name purely to prove it compiles.
adt object create --type CLAS/OC --name ZCL_ERPL_CLI_SYNTAX --package '$TMP' \
     --description 'erpl-rev CLI syntax probe' >/dev/null 2>&1 || true
sed -e 's/ZCL_ERPL_REV_CLI_R[0-9a-f]*/ZCL_ERPL_CLI_SYNTAX/g' "$GEN" > "$GEN.named"
adt source write ZCL_ERPL_CLI_SYNTAX --file "$GEN.named" --activate 2>&1 \
  | grep -qE "Activated|Nothing to activate" \
  || fail "the generated replicate ABAP does not compile"
adt object delete /sap/bc/adt/oo/classes/zcl_erpl_cli_syntax >/dev/null 2>&1 || true
rm -f "$GEN" "$GEN.named"
echo "   generated ABAP compiles"

# 4. Injection: each payload must become a literal, never a statement.
for BAD in "MANDT = '000' OR '1'='1'" "x' ). DELETE FROM t000. \"" 'a` ). zcl_evil=>go( ). `'; do
  P="$(cli replicate --table T000 --where "$BAD" --print-abap 2>&1)" \
    || fail "print-abap refused a legitimate payload: $BAD"
  grep -q "DELETE FROM" <<<"$(grep -v p_where <<<"$P")" \
    && fail "payload escaped its literal: $BAD"
done
# A newline cannot be escaped into an ABAP literal, so it must be refused.
cli replicate --table T000 --where "$(printf 'a\nENDMETHOD.')" --print-abap >/dev/null 2>&1
[ $? -eq 2 ] || fail "a newline in --where was not refused with exit 2"
echo "   injection payloads render as literals; a newline is refused"

# 5. A real load, submitted as a background job and verified from run stats.
cli replicate --table T000 --target t000_cli --yes --wait 180 --quiet >/dev/null 2>&1 \
  || fail "replicate did not report success"
CNT="$(cli sql "SELECT count(*) AS n FROM t000_cli" --format csv --quiet 2>/dev/null | tail -1)"
[ "${CNT:-0}" -gt 0 ] || fail "replicate produced no rows"
echo "   replicate -> $CNT rows via a background job"

# 6. sync: register through ABAP, list from DuckDB.
cli sync create t000_cli --method SNAPSHOT --source T000 --keys MANDT \
     --cadence nightly --yes >/dev/null 2>&1 || fail "sync create failed"
cli sync ls --quiet 2>/dev/null | grep -q t000_cli || fail "sync ls does not show the job"
# The granularity gate lives in ABAP; the CLI must not be able to bypass it.
if cli sync create t000_bad --method WATERMARK --source T000 --keys MANDT \
        --chg-col X --wm-kind DATE --cadence micro:30 --yes >/dev/null 2>&1; then
  fail "the ABAP granularity gate was bypassed"
fi
cli sync run t000_cli --yes >/dev/null 2>&1 || fail "sync run failed"
echo "   sync create/ls/run, and the granularity gate still applies"

# Every register field must survive the QUEUE, which is the default CLI path.
# It carried ten of fifteen: --log, --time-col, --safety-units,
# --load-type-default and --allow-empty-reload existed on the command line, in
# the server and in the schema, and did nothing at all -- no error either end.
cli sync create t000_flags --method WATERMARK --source T000 --keys MANDT     --chg-col MANDT --wm-kind NUMTS --cadence manual     --log --allow-empty-reload --load-type-default L --safety-units 7 --yes     >/dev/null 2>&1 || fail "sync create with flags failed"
# One expression, so a single grep cannot pass on one column while another was
# dropped -- which is exactly what "grep -q true" over four columns would do.
FLAGS="$(cli sql "SELECT CASE WHEN log_enabled AND allow_empty_reload AND load_type_default='L' AND safety_units=7 THEN 'ALL_FIELDS_ARRIVED' ELSE 'DROPPED' END AS v FROM _erpl_rev_delta_state WHERE target='t000_flags'" 2>&1)"
grep -q "ALL_FIELDS_ARRIVED" <<<"$FLAGS" || fail "the queue dropped register fields: $FLAGS"

# ...and a re-registration that does not mention them must LEAVE THEM ALONE.
# Registering wrote all three unconditionally, so changing a cadence silently
# turned off a target's change log and cancelled its pending seed.
cli sync create t000_flags --method WATERMARK --source T000 --keys MANDT     --chg-col MANDT --wm-kind NUMTS --cadence hourly --yes >/dev/null 2>&1   || fail "re-registration failed"
KEPT="$(cli sql "SELECT CASE WHEN log_enabled AND allow_empty_reload AND load_type_default='L' AND cadence='hourly' THEN 'ALL_KEPT' ELSE 'CLOBBERED' END AS v FROM _erpl_rev_delta_state WHERE target='t000_flags'" 2>&1)"
grep -q "ALL_KEPT" <<<"$KEPT" || fail "re-registration clobbered unmentioned fields: $KEPT"
echo "   every register field survives the queue, and a re-registration keeps them"

# 7. The driver: parameters as data, no generated ABAP, no authorisation.
#    Deploy it first -- setup ships it, but this suite deploys via deploy-abap.sh.
adt object create --type CLAS/OC --name ZCL_ERPL_REV_CLIDRV --package '$TMP' \
    --description 'erpl-rev CLI command driver' >/dev/null 2>&1 || true
adt source write ZCL_ERPL_REV_CLIDRV --file "$HERE/abap/zcl_erpl_rev_clidrv.abap" --activate \
  2>&1 | grep -qE "Activated|Nothing to activate" || fail "clidrv did not activate"

# --queue-only must not touch SAP: run it with the credentials stripped.
QOUT="$(cli_nocreds replicate --table T000 --target t000_q --queue-only --yes 2>&1)"
grep -q "Queued as command" <<<"$QOUT" || fail "--queue-only did not queue: $QOUT"
CID="$(sed -n 's/.*Queued as command \([0-9]*\).*/\1/p' <<<"$QOUT" | head -1)"
[ -n "$CID" ] || fail "no command id in: $QOUT"

# The heartbeat drains it -- the path that needs no SAP rights from the CLI.
sed "s/%DEST%/$DEST/" > /tmp/erpl_e2e_tick_$$.abap <<'ABAPTICK'
CLASS zcl_erpl_e2e_tick DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.
CLASS zcl_erpl_e2e_tick IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    " The report writes a list. A classrun has nowhere to put one, so it has to
    " be captured to memory or the SUBMIT dumps.
    SUBMIT z_erpl_rev_delta WITH p_once = abap_true WITH p_rfcd = '%DEST%'
      EXPORTING LIST TO MEMORY AND RETURN.
    DATA lt TYPE STANDARD TABLE OF abaplist.
    CALL FUNCTION 'LIST_FROM_MEMORY' TABLES listobject = lt EXCEPTIONS OTHERS = 1.
    CALL FUNCTION 'LIST_FREE_MEMORY' EXCEPTIONS OTHERS = 0.
    out->write( 'tick' ).
  ENDMETHOD.
ENDCLASS.
ABAPTICK
adt object create --type CLAS/OC --name ZCL_ERPL_E2E_TICK --package '$TMP' \
    --description 'e2e heartbeat tick' >/dev/null 2>&1 || true
adt source write ZCL_ERPL_E2E_TICK --file "/tmp/erpl_e2e_tick_$$.abap" --activate >/dev/null 2>&1
adt object run ZCL_ERPL_E2E_TICK >/dev/null 2>&1 || fail "heartbeat tick failed"
rm -f "/tmp/erpl_e2e_tick_$$.abap"

ST="$(cli sql "SELECT status FROM _erpl_rev_cli_cmd WHERE cmd_id = $CID" \
      --format csv --quiet 2>/dev/null | tail -1)"
[ "$ST" = "DONE" ] || fail "queued command $CID is '$ST', not DONE"
QROWS="$(cli sql "SELECT count(*) AS n FROM t000_q" --format csv --quiet 2>/dev/null | tail -1)"
[ "${QROWS:-0}" -gt 0 ] || fail "the queued replicate loaded no rows"
adt object delete /sap/bc/adt/oo/classes/zcl_erpl_e2e_tick >/dev/null 2>&1 || true
echo "   driver: queued with no SAP credentials, heartbeat ran it, $QROWS rows"

# 7b. A user who may not start the driver, then one with the documented rights. The
#     CLI reads the server's state file, so this runs where the server is local.
if [ -z "$IS_REMOTE" ]; then
  # deploy the probe of this tree first: doctor reads its `driver` line
  adt source write ZCL_ERPL_REV_DIAG --file "$HERE/abap/zcl_erpl_rev_diag.abap" --activate \
    2>&1 | grep -qE "Activated|Nothing to activate" || fail "diag did not activate"
  "$HERE/scripts/e2e-driver-rights.sh" "$LOCAL_BIN" || fail "driver rights"
fi

# 8. Nothing may be left behind in the customer's system.
# The trailing underscore matters: ZCL_ERPL_REV_CLIDRV is the permanent driver,
# ZCL_ERPL_REV_CLI_<kind><nonce> are the throwaways that must never survive.
LEFT="$(adt search 'ZCL_ERPL_REV_CLI_*' 2>/dev/null | grep -c 'ZCL_ERPL_REV_CLI_' || true)"
[ "$LEFT" -eq 0 ] || fail "$LEFT temporary CLI class(es) leaked into SAP"
echo "   no temporary classes left behind"

# 8. The operator verbs.
#
# The engine behind these was unit-tested from the day it was written and could
# not be invoked: no CLI verb reached publish::Advance, publish::Retain or the
# daemon's control row, so subscriptions, retention and "is the daemon alive"
# were reachable only by hand-written SQL. The flag tables existed and were
# consulted by nothing. This is the lane that makes each verb a reachable path
# rather than a tested function.
echo "== operator verbs =="

# daemon status: reads the singleton row through the driver.
DST="$(cli daemon status --yes 2>&1)"
grep -qE '"status"|instance_id|STOPPED|RUNNING' <<<"$DST"   || fail "daemon status returned nothing usable: $DST"

# daemon stop is what an operator presses; it must reach the flag the daemon
# reads at the top of every tick.
DSP="$(cli daemon stop --yes 2>&1)" || fail "daemon stop failed: $DSP"
STOPPED="$(cli sql "SELECT CASE WHEN stop THEN 'FLAG_SET' ELSE 'NOT_SET' END AS v                     FROM _erpl_rev_daemon WHERE id=1" 2>&1)"
grep -q FLAG_SET <<<"$STOPPED" || fail "daemon stop did not set the flag: $STOPPED"
cli sql "UPDATE _erpl_rev_daemon SET stop=false WHERE id=1" >/dev/null 2>&1

# A subscription over a target that has a change log, end to end: create,
# advance, and the sink actually receives the rows.
cli sql "DROP TABLE IF EXISTS ops_sink" >/dev/null 2>&1
cli sql "CREATE TABLE ops_sink AS SELECT * FROM t000_cli LIMIT 0" >/dev/null 2>&1
SC="$(cli sub create ops_s1 --target t000_cli --sink "TABLE:ops_sink:APPEND" --yes 2>&1)" || fail "sub create failed: $SC"
SUBS="$(cli sub ls --yes 2>&1)"
grep -q ops_s1 <<<"$SUBS" || fail "sub ls does not list the subscription: $SUBS"
SA="$(cli sub advance ops_s1 --yes 2>&1)" || fail "sub advance failed: $SA"
OFF="$(cli sql "SELECT CASE WHEN \"offset\" >= 0 THEN 'ADVANCED' ELSE 'NO' END AS v                 FROM _erpl_rev_subscription WHERE name='ops_s1'" 2>&1)"
grep -q ADVANCED <<<"$OFF" || fail "the subscription offset was not advanced: $OFF"

# retain prunes the change log; with no window everything behind the slowest
# subscriber goes.
RT="$(cli retain --target t000_cli --window-days 0 --yes 2>&1)" || fail "retain failed: $RT"
echo "   daemon status/stop, sub create/ls/advance, retain -- all through the queue"

# set-wm: an operator moving a target's position back so a window re-delivers.
# It writes engine state deliberately, so it audits a run of its own -- a
# watermark that moved with no record of who moved it is the hardest kind of
# replication question to answer later.
WM0="$(cli sql "SELECT wm_value AS v FROM _erpl_rev_delta_state WHERE target='t000_cli'" 2>&1)"
SW="$(cli sync set-wm t000_cli --wm-value 20200101000000 --yes 2>&1)"   || fail "sync set-wm failed: $SW"
WM1="$(cli sql "SELECT CASE WHEN wm_value='20200101000000' THEN 'MOVED' ELSE 'NOT_MOVED' END AS v                 FROM _erpl_rev_delta_state WHERE target='t000_cli'" 2>&1)"
grep -q MOVED <<<"$WM1" || fail "set-wm did not move the watermark: $WM1 (was $WM0)"
AUD="$(cli sql "SELECT CASE WHEN count(*) > 0 THEN 'AUDITED' ELSE 'NO_RECORD' END AS v                 FROM _erpl_rev_run_stats WHERE target='t000_cli' AND run_type='SET_WM'" 2>&1)"
grep -q AUDITED <<<"$AUD" || fail "set-wm left no audit row: $AUD"

# preview: the first rows of a target, through the SAME path a subscriber reads,
# so what an operator is shown cannot diverge from what is published.
PV="$(cli sync preview t000_cli --rows 1 --yes 2>&1)" || fail "sync preview failed: $PV"
grep -qE '[{]|MANDT|mandt' <<<"$PV" || fail "sync preview returned no rows: $PV"
echo "   sync set-wm (audited) and sync preview"

# mass: the server cuts the portions and PERSISTS them before any worker starts,
# which is what makes a mass load restartable rather than merely parallel.
cli sql "DROP TABLE IF EXISTS t000_mass" >/dev/null 2>&1
MR="$(cli mass run --target t000_mass --source T000 --split records --part-col MANDT --limit-rows 1 --yes 2>&1)" || fail "mass run failed: $MR"
grep -qE "portion" <<<"$MR" || fail "mass run reported no portions: $MR"
MP="$(cli sql "SELECT CASE WHEN count(*) > 1 THEN 'PERSISTED' ELSE 'NONE' END AS v FROM _erpl_rev_portion WHERE target='t000_mass'" 2>&1)"
grep -q PERSISTED <<<"$MP" || fail "the portion list was not persisted: $MP"
MRW="$(cli sql "SELECT CASE WHEN count(*) > 0 THEN 'LOADED' ELSE 'EMPTY' END AS v FROM t000_mass" 2>&1)"
grep -q LOADED <<<"$MRW" || fail "mass run moved no rows: $MRW"
echo "   mass run: portions cut by the server, persisted, and loaded"

# validate: compare what was replicated against the SAP source, cell by cell.
# A replica that is the right SIZE and the wrong CONTENT passes every count
# check there is, which is why this compares canonical text per column.
VD="$(cli sync validate t000_cli --yes 2>&1)" || fail "sync validate failed: $VD"
# The VERDICT, not a word that appears either way. "compared" and "mismatched"
# are both always in the JSON, so the old greps matched whatever happened --
# nothing guarded this feature at all.
grep -q '"verdict":"PASSED"' <<<"$VD" || fail "validate did not pass a clean target: $VD"
VA="$(cli sql "SELECT CASE WHEN count(*) > 0 THEN 'AUDITED' ELSE 'NO_RECORD' END AS v FROM _erpl_rev_run_stats WHERE target='t000_cli' AND run_type='VALIDATE'" 2>&1)"
grep -q AUDITED <<<"$VA" || fail "validate left no audit row: $VA"

# ...and it must actually catch corruption, or it is a green light with no bulb.
cli sql "UPDATE t000_cli SET mtext = 'corrupted-by-e2e' WHERE rowid = 0" >/dev/null 2>&1
VC="$(cli sync validate t000_cli --yes 2>&1 || true)"
grep -q '"verdict":"FAILED"' <<<"$VC" || fail "validate did not detect a changed cell: $VC"
echo "   sync validate: a clean target passes, a corrupted cell is caught"

# unpark: a parked target needs a way back that is not raw SQL. Parking is what
# stops a broken target hammering SAP; without an unpark it is a one-way door.
cli sql "UPDATE _erpl_rev_delta_state SET parked_until = now() + INTERVAL '1 hour', fail_count = 9, park_reason = 'e2e' WHERE target='t000_cli'" >/dev/null 2>&1
UP="$(cli sync unpark t000_cli --yes 2>&1)" || fail "sync unpark failed: $UP"
UPV="$(cli sql "SELECT CASE WHEN parked_until IS NULL AND coalesce(fail_count,0)=0 THEN 'RELEASED' ELSE 'STILL_PARKED' END AS v FROM _erpl_rev_delta_state WHERE target='t000_cli'" 2>&1)"
grep -q RELEASED <<<"$UPV" || fail "unpark did not release the target: $UPV"
echo "   sync unpark releases a parked target and clears its backoff"

# The Prometheus endpoint, scraped for real. A metrics surface that is only
# unit-tested is a page nobody has ever fetched.
# Local only. In remote mode the server runs on another host and the port is
# loopback-bound there, so curling it from here fails unconditionally -- a lane
# that cannot pass is not a test, it is a broken build.
if [ -z "$IS_REMOTE" ] && command -v curl >/dev/null 2>&1; then
  MET="$(curl -s --max-time 5 "http://127.0.0.1:${ERPL_REV_METRICS_PORT}/metrics" 2>&1 || true)"
  grep -q "# TYPE erpl_rev_target_lag_seconds gauge" <<<"$MET"     || fail "the metrics endpoint served no target gauge: $(head -c 300 <<<"$MET")"
  grep -q "erpl_rev_daemon_up" <<<"$MET" || fail "no daemon gauge in the exposition"
  # A target registered earlier in this run must appear, or the exposition is
  # a static page rather than a view of the system.
  grep -q 'erpl_rev_target_healthy{target="t000_cli"}' <<<"$MET"     || fail "the scrape does not reflect the registered targets"
  echo "   prometheus endpoint scraped: per-target gauges and the daemon heartbeat"
else
  echo "   prometheus endpoint skipped (no curl)"
fi

# The monitor, rendered for real. --once draws one frame through the same
# element tree the live display uses, so what a script sees is what an operator
# sees -- a second formatter would drift from the first.
# Same reason: `top` reads the server's database over its loopback listener.
if [ -n "$IS_REMOTE" ]; then
  echo "   top --once skipped (remote server)"
else
TOP="$(cli top --once 2>&1 || true)"
grep -q "TARGET" <<<"$TOP" || fail "top --once drew no table: $(head -c 300 <<<"$TOP")"
grep -q "t000_cli" <<<"$TOP" || fail "top --once does not show the registered targets: $TOP"
grep -qE "daemon (RUNNING|STOPPED)" <<<"$TOP" || fail "top --once shows no daemon state: $TOP"
echo "   top --once renders the targets and the daemon state"

# ...and the throughput graph, which is otherwise reachable only by a keypress.
#
# --refreshes runs the cycles INSIDE one process: a rate needs two samples, so
# a loop of separate --once runs could never draw a band and would pass over a
# binary that stalls after a handful of samples. That is the failure this is
# here to notice.
TOPG="$(cli top --once --graph --refreshes 3 2>&1 || true)"
grep -q "throughput" <<<"$TOPG" || fail "top --graph drew no throughput box: $(head -c 300 <<<"$TOPG")"
grep -q "TARGET" <<<"$TOPG"     || fail "top --graph lost the target table: $(head -c 300 <<<"$TOPG")"
# The operation split, on both surfaces. Asserted in ASCII rather than by the
# glyphs themselves so the check does not depend on the CI runner's locale --
# the glyphs are covered by the unit tier, which owns what a triangle means.
grep -q "LAST CYCLE" <<<"$TOPG" || fail "top lost the per-operation column: $(head -c 300 <<<"$TOPG")"
# The full word, on its own line. "ins" matched half a dozen other things and
# would have gone green on a key squeezed down to a fragment, which is exactly
# what FTXUI did to it when the legend shared the row.
grep -q "insert"     <<<"$TOPG" || fail "top --graph drew no operation key: $(head -c 400 <<<"$TOPG")"
echo "   top --graph samples over several refreshes without stalling, split by operation"
fi

# cdc status on a target that is not a trigger target must say so, not crash.
CS="$(cli cdc status --target t000_cli --yes 2>&1 || true)"
grep -qiE "not a registered trigger target|no registration" <<<"$CS"   || fail "cdc status on a non-CDC target gave no usable message: $CS"
echo "   cdc status on a non-CDC target reports it cleanly"

# `cdc provision` is the verb that used to not exist, so the trigger tier -- the
# only one that catches physical deletes -- could be reached only by writing
# ABAP. The full round trip is covered by the CDC suite; what is asserted here
# are the two ways a person gets this wrong, both of which must name the fix
# rather than the fault.
CPM="$(cli cdc provision --target t000_cli --mode NONSENSE --yes 2>&1 || true)"
grep -q "DELETE_ONLY" <<<"$CPM"  || fail "cdc provision took a bad mode, or did not list the valid ones: $CPM"
grep -q "KEYS_IUD"    <<<"$CPM"  || fail "cdc provision's mode error does not name KEYS_IUD: $CPM"
echo "   cdc provision refuses an unknown mode and names the three"

CPU="$(cli cdc provision --target never_registered_xyz --yes 2>&1 || true)"
grep -q "sync create" <<<"$CPU"  || fail "cdc provision on an unregistered target did not name the fix: $CPU"
echo "   cdc provision on an unregistered target points at sync create"

echo "== no replication engine =="
# ECC has no DHAPE. There the delta class must activate and work without it.
[ -n "$ONLY" ] || "$HERE/scripts/e2e-no-engine.sh" "$DEST" || fail "a system without the replication engine"

srv_kill; sleep 1
if [ -n "$VBOX" ]; then
  vbox_ps "Remove-Item -Force -ErrorAction SilentlyContinue $(ps_quote "$E2E_DB_WIN"),$(ps_quote "${E2E_DB_WIN}.wal"),'C:\tmp\erpl_taxi.parquet','C:\tmp\erpl_rev_sap_export.parquet','C:\tmp\erpl_e2e_srv.log'" >/dev/null
else
  on_server rm -f "$E2E_DB" "$E2E_DB".wal /tmp/erpl_taxi.parquet
fi
# ldd is this box's; a remote binary is a different platform's and was linked by
# CI, which has its own check.
if [ -z "$IS_REMOTE" ]; then
  echo "== SDK-absence check =="
  if ldd ./build/erpl_rev_server | grep -Ei 'libsapucum|libicu'; then
    fail "libsapucum or ICU is still linked"
  fi
  echo "   no libsapucum, no ICU"
  if [ "$RFC_LINK" = static ]; then
    # The shim is inside the binary, so there must be no RFC shared object at
    # all -- not even erpl-proto's own.
    if ldd ./build/erpl_rev_server | grep -i sapnwrfc; then
      fail "RFC_LINK=static but an RFC shared object is still loaded"
    fi
    echo "   RFC backend linked statically; no RFC shared object at all"
  fi
fi

# --- E-UPGRADE ---------------------------------------------------------------
#
# The only test of what happens to a database that ALREADY EXISTS. Everything
# else in this file starts from an empty file, which is the one case no customer
# is in. A migration that works forwards from nothing and breaks an existing
# file is the most expensive possible bug: discovered on upgrade, in production,
# by someone who did nothing wrong.
#
# The fixture is a real v1 file written by the binary from before the schema was
# versioned -- not a hand-made one, which would only prove the migration agrees
# with my idea of v1.
if [ -z "$IS_REMOTE" ]; then
  echo "== upgrade =="
  UPG_DB="/tmp/erpl_upgrade_$$.duckdb"
  rm -f "$UPG_DB" "$UPG_DB".wal
  gunzip -c "$HERE/test/fixtures/control_schema_v1.duckdb.gz" > "$UPG_DB" \
    || fail "could not unpack the v1 fixture"

  # Opening it must migrate it in place. The schema moves to current AND the
  # pre-existing rows survive -- a migration that "succeeds" by recreating the
  # tables empty passes every version check and loses the registrations.
  # Databases of that age belong to ERPL_REV; this one meets no SAP system.
  upgsql() { "$LOCAL_BIN" sql --db "$UPG_DB" --destination ERPL_REV "$1" 2>&1; }
  UPGV="$(upgsql "SELECT CASE WHEN (SELECT max(version) FROM _erpl_rev_schema_version) >= 8 AND (SELECT count(*) FROM _erpl_rev_delta_state) > 0 THEN 'MIGRATED_WITH_DATA' WHEN (SELECT max(version) FROM _erpl_rev_schema_version) >= 8 THEN 'MIGRATED_BUT_EMPTY' ELSE 'NOT_MIGRATED' END AS v")"
  grep -q MIGRATED_WITH_DATA <<<"$UPGV" || fail "v1 upgrade: $UPGV"

  # The columns later versions added must be readable, or the first cycle after
  # an upgrade fails on a missing column rather than at boot.
  UPGC="$(upgsql "SELECT count(*) AS c FROM _erpl_rev_delta_state WHERE one_shot_spent IS NOT NULL OR one_shot_spent IS NULL")"
  grep -qE "[0-9]" <<<"$UPGC" || fail "v8 columns unreadable after upgrade: $UPGC"

  # And the operational views resolve against a migrated file, since that is
  # what every monitoring surface reads.
  UPGT="$(upgsql "SELECT count(*) AS c FROM erpl_rev_targets")"
  grep -qE "[0-9]" <<<"$UPGT" || fail "the views do not resolve after upgrade: $UPGT"

  rm -f "$UPG_DB" "$UPG_DB".wal
  echo "   a v1 database migrates in place, keeps its rows, and serves the views"
fi

suite footprint ZCL_ERPL_REV_FOOTPRINT abap/zcl_erpl_rev_footprint.abap FOOTPRINT 14 "" \
  "the delivered package contains exactly the documented objects, and nothing else"

echo "== E2E PASSED =="
