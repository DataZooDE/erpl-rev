#!/usr/bin/env bash
# A user with few rights and the CLI, against a live ABAP system (issue #126).
#
# Creates one SAP user with the profile ZERPL_E2E, first without and then with the
# rights of docs/security.md 6a and the right for one table, and runs the CLI as
# that user. The user, its
# profile and the class that makes them are removed at the end, also on failure.
#
# For a server with another name (ERPL_REV_DESTINATION) the CLI makes a temporary
# class instead of starting the driver class. docs/security.md 6a says which rights
# that takes in addition, and then this user gets them too.
#
# Called by scripts/e2e.sh while its server runs. By hand, with a server of your
# own registered as ERPL_REV:
#
#   SAP_PASSWORD=... scripts/e2e-driver-rights.sh ./build/erpl_rev_server
set -uo pipefail

BIN="${1:?usage: e2e-driver-rights.sh <erpl-rev binary>}"
: "${SAP_PASSWORD:?set SAP_PASSWORD in the environment before running}"
export SAP_HOST="${SAP_HOST:-localhost}" SAP_PORT="${SAP_PORT:-50000}" SAP_CLIENT="${SAP_CLIENT:-001}"
ADMIN="${SAP_USER:-DEVELOPER}"
NARROW=ERPL_E2E_LOW
CLS=ZCL_ERPL_E2E_RIGHTS
OTHER=""; [ "${ERPL_REV_DESTINATION:-ERPL_REV}" = ERPL_REV ] || OTHER=X
# Letters of both cases, digits and a sign: what the usual password rules ask for.
# Only for the minutes this runs.
LOWPW="Aa1#$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')"
TMP="$(mktemp -d)"
adt() { uvx erpl-adt --host "$SAP_HOST" --port "$SAP_PORT" --user "$ADMIN" --client "$SAP_CLIENT" \
            --password-env SAP_PASSWORD --timeout 300 "$@"; }
low() { SAP_USER="$NARROW" SAP_PASSWORD="$LOWPW" "$BIN" "$@" 2>&1; }
fail() { echo "DRIVER RIGHTS FAIL: $*" >&2; exit 1; }

