#!/usr/bin/env bash
# The delta class on a system without SAP's replication engine, such as ECC (issue #140).
#
# There is no such system here, so the engine is taken out of the source instead:
# a copy of ZCL_ERPL_REV_DELTA and of ZCL_ERPL_REV_APE in which every name of the
# engine is one that SAP does not have. The copy of the delta class must activate
# and run its other methods; the copy of the APE class must not activate, or this
# shows nothing. It says nothing about the rest of an old release.
#
# Three more copies keep the engine: a delta class whose APE class is not in SAP,
# one whose APE class was never active, and an APE class whose request for the list
# of subscriptions fails. In all, a drop must not say that there is no subscription.
#
# Called by scripts/e2e.sh while its server runs. By hand, with a server registered
# at the destination:  SAP_PASSWORD=... scripts/e2e-no-engine.sh ERPL_REV_E2E
set -uo pipefail

DEST="${1:?usage: e2e-no-engine.sh <destination>}"
: "${SAP_PASSWORD:?set SAP_PASSWORD in the environment before running}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TMP="$(mktemp -d)"
adt() { uvx erpl-adt --host "${SAP_HOST:-localhost}" --port "${SAP_PORT:-50000}" \
            --user "${SAP_USER:-DEVELOPER}" --client "${SAP_CLIENT:-001}" \
            --password-env SAP_PASSWORD --timeout 300 "$@"; }
fail() { echo "NO ENGINE FAIL: $*" >&2; exit 1; }
cleanup() {
  local c
  for c in noeng ape delta noape inact noread; do
    adt object delete "/sap/bc/adt/oo/classes/zcl_erpl_e2e_$c" >/dev/null 2>&1
  done
  rm -rf "$TMP"
}
trap cleanup EXIT

without_engine() {
  sed -E 's/\b(cl_|if_)?dh(ape|amb|bas)_/\1xh\2_/Ig
          s/i_apisforclouddevelopment/x_apisforclouddevelopment/Ig
          s/cl_dd_ddl_annotation_service/cl_xd_ddl_annotation_service/Ig
          s/zcl_erpl_rev_(delta|ape)/zcl_erpl_e2e_\1/Ig' "$HERE/abap/$1" > "$TMP/$1"
}
put() {  # NAME file
  adt object create --type CLAS/OC --name "$1" --package '$TMP' \
      --description 'erpl-rev e2e (temporary)' >/dev/null 2>&1
  adt source write "$1" --file "$TMP/$2" --activate 2>&1
}

without_engine zcl_erpl_rev_delta.abap
without_engine zcl_erpl_rev_ape.abap
OUT="$(put ZCL_ERPL_E2E_DELTA zcl_erpl_rev_delta.abap)"
grep -qE "Activated|Nothing to activate" <<<"$OUT" || fail "the delta class needs the engine: $OUT"
OUT="$(put ZCL_ERPL_E2E_APE zcl_erpl_rev_ape.abap)"
grep -q "XH[A-Z_]*\" is unknown" <<<"$OUT" || fail "the engine was not taken out: $OUT"
echo "   the delta class activates without the engine, the APE class does not"

# The APE class of these two: not in SAP, and the one that did not activate above.
delta_with() {  # name of the copy, its APE class
  sed -E "s/zcl_erpl_rev_delta/zcl_erpl_e2e_$1/Ig; s/'ZCL_ERPL_REV_APE'/'$2'/" \
    "$HERE/abap/zcl_erpl_rev_delta.abap" > "$TMP/$1.abap"
}
delta_with noape ZCL_ERPL_E2E_GONE
delta_with inact ZCL_ERPL_E2E_APE
sed -E 's/zcl_erpl_rev_ape/zcl_erpl_e2e_noread/Ig; s/com\.sap\.abap\.subscr\.reader\.v1/com.sap.abap.subscr.nothing.v1/' \
  "$HERE/abap/zcl_erpl_rev_ape.abap" > "$TMP/noread.abap"
for c in noape inact noread; do
  OUT="$(put "ZCL_ERPL_E2E_${c^^}" "$c.abap")"
  grep -qE "Activated|Nothing to activate" <<<"$OUT" || fail "the copy $c did not activate: $OUT"
done

# With the engine, but with a class that cannot be called.
not_callable() {
  cat <<ABAP
    out->write( |register $1=[{ zcl_erpl_e2e_$1=>register( ls ) }]| ).
    zcl_erpl_rev_util=>query( |INSERT INTO _erpl_rev_delta_state (target, method, source_from, | &&
      |keys, cadence, subscriber_process, status) VALUES ('noeng_ape', 'APE_FULL', | &&
      |'ZERPL_APE_D', 'CLIENT,ID', 'manual', 'NOENG', 'IDLE')| ).
    out->write( |run $1=[{ zcl_erpl_e2e_$1=>run( 'noeng_ape' )-error }]| ).
    out->write( |drop $1=[{ zcl_erpl_e2e_$1=>drop( 'noeng_ape' ) }]| ).
    out->write( |still $1={ zcl_erpl_e2e_$1=>scalar(
      |SELECT count(*) AS n FROM _erpl_rev_delta_state WHERE target = 'noeng_ape'| ) }| ).
    zcl_erpl_rev_util=>query( |DELETE FROM _erpl_rev_delta_state WHERE target = 'noeng_ape'| ).
ABAP
}

