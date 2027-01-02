CLASS zcl_erpl_rev_cdctest DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
  PRIVATE SECTION.
    DATA: mv_pass TYPE i, mv_fail TYPE i, mo TYPE REF TO if_oo_adt_classrun_out.
    METHODS ok IMPORTING cond TYPE abap_bool what TYPE string detail TYPE string DEFAULT ''.
    METHODS cnt IMPORTING iv_sql TYPE string RETURNING VALUE(rv) TYPE i.
    METHODS has IMPORTING iv_sql TYPE string iv_sub TYPE string RETURNING VALUE(rv) TYPE abap_bool.
    METHODS m1_delete_only.
    METHODS m2_full_iud.
    METHODS m3_sflight.
    METHODS m4_keys_iud.
    METHODS m5_cds_view.
ENDCLASS.

CLASS zcl_erpl_rev_cdctest IMPLEMENTATION.

  METHOD ok.
    IF cond = abap_true. mv_pass = mv_pass + 1.
    ELSE. mv_fail = mv_fail + 1. mo->write( |FAIL { what }: { detail }| ). ENDIF.
  ENDMETHOD.

  METHOD cnt.
    rv = zcl_erpl_rev_delta=>scalar( iv_sql ).
  ENDMETHOD.

  METHOD has.
    DATA(ls) = zcl_erpl_rev_util=>query( iv_sql ).
    rv = xsdbool( ls-error IS INITIAL AND ls-rows CS iv_sub ).
  ENDMETHOD.

  METHOD if_oo_adt_classrun~main.
    mo = out.
    TRY.
        m1_delete_only( ).
        m2_full_iud( ).
        m3_sflight( ).
        m4_keys_iud( ).
        m5_cds_view( ).
      CATCH cx_root INTO DATA(lx).
        mv_fail = mv_fail + 1.
        out->write( |DUMP: { lx->get_text( ) }| ).
    ENDTRY.
    out->write( |CDC RESULT pass={ mv_pass } fail={ mv_fail }| ).
  ENDMETHOD.

  METHOD m1_delete_only.
    " Trigger-CDC delete-only on ZDELTA_WM (string keys CLIENT,ID — no type casting):
    " provision real HANA triggers on the source, physically delete rows, run one CDC
    " cycle, and assert the physical deletes are reflected in the DuckDB target — the
    " gap the watermark tier cannot see. Idempotent re-run is a no-op; teardown drops
    " the trigger/log/sequence (leaving ZDELTA_WM clean for the other suites).

    " Seed the source + full-load the DuckDB target.
    zcl_erpl_rev_deltadrv=>seed_wm( 10 ).
    zcl_erpl_rev_util=>replicate( iv_tab = 'ZDELTA_WM' iv_target = 'cdc_wm' ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM cdc_wm| ) = 10 ) what = 'CDC baseline=10' ).

    " Provision delete-only triggers (self-cleans any leftovers from a prior run).
    DATA(lv_pe) = zcl_erpl_rev_cdc=>provision(
      iv_target = 'cdc_wm' iv_source = 'ZDELTA_WM' iv_keys = 'CLIENT,ID' iv_mode = 'DELETE_ONLY'
      iv_replace = abap_true ).
    ok( cond = xsdbool( lv_pe IS INITIAL ) what = 'CDC provision ok' detail = lv_pe ).
    " A second time by mistake: refused, and the triggers below still work.
    DATA(lv_p2) = zcl_erpl_rev_cdc=>provision(
      iv_target = 'cdc_wm' iv_source = 'ZDELTA_WM' iv_keys = 'CLIENT,ID' iv_mode = 'DELETE_ONLY' ).
    ok( cond = xsdbool( lv_p2 CS 'already captures' )
        what = 'CDC provision of a live target is refused' detail = lv_p2 ).
    " On purpose: new triggers and a new log, and the cycle below reads them.
    lv_p2 = zcl_erpl_rev_cdc=>provision(
      iv_target = 'cdc_wm' iv_source = 'ZDELTA_WM' iv_keys = 'CLIENT,ID' iv_mode = 'DELETE_ONLY'
      iv_replace = abap_true ).
    ok( cond = xsdbool( lv_p2 IS INITIAL ) what = 'CDC provision replaces a live target' detail = lv_p2 ).

    " Physically delete two rows -> the AFTER DELETE trigger logs them.
    zcl_erpl_rev_deltadrv=>delete_wm( '0000000003' ).
    zcl_erpl_rev_deltadrv=>delete_wm( '0000000005' ).

    " One CDC cycle: read the log, apply, prune.
    DATA(r1) = zcl_erpl_rev_cdc=>run( 'cdc_wm' ).
    ok( cond = xsdbool( r1-error IS INITIAL ) what = 'CDC cycle ok' detail = r1-error ).
    ok( cond = xsdbool( r1-del = 2 ) what = 'CDC two physical deletes captured' detail = |{ r1-del }| ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM cdc_wm| ) = 8 ) what = 'CDC count 10->8' ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM cdc_wm WHERE id='0000000003'| ) = 0 )
        what = 'CDC deleted row 3 absent from target' ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM cdc_wm WHERE id='0000000005'| ) = 0 )
        what = 'CDC deleted row 5 absent from target' ).

    " Idempotent re-run: no new log rows -> nothing applied, target unchanged.
    DATA(r2) = zcl_erpl_rev_cdc=>run( 'cdc_wm' ).
    ok( cond = xsdbool( r2-applied = abap_false ) what = 'CDC idempotent re-run is a no-op'
        detail = |applied={ r2-applied } del={ r2-del }| ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM cdc_wm| ) = 8 ) what = 'CDC count still 8' ).

    " Heartbeat: run_due runs every provisioned (SEEDED/ACTIVE) CDC target.
    DATA(lt_due) = zcl_erpl_rev_cdc=>run_due( ).
    ok( cond = xsdbool( line_exists( lt_due[ table_line = 'cdc_wm' ] ) )
        what = 'CDC run_due runs the active target' ).

    " --- status is DERIVED from the catalogue, not from the registry ---------
    "
    " A trigger dropped out of band -- a system copy, a transport, a DBA -- is
    " invisible to the registry: the target keeps reporting ACTIVE and captures
    " nothing, and nobody finds out until rows are missing. So the status is
    " probed from the database and compared against the expected object list.
    "
    " Driven through the command driver's own entry point, which is exactly what
    " `erpl-rev cdc status` queues -- the CLI adds argument parsing and nothing
    " else, so this covers the whole mechanism.
    DATA lv_res TYPE string.
    DATA lv_err TYPE string.
    zcl_erpl_rev_clidrv=>execute( EXPORTING iv_verb = 'cdc_status'
                                            iv_params = '{"target":"cdc_wm"}'
                                  IMPORTING ev_result = lv_res ev_error = lv_err ).
    ok( cond = xsdbool( lv_err IS INITIAL AND lv_res CS 'ACTIVE' )
        what = 'CDC status: a healthy trigger set reads ACTIVE'
        detail = |{ lv_err }{ lv_res }| ).

    " Drop one trigger behind the registry's back and ask again.
    DATA(lv_pj) = zcl_erpl_rev_delta=>plan_json( iv_action = 'CDC_PROBE'
                                                 iv_target = 'cdc_wm' ).
    DATA(lv_tn) = zcl_erpl_rev_delta=>jarr( iv_json = lv_pj-json iv_key = 'triggers' ).
    REPLACE ALL OCCURRENCES OF `[` IN lv_tn WITH ``.
    REPLACE ALL OCCURRENCES OF `]` IN lv_tn WITH ``.
    REPLACE ALL OCCURRENCES OF `"` IN lv_tn WITH ``.
    SPLIT lv_tn AT ',' INTO TABLE DATA(lt_tn).
    READ TABLE lt_tn INTO DATA(lv_first) INDEX 1.
    DATA(lv_de) = zcl_erpl_rev_cdc=>repair_exec( |DROP TRIGGER "{ lv_first }"| ).
    ok( cond = xsdbool( lv_de IS INITIAL )
        what = 'CDC status: a trigger was dropped out of band' detail = lv_de ).

    zcl_erpl_rev_clidrv=>execute( EXPORTING iv_verb = 'cdc_status'
                                            iv_params = '{"target":"cdc_wm"}'
                                  IMPORTING ev_result = lv_res ev_error = lv_err ).
    ok( cond = xsdbool( lv_res CS 'INCONSISTENT' AND lv_res CS lv_first )
        what = 'CDC status: the missing trigger is detected AND named'
        detail = |{ lv_err }{ lv_res }| ).

    " Repair recreates only what is missing. If it re-ran the whole provision
    " DDL it would recreate the shadow table and reset the position, discarding
    " every change captured since -- a repair that loses what it was run to
    " protect. So the position must survive it.
    DATA(lv_pos0) = zcl_erpl_rev_delta=>scalar(
      |SELECT position AS c FROM _erpl_rev_cdc WHERE target='cdc_wm'| ).
    zcl_erpl_rev_clidrv=>execute( EXPORTING iv_verb = 'cdc_repair'
                                            iv_params = '{"target":"cdc_wm"}'
                                  IMPORTING ev_result = lv_res ev_error = lv_err ).
    ok( cond = xsdbool( lv_err IS INITIAL ) what = 'CDC repair ran' detail = |{ lv_err }{ lv_res }| ).

    " Read the STORED status, without asking for a fresh derivation.
    "
    " This used to call cdc_status again, which re-probed and re-persisted --
    " so the assertion passed whether or not repair had updated anything, and
    " it hid the real gap: repair left the target INCONSISTENT and the tick
    " planner went on skipping it. The operator is told the repair worked and
    " replication stays stopped.
    DATA(lv_stored) = zcl_erpl_rev_delta=>scalar(
      |SELECT count(*) AS c FROM _erpl_rev_cdc | &&
      |WHERE target='cdc_wm' AND status='ACTIVE'| ).
    ok( cond = xsdbool( lv_stored = 1 )
        what = 'CDC repair: it left the target ACTIVE, so the planner runs it again'
        detail = |stored status rows matching ACTIVE: { lv_stored }| ).
    DATA(lv_pos1) = zcl_erpl_rev_delta=>scalar(
      |SELECT position AS c FROM _erpl_rev_cdc WHERE target='cdc_wm'| ).
    ok( cond = xsdbool( lv_pos0 = lv_pos1 )
        what = 'CDC repair: the position was NOT reset'
        detail = |before { lv_pos0 }, after { lv_pos1 }| ).

    " Teardown: drop trigger + log + sequence (trigger first, so ZDELTA_WM stays usable).
    DATA(lv_te) = zcl_erpl_rev_cdc=>teardown( 'cdc_wm' ).
    ok( cond = xsdbool( lv_te IS INITIAL ) what = 'CDC teardown ok (no orphan objects)' detail = lv_te ).
  ENDMETHOD.

  METHOD m2_full_iud.
    " FULL_IUD on ZDELTA_WM (a source without a usable change column): provision
    " AFTER INSERT/UPDATE/DELETE triggers that log the full row image, then make all
    " three kinds of change and prove one cycle reflects insert + update + delete in
    " the DuckDB target — the server upserts the I/U row images and deletes by key.
    zcl_erpl_rev_deltadrv=>seed_wm( 10 ).
    zcl_erpl_rev_util=>replicate( iv_tab = 'ZDELTA_WM' iv_target = 'cdc_iud' ).
    DATA(lv_pe) = zcl_erpl_rev_cdc=>provision(
      iv_target = 'cdc_iud' iv_source = 'ZDELTA_WM' iv_keys = 'CLIENT,ID' iv_mode = 'FULL_IUD'
      iv_replace = abap_true ).
    ok( cond = xsdbool( lv_pe IS INITIAL ) what = 'CDC(iud) provision ok' detail = lv_pe ).
    DATA(lv_n0) = cnt( |SELECT count(*) AS c FROM cdc_iud| ).

    " one insert, one update, one delete -> three trigger rows (I/U/D).
    zcl_erpl_rev_deltadrv=>insert_wm( '0000000011' ).
    zcl_erpl_rev_deltadrv=>touch_wm( '0000000002' ).
    zcl_erpl_rev_deltadrv=>delete_wm( '0000000004' ).

    DATA(r1) = zcl_erpl_rev_cdc=>run( 'cdc_iud' ).
    ok( cond = xsdbool( r1-error IS INITIAL ) what = 'CDC(iud) cycle ok' detail = r1-error ).
    ok( cond = xsdbool( r1-ins = 1 ) what = 'CDC(iud) one insert' detail = |{ r1-ins }| ).
    ok( cond = xsdbool( r1-upd = 1 ) what = 'CDC(iud) one update' detail = |{ r1-upd }| ).
    ok( cond = xsdbool( r1-del = 1 ) what = 'CDC(iud) one delete' detail = |{ r1-del }| ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM cdc_iud| ) = lv_n0 + 1 - 1 )
        what = 'CDC(iud) net count (+1 insert, -1 delete)' ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM cdc_iud WHERE id='0000000011'| ) = 1 )
        what = 'CDC(iud) inserted row 11 present' ).
    ok( cond = has( iv_sql = |SELECT name FROM cdc_iud WHERE id='0000000002'| iv_sub = 'touched' )
        what = 'CDC(iud) updated row 2 carries the new value' ).

    " The binary column, on both the update and the insert.
    "
    " A RAW value reaches the shadow log as hex TEXT (the log types every column
    " NVARCHAR and HANA renders binary that way) but reaches a full load as
    " bytes. Casting that text straight to BLOB reinterprets the characters --
    " 'A1B2C3' becomes the six ASCII bytes spelling the word, not the three it
    " names -- and the row still applies, with the right count and a corrupt
    " payload. Nothing here could see that: every column of this fixture was
    " character, numeric or a date until ZDELTA_WM gained XGUID.
    "
    " Compared against whatever SAP actually stored, not a literal: the string
    " template renders an X field as uppercase hex, which is the same
    " canonicalisation zcl_erpl_rev_util=>fingerprint_cell uses for RAW, and
    " DuckDB's hex() is its counterpart. One canonicalisation, not a second one
    " written here to agree with itself.
    SELECT SINGLE xguid FROM zdelta_wm
      WHERE id = '0000000002' INTO @DATA(lv_x_upd).
    ok( cond = has( iv_sql = |SELECT hex(xguid) AS h FROM cdc_iud WHERE id='0000000002'|
                    iv_sub = |{ lv_x_upd }| )
        what = 'CDC(iud) updated row 2 carries the binary column as bytes'
        detail = |sap={ lv_x_upd }| ).

    SELECT SINGLE xguid FROM zdelta_wm
      WHERE id = '0000000011' INTO @DATA(lv_x_ins).
    ok( cond = has( iv_sql = |SELECT hex(xguid) AS h FROM cdc_iud WHERE id='0000000011'|
                    iv_sub = |{ lv_x_ins }| )
        what = 'CDC(iud) inserted row 11 carries the binary column as bytes'
        detail = |sap={ lv_x_ins }| ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM cdc_iud WHERE id='0000000004'| ) = 0 )
        what = 'CDC(iud) deleted row 4 absent' ).

    DATA(r2) = zcl_erpl_rev_cdc=>run( 'cdc_iud' ).
    ok( cond = xsdbool( r2-applied = abap_false ) what = 'CDC(iud) idempotent re-run is a no-op'
        detail = |applied={ r2-applied }| ).

    DATA(lv_te) = zcl_erpl_rev_cdc=>teardown( 'cdc_iud' ).
    ok( cond = xsdbool( lv_te IS INITIAL ) what = 'CDC(iud) teardown ok' detail = lv_te ).
  ENDMETHOD.

  METHOD m4_keys_iud.
    " KEYS_IUD, live, on a COMPOSITE key with a DATS part.
    "
    " This mode had no test anywhere -- not here, not in the unit tier -- and it
    " had never completed a cycle on any system. Three defects sat behind that
    " silence: the server named the staging table after the log while the
    " executor named it after the target, the net-key parser turned a composite
    " key's trailing fragment into a tuple of empty strings, and the apply
    " re-parsed already-typed image values as text. None of them can reach a
    " single-column, all-VARCHAR fixture, which is what every existing case was.
    "
    " What only a live arm can prove: %STG% substitution, net_key_rows over a
    " real composite key, key_in_predicate, the __cdcimg re-read staging, the
    " position advance and the %CONF% prune. All of those exist only in ABAP.
    DATA: lv_c TYPE s_carr_id, lv_n TYPE s_conn_id, lv_d TYPE s_date.
    zcl_erpl_rev_deltadrv=>sflight_default(
      IMPORTING ev_carrid = lv_c ev_connid = lv_n ev_fldate = lv_d ).
    IF lv_c IS INITIAL. RETURN. ENDIF.
    DATA(lv_a) = CONV s_date( '20991229' ).
    DATA(lv_b) = CONV s_date( '20991228' ).

    " Seed with one demo flight present, so the batch below can UPDATE it.
    zcl_erpl_rev_deltadrv=>sflight_purge_demo( ).
    zcl_erpl_rev_deltadrv=>sflight_change( iv_kind = 'I' iv_carrid = lv_c
                                           iv_connid = lv_n iv_fldate = lv_a ).
    zcl_erpl_rev_util=>replicate( iv_tab = 'SFLIGHT' iv_target = 'sflight_keys' ).
    " The change log is switched on in _erpl_rev_delta_state, and a CDC target
    " has no row there unless one is made -- `replicate` does not create one.
    " An UPDATE therefore matched nothing and the log stayed off, which reads
    " as "the delete was not logged" rather than "logging was never on".
    zcl_erpl_rev_util=>query(
      |DELETE FROM _erpl_rev_delta_state WHERE target='sflight_keys'| ).
    zcl_erpl_rev_util=>query(
      |INSERT INTO _erpl_rev_delta_state (target, method, source_from, keys, log_enabled) | &&
      |VALUES ('sflight_keys','CDC','SFLIGHT','MANDT,CARRID,CONNID,FLDATE',true)| ).

    DATA(lv_pe) = zcl_erpl_rev_cdc=>provision(
      iv_target = 'sflight_keys' iv_source = 'SFLIGHT'
      iv_keys = 'MANDT,CARRID,CONNID,FLDATE' iv_mode = 'KEYS_IUD'
      iv_replace = abap_true ).
    ok( cond = xsdbool( lv_pe IS INITIAL ) what = 'CDC(keys) provision ok' detail = lv_pe ).
    IF lv_pe IS NOT INITIAL.
      zcl_erpl_rev_deltadrv=>sflight_purge_demo( ).
      RETURN.
    ENDIF.

    " One batch carrying all three ops, so the coalesce and both races are on
    " the same cycle rather than three tidy ones.
    zcl_erpl_rev_deltadrv=>sflight_change( iv_kind = 'U' iv_carrid = lv_c
                                           iv_connid = lv_n iv_fldate = lv_a ).
    zcl_erpl_rev_deltadrv=>sflight_change( iv_kind = 'I' iv_carrid = lv_c
                                           iv_connid = lv_n iv_fldate = lv_b ).
    DATA(r1) = zcl_erpl_rev_cdc=>run( 'sflight_keys' ).
    ok( cond = xsdbool( r1-error IS INITIAL )
        what = 'CDC(keys) the cycle ran'
        detail = |err={ r1-error } applied={ r1-applied } ins={ r1-ins } | &&
                 |upd={ r1-upd } del={ r1-del } prune={ r1-prune }| ).
    IF r1-error IS NOT INITIAL.
      zcl_erpl_rev_cdc=>teardown( 'sflight_keys' ).
      zcl_erpl_rev_deltadrv=>sflight_purge_demo( ).
      RETURN.
    ENDIF.

    " The values came from the RE-READ, not from the log -- the log carries keys
    " only, so a target that matches SAP here proves the whole images path.
    SELECT SINGLE price FROM sflight
      WHERE carrid = @lv_c AND connid = @lv_n AND fldate = @lv_a INTO @DATA(lv_px).
    DATA(lv_dp) = zcl_erpl_rev_delta=>scalar(
      |SELECT CAST(round(price) AS BIGINT) AS c FROM sflight_keys | &&
      |WHERE carrid='{ lv_c }' AND fldate='2099-12-29'| ).
    ok( cond = xsdbool( lv_dp = CONV i( lv_px ) )
        what = 'CDC(keys) the updated row carries re-read VALUES, not log text'
        detail = |duck={ lv_dp } sap={ CONV i( lv_px ) }| ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM sflight_keys | &&
                             |WHERE fldate='2099-12-28'| ) = 1 )
        what = 'CDC(keys) the inserted row arrived' ).

    " The position advanced, and the SAP-side log was pruned behind it.
    ok( cond = xsdbool( cnt( |SELECT coalesce(position,0) AS c FROM _erpl_rev_cdc | &&
                             |WHERE target='sflight_keys'| ) > 0 )
        what = 'CDC(keys) the position advanced' ).

    " Delete one, and check the change log agrees with what the apply reported.
    zcl_erpl_rev_deltadrv=>sflight_change( iv_kind = 'D' iv_carrid = lv_c
                                           iv_connid = lv_n iv_fldate = lv_b ).
    DATA(r2) = zcl_erpl_rev_cdc=>run( 'sflight_keys' ).
    ok( cond = xsdbool( r2-error IS INITIAL AND r2-del = 1 )
        what = 'CDC(keys) a physical delete is captured' detail = |{ r2-error }{ r2-del }| ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM sflight_keys | &&
                             |WHERE fldate='2099-12-28'| ) = 0 )
        what = 'CDC(keys) the deleted row left the target' ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM _erpl_rev_log_sflight_keys | &&
                             |WHERE _op='D'| ) = 1 )
        what = 'CDC(keys) the change log recorded the delete'
        detail = |D rows={ cnt( |SELECT count(*) AS c FROM _erpl_rev_log_sflight_keys | &&
                                |WHERE _op='D'| ) } all={ cnt( |SELECT count(*) AS c FROM | &&
                                |_erpl_rev_log_sflight_keys| ) } res.del={ r2-del }| ).

    " And a cycle with nothing to do does nothing -- the property that makes a
    " crashed cycle safe to simply re-run.
    DATA(r3) = zcl_erpl_rev_cdc=>run( 'sflight_keys' ).
    ok( cond = xsdbool( r3-applied = abap_false )
        what = 'CDC(keys) an empty batch is a no-op' ).

    DATA(lv_te) = zcl_erpl_rev_cdc=>teardown( 'sflight_keys' ).
    ok( cond = xsdbool( lv_te IS INITIAL ) what = 'CDC(keys) teardown ok' detail = lv_te ).
    zcl_erpl_rev_deltadrv=>sflight_purge_demo( ).
    " And the registration row this arm created, or it stays in every operator
    " view for the rest of the run: the monitor renders a fixed frame, so one
    " extra target pushed the daemon line out of it and the NEXT lane failed.
    zcl_erpl_rev_util=>query(
      |DELETE FROM _erpl_rev_delta_state WHERE target='sflight_keys'| ).
    zcl_erpl_rev_util=>query( |DROP TABLE IF EXISTS _erpl_rev_log_sflight_keys| ).
    zcl_erpl_rev_util=>query( |DROP SEQUENCE IF EXISTS _erpl_rev_log_sflight_keys_seq| ).
    zcl_erpl_rev_util=>query( |DROP TABLE IF EXISTS sflight_keys| ).
  ENDMETHOD.

  METHOD m5_cds_view.
    " A CDS view has no entry in DD02L, so the check of the table kind never saw
    " it. It is refused by name, before anything is registered or created.
    DATA(lv_pe) = zcl_erpl_rev_cdc=>provision(
      iv_target = 'cdc_view' iv_source = 'ZERPL_C_FLIGHTS_DE'
      iv_keys = 'CARRID,CONNID,FLDATE' iv_mode = 'DELETE_ONLY' ).
    ok( cond = xsdbool( lv_pe CS 'is a CDS view' AND lv_pe CS 'SNAPSHOT or WATERMARK' )
        what = 'CDC refuses triggers on a CDS view' detail = lv_pe ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM _erpl_rev_cdc WHERE target='cdc_view'| ) = 0 )
        what = 'CDC left nothing behind for the refused view' ).
  ENDMETHOD.

  METHOD m3_sflight.
    " The flight-booking demo wired to trigger-CDC: provision delete-only triggers on
    " SFLIGHT (which has a DATE key FLDATE and a NUMC key CONNID) and prove a PHYSICAL
    " flight delete is captured into the DuckDB target — using a far-future demo flight
    " so real data is never touched. Exercises the type-aware key casting end to end.
    DATA: lv_c TYPE s_carr_id, lv_n TYPE s_conn_id, lv_d TYPE s_date.
    zcl_erpl_rev_deltadrv=>sflight_default(
      IMPORTING ev_carrid = lv_c ev_connid = lv_n ev_fldate = lv_d ).
    ok( cond = xsdbool( lv_c IS NOT INITIAL ) what = 'CDC(sflight) demo data present' ).
    IF lv_c IS INITIAL. RETURN. ENDIF.
    DATA(lv_demo) = CONV s_date( '20991231' ).

    " seed the target WITH a demo flight present, then provision the triggers.
    zcl_erpl_rev_deltadrv=>sflight_purge_demo( ).
    zcl_erpl_rev_deltadrv=>sflight_change( iv_kind = 'I' iv_carrid = lv_c iv_connid = lv_n iv_fldate = lv_demo ).
    zcl_erpl_rev_util=>replicate( iv_tab = 'SFLIGHT' iv_target = 'sflight_cdc' ).
    DATA(lv_n0) = cnt( |SELECT count(*) AS c FROM sflight_cdc| ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM sflight_cdc WHERE fldate='2099-12-31'| ) = 1 )
        what = 'CDC(sflight) demo flight seeded' ).

    DATA(lv_pe) = zcl_erpl_rev_cdc=>provision(
      iv_target = 'sflight_cdc' iv_source = 'SFLIGHT'
      iv_keys = 'MANDT,CARRID,CONNID,FLDATE' iv_mode = 'DELETE_ONLY'
      iv_replace = abap_true ).
    ok( cond = xsdbool( lv_pe IS INITIAL ) what = 'CDC(sflight) provision ok' detail = lv_pe ).

    " physically delete the demo flight -> the AFTER DELETE trigger logs it.
    zcl_erpl_rev_deltadrv=>sflight_change( iv_kind = 'D' iv_carrid = lv_c iv_connid = lv_n iv_fldate = lv_demo ).
    DATA(r1) = zcl_erpl_rev_cdc=>run( 'sflight_cdc' ).
    ok( cond = xsdbool( r1-error IS INITIAL ) what = 'CDC(sflight) cycle ok' detail = r1-error ).
    ok( cond = xsdbool( r1-del = 1 ) what = 'CDC(sflight) physical delete captured (DATE+NUMC keys)'
        detail = |{ r1-del }| ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM sflight_cdc WHERE fldate='2099-12-31'| ) = 0 )
        what = 'CDC(sflight) deleted flight absent from target' ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM sflight_cdc| ) = lv_n0 - 1 )
        what = 'CDC(sflight) count -1' ).

    DATA(r2) = zcl_erpl_rev_cdc=>run( 'sflight_cdc' ).
    ok( cond = xsdbool( r2-applied = abap_false ) what = 'CDC(sflight) idempotent re-run no-op' ).

    DATA(lv_te) = zcl_erpl_rev_cdc=>teardown( 'sflight_cdc' ).
    ok( cond = xsdbool( lv_te IS INITIAL ) what = 'CDC(sflight) teardown ok' detail = lv_te ).
    zcl_erpl_rev_deltadrv=>sflight_purge_demo( ).
  ENDMETHOD.

ENDCLASS.