# $1: none | documented | remove
rights() {
  sed -e "s/%MODE%/$1/" -e "s/%PW%/$LOWPW/" -e "s/%OTHER%/$OTHER/" > "$TMP/rights.abap" <<'ABAP'
CLASS zcl_erpl_e2e_rights DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
  PRIVATE SECTION.
    CONSTANTS c_user TYPE xubname VALUE 'ERPL_E2E_LOW'.
    CONSTANTS c_prof TYPE xuprofile VALUE 'ZERPL_E2E'.
    DATA auths TYPE STANDARD TABLE OF usaut WITH DEFAULT KEY.
    DATA vals TYPE STANDARD TABLE OF usval WITH DEFAULT KEY.
    METHODS auth IMPORTING iv_object TYPE csequence iv_name TYPE csequence.
    METHODS val IMPORTING iv_object TYPE csequence iv_name TYPE csequence
                          iv_field TYPE csequence iv_value TYPE csequence.
    METHODS profile IMPORTING iv_action TYPE csequence RETURNING VALUE(rv) TYPE string.
ENDCLASS.
CLASS zcl_erpl_e2e_rights IMPLEMENTATION.
  METHOD auth.
    APPEND VALUE #( action = '01' objct = iv_object auth = iv_name atext = 'erpl-rev e2e' ) TO auths.
  ENDMETHOD.
  METHOD val.
    APPEND VALUE #( objct = iv_object auth = iv_name sfield = iv_field von = iv_value ) TO vals.
  ENDMETHOD.
  METHOD profile.
    DATA: ret TYPE bapirettab,
          prof_in TYPE STANDARD TABLE OF uspro WITH DEFAULT KEY,
          prof_out TYPE STANDARD TABLE OF uspro WITH DEFAULT KEY,
          auth_out TYPE STANDARD TABLE OF usaut WITH DEFAULT KEY.
    CALL FUNCTION 'SUSR_INTERFACE_PROF'
      EXPORTING profile = c_prof ptext = 'erpl-rev e2e' ptype = 'S' action = iv_action
                no_check_in_create_mode = abap_true no_check_in_update_mode = abap_true
      IMPORTING return = ret
      TABLES values = vals auths = auths prof_in = prof_in prof_out = prof_out auth_out = auth_out
      EXCEPTIONS OTHERS = 1.
    rv = |profile { iv_action } subrc={ sy-subrc } { VALUE #( ret[ type = 'E' ]-message OPTIONAL ) }|.
    COMMIT WORK AND WAIT.
  ENDMETHOD.
  METHOD if_oo_adt_classrun~main.
    DATA ret TYPE STANDARD TABLE OF bapiret2 WITH DEFAULT KEY.
    CALL FUNCTION 'BAPI_USER_DELETE' EXPORTING username = c_user TABLES return = ret.
    CALL FUNCTION 'BAPI_TRANSACTION_COMMIT' EXPORTING wait = abap_true.
    SELECT SINGLE profn FROM usr10 WHERE profn = @c_prof INTO @DATA(lv_there).
    IF sy-subrc = 0.
      out->write( profile( '06' ) ).
    ENDIF.
    IF '%MODE%' = 'remove'.
      SELECT COUNT(*) FROM usr02 WHERE bname = @c_user INTO @DATA(lv_left).
      SELECT COUNT(*) FROM usr10 WHERE profn = @c_prof INTO @DATA(lv_leftp).
      out->write( |RIGHTS left={ lv_left + lv_leftp }| ).
      RETURN.
    ENDIF.

    " ADT itself, and seeing objects in it.
    auth( iv_object = 'S_ADT_RES' iv_name = 'ZERPL_E2EA' ).
    val( iv_object = 'S_ADT_RES' iv_name = 'ZERPL_E2EA' iv_field = 'URI' iv_value = '/sap/bc/adt/*' ).
    auth( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ED' ).
    val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ED' iv_field = 'DEVCLASS' iv_value = '*' ).
    val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ED' iv_field = 'OBJTYPE' iv_value = '*' ).
    val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ED' iv_field = 'OBJNAME' iv_value = '*' ).
    val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ED' iv_field = 'P_GROUP' iv_value = '*' ).
    val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ED' iv_field = 'ACTVT' iv_value = '03' ).
    IF '%MODE%' = 'documented'.
      " docs/security.md 6a, and no more.
      auth( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ER' ).
      val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ER' iv_field = 'DEVCLASS' iv_value = '*' ).
      val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ER' iv_field = 'OBJTYPE' iv_value = 'CLAS' ).
      val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ER' iv_field = 'OBJNAME' iv_value = 'ZCL_ERPL_REV_CLIDRV' ).
      val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ER' iv_field = 'OBJNAME' iv_value = 'ZCL_ERPL_REV_DIAG' ).
      val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ER' iv_field = 'P_GROUP' iv_value = '*' ).
      val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ER' iv_field = 'ACTVT' iv_value = '03' ).
      val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2ER' iv_field = 'ACTVT' iv_value = '16' ).
      IF '%OTHER%' = 'X'.
        auth( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2EC' ).
        val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2EC' iv_field = 'DEVCLASS' iv_value = '*' ).
        val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2EC' iv_field = 'OBJTYPE' iv_value = 'CLAS' ).
        val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2EC' iv_field = 'OBJNAME' iv_value = 'ZCL_ERPL_REV_CLI_*' ).
        val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2EC' iv_field = 'P_GROUP' iv_value = '*' ).
        val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2EC' iv_field = 'ACTVT' iv_value = '01' ).
        val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2EC' iv_field = 'ACTVT' iv_value = '02' ).
        val( iv_object = 'S_DEVELOP' iv_name = 'ZERPL_E2EC' iv_field = 'ACTVT' iv_value = '16' ).
      ENDIF.
      SELECT SINGLE objct FROM tobj WHERE objct = 'S_ABPLNGVS' INTO @DATA(lv_object).
      IF sy-subrc = 0.
        auth( iv_object = 'S_ABPLNGVS' iv_name = 'ZERPL_E2EL' ).
        val( iv_object = 'S_ABPLNGVS' iv_name = 'ZERPL_E2EL' iv_field = 'ACTVT' iv_value = '16' ).
        IF '%OTHER%' = 'X'.
          val( iv_object = 'S_ABPLNGVS' iv_name = 'ZERPL_E2EL' iv_field = 'ACTVT' iv_value = '01' ).
          val( iv_object = 'S_ABPLNGVS' iv_name = 'ZERPL_E2EL' iv_field = 'ACTVT' iv_value = '02' ).
        ENDIF.
        val( iv_object = 'S_ABPLNGVS' iv_name = 'ZERPL_E2EL' iv_field = 'ABP_LNG_VS' iv_value = ` ` ).
      ENDIF.
      " One table by name; SPFLI is the one without a right.
      auth( iv_object = 'S_TABU_NAM' iv_name = 'ZERPL_E2ET' ).
      val( iv_object = 'S_TABU_NAM' iv_name = 'ZERPL_E2ET' iv_field = 'ACTVT' iv_value = '03' ).
      val( iv_object = 'S_TABU_NAM' iv_name = 'ZERPL_E2ET' iv_field = 'TABLE' iv_value = 'SCARR' ).
    ENDIF.
    out->write( profile( '01' ) ).

    CLEAR ret.
    CALL FUNCTION 'BAPI_USER_CREATE1'
      EXPORTING username = c_user logondata = VALUE bapilogond( ustyp = 'B' )
                password = VALUE bapipwd( bapipwd = '%PW%' )
                address = VALUE bapiaddr3( lastname = 'erpl-rev e2e' )
      TABLES return = ret.
    out->write( |user { VALUE #( ret[ type = 'E' ]-message OPTIONAL ) }| ).
    CLEAR ret.
    DATA lt_p TYPE STANDARD TABLE OF bapiprof WITH DEFAULT KEY.
    lt_p = VALUE #( ( bapiprof = c_prof ) ).
    CALL FUNCTION 'BAPI_USER_PROFILES_ASSIGN' EXPORTING username = c_user TABLES profiles = lt_p return = ret.
    CALL FUNCTION 'BAPI_TRANSACTION_COMMIT' EXPORTING wait = abap_true.
    SELECT COUNT(*) FROM ust04 WHERE bname = @c_user AND profile = @c_prof INTO @DATA(lv_has).
    out->write( |RIGHTS %MODE% ready={ lv_has }| ).
  ENDMETHOD.
ENDCLASS.
ABAP
  adt object create --type CLAS/OC --name "$CLS" --package '$TMP' --description 'erpl-rev e2e' >/dev/null 2>&1
  adt source write "$CLS" --file "$TMP/rights.abap" --activate 2>&1 \
    | grep -qE "Activated|Nothing to activate" || { echo "$CLS did not activate" >&2; return 1; }
  adt object run "$CLS" 2>&1
}
cleanup() {
  local out
  out="$(rights remove)"
  grep -q "RIGHTS left=0" <<<"$out" || echo "WARNING: remove SAP user $NARROW and profile ZERPL_E2E by hand: $out" >&2
  adt object delete "/sap/bc/adt/oo/classes/$(tr '[:upper:]' '[:lower:]' <<<"$CLS")" >/dev/null 2>&1 \
    || echo "WARNING: class $CLS is left in \$TMP" >&2
  rm -rf "$TMP"
}
trap cleanup EXIT
status_of() { "$BIN" sql "SELECT status FROM _erpl_rev_cli_cmd ORDER BY cmd_id DESC LIMIT 1" --format csv --quiet 2>/dev/null | tail -1; }

OUT="$(rights none)"; grep -q "RIGHTS none ready=1" <<<"$OUT" || fail "could not create the user: $OUT"
OUT="$(low daemon status --yes)"; RC=$?
echo "$OUT" | sed 's/^/   | /'
if [ -n "$OTHER" ]; then
  [ "$RC" = 3 ] || fail "a refused temporary class ended with exit code $RC, not 3 (queued)"
  grep -q "needs the ABAP objects of this version and a user with S_DEVELOP" <<<"$OUT" \
    || fail "the right is not named"
else
  [ "$RC" = 1 ] || fail "a refused driver ended with exit code $RC"
  grep -q "SAP did not start the driver class ZCL_ERPL_REV_CLIDRV. It answered:" <<<"$OUT" || fail "SAP's answer is missing"
  grep -q "S_ABPLNGVS" <<<"$OUT" || fail "the rights are not named"
  grep -q "PENDING" <<<"$OUT" && fail "still a bare status"
  [ "$(status_of)" = ERROR ] || fail "the refused command is $(status_of), not taken back"
fi
OUT="$(low doctor)"
grep -q "SAP did not start ZCL_ERPL_REV_DIAG" <<<"$OUT" || fail "doctor hides the refusal: $OUT"
echo "   refused: SAP's words and the rights"

OUT="$(rights documented)"; grep -q "RIGHTS documented ready=1" <<<"$OUT" || fail "could not grant the rights: $OUT"
OUT="$(low daemon status --yes)" || fail "the documented rights are not enough: $OUT"
[ "$(status_of)" = DONE ] || fail "the command is $(status_of), not DONE"
if [ -n "$OTHER" ]; then   # doctor looks at the driver class only for ERPL_REV
  grep -q "could not delete the temporary class" <<<"$OUT" && fail "the documented rights leave a class behind: $OUT"
else
  OUT="$(low doctor)"
  grep -q "\[  ok  \] may start the driver class" <<<"$OUT" || fail "doctor does not see the rights: $OUT"
fi
echo "   granted: exactly the documented rights start the driver"

# Tables: SCARR may be displayed, SPFLI not. Every way to a source is asked.
rows_of() { "$BIN" sql "SELECT count(*) FROM $1" --format csv --quiet 2>/dev/null | tail -1; }
sql() { "$BIN" sql "$1" >/dev/null 2>&1; }
drop_all() { sql "DROP TABLE IF EXISTS e2e_low_yes; DROP TABLE IF EXISTS e2e_low_no"; }
refused() {   # $1 what, then the command
  local what="$1"; shift
  OUT="$(low "$@")" && fail "$what: SPFLI was not refused: $OUT"
  grep -q "$NARROW may not display SPFLI: neither S_TABU_NAM (ACTVT 03" <<<"$OUT" \
    || fail "$what: the missing right is not named: $OUT"
}
drop_all
OUT="$(low replicate --table SCARR --target e2e_low_yes --yes)" || fail "SCARR with the right: $OUT"
[ "$(rows_of e2e_low_yes)" -gt 0 ] 2>/dev/null || fail "SCARR with the right loaded no rows"
refused "replicate" replicate --table SPFLI --target e2e_low_no --yes
refused "a condition" replicate --table SCARR --target e2e_low_no --yes \
  --where "carrid IN ( SELECT carrid FROM spfli )"
refused "mass run" mass run --target e2e_low_no --source SPFLI --split records --part-col CONNID \
  --limit-rows 1 --yes
for m in "SNAPSHOT" "WATERMARK --chg-col DISTANCE --wm-kind NUMTS"; do
  # shellcheck disable=SC2086  # the method and its flags
  OUT="$(low sync create e2e_low_no --source SPFLI --keys MANDT,CARRID,CONNID --cadence manual --method $m --yes)" \
    || fail "could not register the target: $OUT"
  refused "sync run, ${m%% *}" sync run e2e_low_no --yes
  refused "validate, ${m%% *}" sync validate e2e_low_no --yes
  OUT="$(low sync drop e2e_low_no --yes)" || fail "could not drop the target: $OUT"
done
OUT="$(low sync create e2e_low_no --source SPFLI --keys MANDT,CARRID,CONNID --cadence manual --method SNAPSHOT --yes)" \
  || fail "could not register the target: $OUT"
refused "triggers" cdc provision --target e2e_low_no --yes
low sync drop e2e_low_no --yes >/dev/null
"$BIN" sql "SELECT count(*) FROM e2e_low_no" >/dev/null 2>&1 && fail "a refused load made a table"
drop_all
echo "   tables: the one with the right loads, the other is refused on every way"
echo "DRIVER RIGHTS OK"