cat > "$TMP/noeng.abap" <<ABAP
CLASS zcl_erpl_e2e_noeng DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.
CLASS zcl_erpl_e2e_noeng IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    DATA(lv_no) = zcl_erpl_rev_util=>use_destination( '$DEST' ).
    IF lv_no IS NOT INITIAL. out->write( |DUMP: { lv_no }| ). RETURN. ENDIF.
    DATA ls TYPE zcl_erpl_e2e_delta=>ty_state.
    SELECT COUNT(*) FROM scarr INTO @DATA(lv_source).

    " The methods that read tables go on working.
    ls = VALUE #( target = 'noeng_snap' method = 'SNAPSHOT' source_from = 'SCARR'
                  keys = 'MANDT,CARRID' cadence = 'manual' ).
    out->write( |register snapshot=[{ zcl_erpl_e2e_delta=>register( ls ) }]| ).
    zcl_erpl_rev_util=>query( zcl_erpl_rev_util=>describe_table(
      iv_tab = 'SCARR' iv_target = 'noeng_snap' )-ddl ).
    DATA(ls_run) = zcl_erpl_e2e_delta=>run( 'noeng_snap' ).
    DATA(lv_rows) = zcl_erpl_e2e_delta=>scalar( 'SELECT count(*) AS n FROM noeng_snap' ).
    out->write( |run snapshot=[{ ls_run-error }] complete={
      xsdbool( lv_source > 0 AND lv_rows = lv_source ) }| ).

    " The two that need it say so: when registered, and when a target of an
    " older system is run. Such a target can still be dropped.
    ls = VALUE #( target = 'noeng_ape' method = 'APE_FULL' source_from = 'ZERPL_APE_D'
                  keys = 'CLIENT,ID' cadence = 'manual' subscriber_process = 'NOENG' ).
    out->write( |register ape=[{ zcl_erpl_e2e_delta=>register( ls ) }]| ).
    zcl_erpl_rev_util=>query( |INSERT INTO _erpl_rev_delta_state (target, method, source_from, | &&
      |keys, cadence, subscriber_process, status) VALUES ('noeng_ape', 'APE_FULL', | &&
      |'ZERPL_APE_D', 'CLIENT,ID', 'manual', 'NOENG', 'IDLE')| ).
    out->write( |run ape=[{ zcl_erpl_e2e_delta=>run( 'noeng_ape' )-error }]| ).
    out->write( |drop ape=[{ zcl_erpl_e2e_delta=>drop( 'noeng_ape' ) }]| ).
    out->write( |drop snapshot=[{ zcl_erpl_e2e_delta=>drop( 'noeng_snap' ) }]| ).
    zcl_erpl_rev_util=>query( 'DROP TABLE IF EXISTS noeng_snap' ).

$(for c in noape inact; do not_callable "$c"; done)
    " Nothing there, and not known whether something is there.
    out->write( |drop none=[{ zcl_erpl_rev_ape=>drop_subscription(
      iv_cds = 'ZERPL_APE_D' iv_sub = 'NOENG_NONE' ) }]| ).
    out->write( |drop unknown=[{ zcl_erpl_e2e_noread=>drop_subscription(
      iv_cds = 'ZERPL_APE_D' iv_sub = 'NOENG_NONE' ) }]| ).
  ENDMETHOD.
ENDCLASS.
ABAP
OUT="$(put ZCL_ERPL_E2E_NOENG noeng.abap)"
grep -qE "Activated|Nothing to activate" <<<"$OUT" || fail "the driver did not activate: $OUT"
OUT="$(adt object run ZCL_ERPL_E2E_NOENG 2>&1)"
has() { grep -qF "$1" <<<"$OUT" || fail "expected '$1' in: $OUT"; }
has "register snapshot=[]"
has "run snapshot=[] complete=X"
has "register ape=[this system has no APE/DHAPE engine"
has "run ape=[this system has no APE/DHAPE engine"
has "drop ape=[dropped noeng_ape"
has "drop snapshot=[dropped noeng_snap"
echo "   SNAPSHOT runs, APE_FULL is refused with the reason, and both can be dropped"
for c in "noape ZCL_ERPL_E2E_GONE" "inact ZCL_ERPL_E2E_APE"; do
  has "register ${c% *}=[${c#* } could not be called"
  has "run ${c% *}=[${c#* } could not be called"
  has "drop ${c% *}=[ERROR: noeng_ape: drop refused, its subscription NOENG"
  has "still ${c% *}=1"
done
has "drop none=[no live subscription"
has "drop unknown=[erase unverified, SAP did not list its subscriptions"
echo "   without a class that runs a drop is refused; without an answer from SAP it says unverified"
echo "NO ENGINE OK"
