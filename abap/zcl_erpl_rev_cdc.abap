CLASS zcl_erpl_rev_cdc DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    "! Runs a catalogue probe and returns the first column of every row as a
    "! JSON array of strings. Used only for the ZCDC_* catalogue queries the
    "! server hands over, which return one or two name columns.
    "!
    "! A second column, when the statement selects one, is treated as a
    "! true/false flag and appended as "<name>:<flag>" -- HANA's trigger probe
    "! reports IS_VALID that way, and an invalid trigger is present in the
    "! catalogue while firing nothing, which looks healthy and captures nothing.
    CLASS-METHODS probe_names
      IMPORTING iv_sql TYPE string
      RETURNING VALUE(rv_json) TYPE string.

    "! Runs one DDL statement natively. Public so the command driver can apply
    "! a repair plan the server computed -- only the missing objects, never the
    "! whole provision DDL, which would recreate the shadow table and reset the
    "! position.
    CLASS-METHODS repair_exec
      IMPORTING iv_sql TYPE string
      RETURNING VALUE(rv_error) TYPE string.

    " Thin executor for the opt-in trigger-CDC delta tier (epic #17 / ADR-0004).
    " It makes ZERO CDC decisions: the server (Z_DUCKDB_CDC_PLAN / Z_DUCKDB_CDC_APPLY)
    " generates every piece of SQL and owns all state; this class only
    "   (a) runs the opaque DDL the server returns on the SAP DB (cl_sql_statement),
    "   (b) stages the new log rows (replicate_native = ADBC read -> DuckDB), and
    "   (c) calls the server apply, then runs the opaque prune statement.
    " The triggers + log table are customer-owned, in-namespace objects created with
    " the customer's own DDL on the customer's own table (no SAP-proprietary CDC).

    " The statements this class runs on the SAP database, complete: anything else is
    " refused. %N% stands for the names of this server's own objects. The server
    " writes them (src/cdc_dialect.cpp); a test there holds both sides together.
    CONSTANTS c_sql_sequence TYPE string VALUE
      `^CREATE SEQUENCE "%N%_SEQ" START WITH 1 INCREMENT BY 1$`.
    CONSTANTS c_sql_log TYPE string VALUE
      `^CREATE COLUMN TABLE "%N%_LOG" \((?:"[^"]+" ` &
      `(?:NVARCHAR\([0-9]+\)|VARBINARY\(5000\)|BIGINT|TIMESTAMP),?)+\)$`.
    CONSTANTS c_sql_trigger TYPE string VALUE
      `^CREATE TRIGGER "%N%_[IUD]" AFTER (?:INSERT|UPDATE|DELETE) ON "([^"]+)" ` &
      `REFERENCING (?:OLD ROW AS oldr|NEW ROW AS newr) FOR EACH ROW BEGIN `.
    " Its body; one literal holds 255 characters at most.
    CONSTANTS c_sql_body TYPE string VALUE
      `INSERT INTO "%N%_LOG" \((?:"[^"]+",?)+\) VALUES \((?::(?:oldr|newr)\."[^"]+",)+` &
      `'[IUD]',"%N%_SEQ"\.NEXTVAL,CURRENT_TIMESTAMP\); END$`.
    CONSTANTS c_sql_drop TYPE string VALUE
      `^DROP (?:TRIGGER "%N%_[IUD]"|TABLE "%N%_LOG"|SEQUENCE "%N%_SEQ")$`.
    CONSTANTS c_sql_prune TYPE string VALUE
      `^DELETE FROM "%N%_LOG" WHERE "[^"]+" <= [0-9]+$`.
    CONSTANTS c_sql_read TYPE string VALUE
      `^\(SELECT (?:(?:"[^"]+"|BINTOHEX\("[^"]+"\) AS "[^"]+"|` &
      `CAST\("[^"]+" AS INTEGER\) AS "[^"]+"|` &
      `TO_VARCHAR\("_TS", 'YYYYMMDDHH24MISS'\) AS "_TS"),?)+ ` &
      `FROM "(%N%_LOG)"\) AS LOGREAD$`.
    CONSTANTS c_sql_probe TYPE string VALUE
      `^SELECT (?:TABLE_NAME FROM SYS\.TABLES|SEQUENCE_NAME FROM SYS\.SEQUENCES|` &
      `TRIGGER_NAME, IS_VALID FROM SYS\.TRIGGERS) WHERE SCHEMA_NAME = CURRENT_SCHEMA ` &
      `AND (?:TABLE|SEQUENCE|TRIGGER)_NAME LIKE '[^']+' ESCAPE '/'$`.

    "! Is iv_sql exactly a statement of the shape iv_shape (one of C_SQL_*), about
    "! objects of the server gv_dest? ev_name is the table a trigger is for, or the
    "! log a read is from.
    CLASS-METHODS fits
      IMPORTING iv_sql    TYPE string
                iv_shape  TYPE string
      EXPORTING ev_name   TYPE string
      RETURNING VALUE(rv) TYPE abap_bool.

    TYPES: BEGIN OF ty_result,
             ins     TYPE i,
             upd     TYPE i,
             del     TYPE i,
             prune   TYPE i,
             applied TYPE abap_bool,
             error   TYPE string,
           END OF ty_result.

    "! Provision CDC for a target: fetch the plan, run the log-table + trigger DDL on
    "! the SAP DB, mark SEEDED. The DuckDB target must already be seeded (a full-load
    "! replicate) before the first run. iv_mode: DELETE_ONLY (default) | KEYS_IUD |
    "! IMAGE_IUD. FULL_IUD is the pre-rename spelling of IMAGE_IUD and is still
    "! accepted, permanently.
    CLASS-METHODS provision
      IMPORTING iv_target TYPE string
                iv_source TYPE string
                iv_keys   TYPE string
                iv_mode   TYPE string DEFAULT 'DELETE_ONLY'
                " A target that captures already is refused, because its log may hold
                " changes that no cycle fetched. True: drop them and start over; load
                " the target again afterwards.
                iv_replace TYPE abap_bool DEFAULT abap_false
      RETURNING VALUE(rv_error) TYPE string.

    "! Run one CDC cycle: stage the new log rows (seq > position), apply them in the
    "! server (coalesce -> MERGE -> advance position), then prune the SAP log.
    CLASS-METHODS run
      IMPORTING iv_target TYPE string
      RETURNING VALUE(rs) TYPE ty_result.

    "! Tear down: drop the triggers + log table + sequence; mark DISABLED.
    CLASS-METHODS teardown
      IMPORTING iv_target TYPE string
      RETURNING VALUE(rv_error) TYPE string.

    "! Run one cycle for every provisioned (SEEDED/ACTIVE) CDC target — the heartbeat
    "! entry point, called from a periodic job alongside the watermark/snapshot tiers.
    "! Returns the targets it ran.
    CLASS-METHODS run_due
      RETURNING VALUE(rt_targets) TYPE string_table.

  PRIVATE SECTION.
    "! One integer out of a flat JSON object the server produced.
    CLASS-METHODS json_int
      IMPORTING iv_json   TYPE string
                iv_key    TYPE string
      RETURNING VALUE(rv) TYPE i.

    "! Rebuild key tuples from the server's net-key JSON, in key order.
    CLASS-METHODS net_key_rows
      IMPORTING iv_json     TYPE string
                it_key_cols TYPE string_table
      EXPORTING et_rows     TYPE zcl_erpl_rev_util=>tt_keyrows.

    "! DDIC datatype per key column, so numeric keys are not quoted.
    CLASS-METHODS key_types
      IMPORTING iv_source   TYPE csequence
                it_key_cols TYPE string_table
      EXPORTING et_types    TYPE string_table.


    TYPES: BEGIN OF ty_plan,
             log_table     TYPE string,
             seq_name      TYPE string,
             op_col        TYPE string,
             seq_col       TYPE string,
             position      TYPE i,
             key_cols      TYPE string_table,
             provision_ddl TYPE string_table,
             teardown_ddl  TYPE string_table,
             read_sql      TYPE string,
             read_from     TYPE string,
             prune_sql     TYPE string,
             " KEYS_IUD needs three more things from the plan: which mode it is
             " in, what to re-read the row images from, and which keys the server
             " decided actually need re-reading.
             mode          TYPE string,
             source        TYPE string,
             netkeys_sql   TYPE string,
           END OF ty_plan.

    "! Ask the server for the plan (and drive the state transition for the action).
    CLASS-METHODS plan
      IMPORTING iv_target TYPE string
                iv_action TYPE string
                iv_source TYPE string DEFAULT ''
                iv_keys   TYPE string DEFAULT ''
                iv_mode   TYPE string DEFAULT ''
      EXPORTING es_plan   TYPE ty_plan
                ev_error  TYPE string.

    "! Apply one staged log batch in the server (Z_DUCKDB_CDC_APPLY).
    CLASS-METHODS apply
      IMPORTING iv_target  TYPE string
                iv_staging TYPE string
                iv_keys    TYPE string
                " KEYS_IUD only: the second staging table holding the row images
                " the cycle re-read from the source. Empty for the other modes.
                iv_images  TYPE string OPTIONAL
      RETURNING VALUE(rs)  TYPE ty_result.

    "! Run one opaque SQL string on the SAP DB. iv_ddl=true -> execute_ddl (CREATE/
    "! DROP), false -> execute_update (the prune DELETE).
    CLASS-METHODS exec_native
      IMPORTING iv_sql   TYPE string
                iv_ddl   TYPE abap_bool DEFAULT abap_true
      RETURNING VALUE(rv_error) TYPE string.

    "! What the names of the server's objects start with, as CdcStem in
    "! src/cdc_dialect.cpp.
    CLASS-METHODS stem RETURNING VALUE(rv) TYPE string.

    CLASS-METHODS to_int IMPORTING iv TYPE string RETURNING VALUE(rv) TYPE i.
ENDCLASS.


CLASS zcl_erpl_rev_cdc IMPLEMENTATION.

  METHOD plan.
    DATA lv_plan TYPE string.
    DATA lv_err  TYPE string.
    DATA lv_msg  TYPE c LENGTH 255.
    CLEAR: es_plan, ev_error.
    CALL FUNCTION 'Z_DUCKDB_CDC_PLAN' DESTINATION zcl_erpl_rev_util=>gv_dest
      EXPORTING iv_target   = iv_target
                iv_source   = iv_source
                iv_keys     = iv_keys
                iv_mode     = iv_mode
                iv_action   = iv_action
      IMPORTING ev_plan     = lv_plan
                ev_error    = lv_err
      EXCEPTIONS system_failure        = 1 MESSAGE lv_msg
                 communication_failure = 2 MESSAGE lv_msg
                 OTHERS                = 3.
    IF sy-subrc <> 0.
      ev_error = |RFC subrc={ sy-subrc } { lv_msg }|.
      RETURN.
    ENDIF.
    IF lv_err IS NOT INITIAL.
      ev_error = lv_err.
      RETURN.
    ENDIF.
    IF lv_plan IS NOT INITIAL.
      /ui2/cl_json=>deserialize( EXPORTING json = lv_plan CHANGING data = es_plan ).
    ENDIF.
  ENDMETHOD.

  METHOD apply.
    DATA: lv_ins TYPE string, lv_upd TYPE string, lv_del TYPE string,
          lv_pru TYPE string, lv_app TYPE string.

    " A KEYS_IUD cycle carries a second staging table of re-read row images.
    " Routed through the planning FM only as a fallback: see below.
    IF abap_false = abap_true.
      DATA lv_plan TYPE string.
      DATA lv_perr TYPE string.
      DATA lv_msg2 TYPE c LENGTH 255.
      CALL FUNCTION 'Z_DUCKDB_PLAN' DESTINATION zcl_erpl_rev_util=>gv_dest
        EXPORTING iv_action = 'CDC_APPLY'
                  iv_target = iv_target
                  iv_params = |\{"staging":"{ iv_staging }","keys":"{ iv_keys }",| &&
                              |"images":"{ iv_images }"\}|
        IMPORTING ev_plan   = lv_plan
                  ev_error  = lv_perr
        EXCEPTIONS system_failure        = 1 MESSAGE lv_msg2
                   communication_failure = 2 MESSAGE lv_msg2
                   OTHERS                = 3.
      IF sy-subrc <> 0.
        rs-error = |RFC subrc={ sy-subrc } { lv_msg2 }|.
        RETURN.
      ENDIF.
      IF lv_perr IS NOT INITIAL.
        rs-error = lv_perr.
        RETURN.
      ENDIF.
      rs-ins     = json_int( iv_json = lv_plan iv_key = 'ins' ).
      rs-upd     = json_int( iv_json = lv_plan iv_key = 'upd' ).
      rs-del     = json_int( iv_json = lv_plan iv_key = 'del' ).
      rs-prune   = json_int( iv_json = lv_plan iv_key = 'prune' ).
      rs-applied = xsdbool( lv_plan CS '"applied":true' ).
      RETURN.
    ENDIF.

    DATA lv_msg TYPE c LENGTH 255.
    CALL FUNCTION 'Z_DUCKDB_CDC_APPLY' DESTINATION zcl_erpl_rev_util=>gv_dest
      EXPORTING iv_target  = iv_target
                iv_staging = iv_staging
                iv_keys    = iv_keys
                " Empty for DELETE_ONLY and IMAGE_IUD; the re-read images table
                " for a KEYS_IUD cycle. Optional, so a caller generated before
                " this parameter existed still binds.
                iv_images  = iv_images
      IMPORTING ev_ins     = lv_ins
                ev_upd     = lv_upd
                ev_del     = lv_del
                ev_prune   = lv_pru
                ev_applied = lv_app
                ev_error   = rs-error
      EXCEPTIONS system_failure        = 1 MESSAGE lv_msg
                 communication_failure = 2 MESSAGE lv_msg
                 OTHERS                = 3.
    IF sy-subrc <> 0.
      rs-error = |RFC subrc={ sy-subrc } { lv_msg }|.
      RETURN.
    ENDIF.
    rs-ins     = to_int( lv_ins ).
    rs-upd     = to_int( lv_upd ).
    rs-del     = to_int( lv_del ).
    rs-prune   = to_int( lv_pru ).
    rs-applied = xsdbool( lv_app = 'X' ).
  ENDMETHOD.

  METHOD probe_names.
    TYPES: BEGIN OF ty_row,
             c1 TYPE string,
             c2 TYPE string,
           END OF ty_row.
    DATA lt TYPE STANDARD TABLE OF ty_row WITH EMPTY KEY.
    DATA lo_res TYPE REF TO cl_sql_result_set.

    IF fits( iv_sql = iv_sql iv_shape = c_sql_probe ) = abap_false.
      RETURN.                  " as a probe that cannot run, see below
    ENDIF.

    rv_json = `[]`.
    TRY.
        lo_res = NEW cl_sql_statement( )->execute_query( iv_sql ).
        DATA(lt_md) = lo_res->get_metadata( ).
        DATA(lv_cols) = lines( lt_md ).
        GET REFERENCE OF lt INTO DATA(lr).
        IF lv_cols = 1.
          " One column: bind a one-field structure, or ADBC rejects the shape.
          TYPES: BEGIN OF ty_one, c1 TYPE string, END OF ty_one.
          DATA lt1 TYPE STANDARD TABLE OF ty_one WITH EMPTY KEY.
          GET REFERENCE OF lt1 INTO DATA(lr1).
          lo_res->set_param_table( lr1 ).
          lo_res->next_package( ).
          lo_res->close( ).
          LOOP AT lt1 INTO DATA(ls1).
            IF rv_json = `[]`. rv_json = `[`. ELSE. rv_json = rv_json && `,`. ENDIF.
            rv_json = rv_json && `"` && ls1-c1 && `"`.
          ENDLOOP.
          IF rv_json <> `[]`. rv_json = rv_json && `]`. ENDIF.
        ELSE.
          lo_res->set_param_table( lr ).
          lo_res->next_package( ).
          lo_res->close( ).
          LOOP AT lt INTO DATA(ls).
            IF rv_json = `[]`. rv_json = `[`. ELSE. rv_json = rv_json && `,`. ENDIF.
            rv_json = rv_json && `"` && ls-c1 && `:` && ls-c2 && `"`.
          ENDLOOP.
          IF rv_json <> `[]`. rv_json = rv_json && `]`. ENDIF.
        ENDIF.
      CATCH cx_root.
        " A probe that cannot run is not an empty catalogue. Returning [] would
        " read as "every object is missing" and mark a healthy target
        " INCONSISTENT, so say nothing rather than something false.
        rv_json = ``.
    ENDTRY.
  ENDMETHOD.

  METHOD repair_exec.
    rv_error = zcl_erpl_rev_util=>check_server( ).
    IF rv_error IS NOT INITIAL. RETURN. ENDIF.
    rv_error = exec_native( iv_sql = iv_sql iv_ddl = abap_true ).
  ENDMETHOD.

  METHOD stem.
    rv = COND string( WHEN zcl_erpl_rev_util=>gv_dest = zcl_erpl_rev_util=>c_dest THEN `ZCDC_`
                      ELSE |ZCD_{ zcl_erpl_rev_util=>gv_dest }__| ).
  ENDMETHOD.

  METHOD fits.
    CLEAR ev_name.
    " One line, because ^ and $ of a REGEX stand for the ends of each line.
    IF iv_sql CA cl_abap_char_utilities=>cr_lf OR iv_sql CS `%N%`. RETURN. ENDIF.
    " The names become %N%... in the statement as well, not the other way round: a
    " destination may hold characters that mean something in a pattern. REGEX and
    " not PCRE, which needs 7.55.
    DATA(lv_sql) = replace( val = iv_sql sub = `"` && stem( ) with = `"%N%` occ = 0 ).
    DATA(lv_pat) = replace( val = iv_shape sub = `%N%` with = `%N%[A-Z0-9_]+` occ = 0 ).
    FIND REGEX lv_pat IN lv_sql SUBMATCHES ev_name.
    rv = xsdbool( sy-subrc = 0 ).
    ev_name = replace( val = ev_name sub = `%N%` with = stem( ) ).
  ENDMETHOD.

  METHOD exec_native.
    " The text comes from outside SAP and runs as the database user, for whom no
    " right of the SAP user counts. So only the statements of this tier run.
    DATA lv_source TYPE string.
    DATA(lv_ok) = abap_false.
    IF iv_ddl = abap_false.
      lv_ok = fits( iv_sql = iv_sql iv_shape = c_sql_prune ).
    ELSEIF fits( EXPORTING iv_sql = iv_sql iv_shape = c_sql_trigger && c_sql_body
                 IMPORTING ev_name = lv_source ) = abap_true.
      rv_error = zcl_erpl_rev_util=>check_source( lv_source ).
      IF rv_error IS NOT INITIAL. RETURN. ENDIF.
      lv_ok = abap_true.
    ELSE.
      lv_ok = xsdbool( fits( iv_sql = iv_sql iv_shape = c_sql_sequence ) = abap_true
                    OR fits( iv_sql = iv_sql iv_shape = c_sql_log ) = abap_true
                    OR fits( iv_sql = iv_sql iv_shape = c_sql_drop ) = abap_true ).
    ENDIF.
    IF lv_ok = abap_false.
      rv_error = |not a statement of the trigger tier, so it was not run: { iv_sql }|.
      RETURN.
    ENDIF.
    TRY.
        IF iv_ddl = abap_true.
          NEW cl_sql_statement( )->execute_ddl( iv_sql ).
        ELSE.
          NEW cl_sql_statement( )->execute_update( iv_sql ).
        ENDIF.
      CATCH cx_root INTO DATA(lx).
        rv_error = lx->get_text( ).
    ENDTRY.
  ENDMETHOD.

  METHOD provision.
    rv_error = zcl_erpl_rev_util=>check_server( ).
    IF rv_error IS NOT INITIAL. RETURN. ENDIF.
    " Safety gate (ADR-0004): triggers can only go on a TRANSPARENT table. Pool/cluster
    " tables, views and activation-request (ADSO) objects are not trigger-trackable —
    " refuse with guidance to use SNAPSHOT instead, rather than failing obscurely.
    DATA lv_src TYPE tabname.
    lv_src = to_upper( iv_source ).
    rv_error = zcl_erpl_rev_util=>check_source( iv_source ).
    IF rv_error IS NOT INITIAL. RETURN. ENDIF.
    SELECT SINGLE tabclass FROM dd02l INTO @DATA(lv_class) WHERE tabname = @lv_src.
    " A CDS view has no entry in DD02L, so the check below never sees one.
    IF lv_class <> 'TRANSP' AND zcl_erpl_rev_util=>is_cds( lv_src ) = abap_true.
      rv_error = |{ lv_src } is a CDS view; triggers need a table and would log every | &&
                 |row of it. Use SNAPSHOT or WATERMARK.|.
      RETURN.
    ENDIF.
    IF lv_class IS NOT INITIAL AND lv_class <> 'TRANSP'.
      rv_error = |CDC: source { iv_source } is { lv_class }; trigger-CDC needs a | &&
                 |transparent table (pool/cluster/view/ADSO are not trigger-trackable — | &&
                 |use the SNAPSHOT delta method instead)|.
      RETURN.
    ENDIF.

    DATA ls TYPE ty_plan.
    plan( EXPORTING iv_target = iv_target iv_action = 'PROVISION'
                    iv_source = iv_source iv_keys = iv_keys iv_mode = iv_mode
          IMPORTING es_plan = ls ev_error = rv_error ).
    IF iv_replace = abap_true AND rv_error CS 'already captures'.
      " The old objects go first: the source or the mode may have changed.
      plan( EXPORTING iv_target = iv_target iv_action = 'DISABLE'
            IMPORTING es_plan = ls ev_error = rv_error ).
      IF rv_error IS NOT INITIAL. RETURN. ENDIF.
      LOOP AT ls-teardown_ddl INTO DATA(lv_old).
        exec_native( iv_sql = lv_old iv_ddl = abap_true ).
      ENDLOOP.
      CLEAR ls.
      plan( EXPORTING iv_target = iv_target iv_action = 'PROVISION'
                      iv_source = iv_source iv_keys = iv_keys iv_mode = iv_mode
            IMPORTING es_plan = ls ev_error = rv_error ).
    ENDIF.
    IF rv_error IS NOT INITIAL. RETURN. ENDIF.
    " Drop any leftover objects from a prior run first (best-effort) so provisioning
    " is idempotent even when the server's DuckDB state was reset but the SAP-side
    " trigger/log objects still exist. The trigger is dropped first (teardown order).
    LOOP AT ls-teardown_ddl INTO DATA(lv_drop).
      exec_native( iv_sql = lv_drop iv_ddl = abap_true ).
    ENDLOOP.
    LOOP AT ls-provision_ddl INTO DATA(lv_ddl).
      rv_error = exec_native( iv_sql = lv_ddl iv_ddl = abap_true ).
      IF rv_error IS NOT INITIAL. RETURN. ENDIF.
    ENDLOOP.
    " triggers + log are live and the log starts empty -> mark SEEDED (position 0).
    plan( EXPORTING iv_target = iv_target iv_action = 'SEED' IMPORTING ev_error = rv_error ).
  ENDMETHOD.

  METHOD run.
    rs-error = zcl_erpl_rev_util=>check_server( ).
    IF rs-error IS NOT INITIAL. RETURN. ENDIF.
    DATA ls TYPE ty_plan.
    plan( EXPORTING iv_target = iv_target iv_action = 'CYCLE'
          IMPORTING es_plan = ls ev_error = rs-error ).
    IF rs-error IS NOT INITIAL. RETURN. ENDIF.

    " The log holds keys, or whole rows, of the source: reading it needs the right
    " on the source. That the plan names the source of this log is checked by the
    " log's name, which is made from the source's.
    rs-error = zcl_erpl_rev_util=>check_source( ls-source ).
    IF rs-error IS NOT INITIAL. RETURN. ENDIF.
    DATA lv_log TYPE string.
    IF fits( EXPORTING iv_sql = ls-read_from iv_shape = c_sql_read
             IMPORTING ev_name = lv_log ) = abap_false
       OR lv_log <> stem( ) && replace( val = to_upper( ls-source ) regex = `[^A-Z0-9]`
                                        with = `_` occ = 0 ) && `_LOG`.
      rs-error = |not the change log of { ls-source }, so it was not read: { ls-read_from }|.
      RETURN.
    ENDIF.

    " Stage the new log rows (seq > current position) into a DuckDB staging table
    " via the ADBC native read — the server then coalesces + applies them.
    DATA(lv_stg) = |{ iv_target }__cdclog|.
    DATA(lr) = zcl_erpl_rev_util=>replicate_native(
      iv_from   = ls-read_from
      iv_target = lv_stg
      iv_own_log = abap_true
      iv_where  = |"{ ls-seq_col }" > { ls-position }| ).
    IF lr-error IS NOT INITIAL. rs-error = lr-error. RETURN. ENDIF.

    DATA(lv_keys) = concat_lines_of( table = ls-key_cols sep = `,` ).

    " KEYS_IUD: the shadow log carries key + op + sequence only, so the row VALUES
    " have to be re-read from the source. That is the whole point of the mode --
    " the trigger a customer's transactions pay for stays small, instead of writing
    " a full row image on every change to a wide hot table.
    "
    " The server decides WHICH keys need re-reading (netkeys_sql coalesces the
    " batch to a net op per key and returns only the net inserts and updates); ABAP
    " re-reads them and stages the images. Deletes are NOT re-read: the row is
    " gone, and the log is the only remaining evidence it existed.
    DATA lv_img TYPE string.
    IF ls-mode = 'KEYS_IUD' AND ls-netkeys_sql IS NOT INITIAL.
      " %STG% is the staging table THIS cycle just loaded -- substituted here
      " like %POS% and %CONF%, because the server names SAP-side objects and
      " the DuckDB staging name is not one of them.
      DATA(lv_nk) = replace( val = ls-netkeys_sql sub = `%STG%` with = lv_stg occ = 0 ).
      DATA(lk) = zcl_erpl_rev_util=>query( lv_nk ).
      IF lk-error IS NOT INITIAL. rs-error = lk-error. RETURN. ENDIF.

      IF lk-row_count > 0.
        lv_img = |{ iv_target }__cdcimg|.

        " Rebuild the key tuples from the server's answer, then let the shared
        " predicate builder turn them into a WHERE -- the same one the
        " change-document re-read uses, so a composite key works and a large key
        " set is chunked rather than exceeding the parser.
        DATA lt_rows TYPE zcl_erpl_rev_util=>tt_keyrows.
        net_key_rows( EXPORTING iv_json = lk-rows it_key_cols = ls-key_cols
                      IMPORTING et_rows = lt_rows ).

        DATA lt_types TYPE string_table.
        key_types( EXPORTING iv_source = ls-source it_key_cols = ls-key_cols
                   IMPORTING et_types = lt_types ).

        " The CLIENT column is dropped from the predicate, and from every
        " tuple with it.
        "
        " Open SQL refuses to be told the client: "the client field MANDT
        " cannot be specified in the WHERE condition, client handling is
        " performed by the compiler". The shadow log records it because the
        " trigger sees a real row, and it is a genuine part of the key -- so it
        " travels all the way here and then has to be left out of the one place
        " that cannot accept it. Which is why every client-dependent table --
        " that is, very nearly all of them -- could not be re-read at all.
        "
        " Dropped by TYPE, not by name: the client column is CLNT whatever the
        " table happens to call it.
        DATA lt_wcols TYPE string_table.
        DATA lt_wtypes TYPE string_table.
        DATA lt_wrows TYPE zcl_erpl_rev_util=>tt_keyrows.
        LOOP AT ls-key_cols INTO DATA(lv_kc).
          DATA(lv_ix) = sy-tabix.
          IF VALUE string( lt_types[ lv_ix ] OPTIONAL ) = 'CLNT'. CONTINUE. ENDIF.
          APPEND lv_kc TO lt_wcols.
          APPEND VALUE string( lt_types[ lv_ix ] OPTIONAL ) TO lt_wtypes.
        ENDLOOP.
        LOOP AT lt_rows INTO DATA(lt_full).
          DATA lt_kept TYPE string_table.
          CLEAR lt_kept.
          LOOP AT ls-key_cols INTO DATA(lv_kc2).
            DATA(lv_ix2) = sy-tabix.
            IF VALUE string( lt_types[ lv_ix2 ] OPTIONAL ) = 'CLNT'. CONTINUE. ENDIF.
            APPEND VALUE string( lt_full[ lv_ix2 ] OPTIONAL ) TO lt_kept.
          ENDLOOP.
          APPEND lt_kept TO lt_wrows.
        ENDLOOP.

        DATA(lv_where) = zcl_erpl_rev_util=>key_in_predicate(
          it_key_cols  = lt_wcols
          it_key_types = lt_wtypes
          it_rows      = lt_wrows ).

        " iv_drift_target: the schema-drift watchdog must diff DDIC against the
        " REAL target, not against __cdcimg. Without it the watchdog compared
        " the source to a throwaway table `replicate` had just recreated from
        " that same DDIC list -- so it was always clean, every ALTER landed on
        " the images, a new source column never reached the target, and a
        " dropped or retyped one never BLOCKed. It merely left dcols, and the
        " keys-mode apply is delete-then-insert, so that column was NULLed for
        " every changed key, silently. This is the same defect already fixed
        " once on the watermark path; it was simply never carried across.
        DATA(li) = zcl_erpl_rev_util=>replicate(
          iv_tab      = ls-source
          iv_target   = lv_img
          iv_mode     = 'INSERT'
          iv_truncate = abap_true
          iv_where    = lv_where
          iv_record   = abap_false
          iv_allow_empty = abap_true      " a stage
          iv_drift_target = iv_target ).
        IF li-error IS NOT INITIAL. rs-error = li-error. RETURN. ENDIF.
      ENDIF.
    ENDIF.

    rs = apply( iv_target = iv_target iv_staging = lv_stg iv_keys = lv_keys
                iv_images = lv_img ).
    IF rs-error IS NOT INITIAL. RETURN. ENDIF.

    " Prune the SAP log up to the server-confirmed position (watermark-driven, never
    " destructive-on-read). Only when something was actually applied.
    IF rs-applied = abap_true.
      DATA(lv_prune) = replace( val = ls-prune_sql sub = `%CONF%` with = |{ rs-prune }| occ = 0 ).
      rs-error = exec_native( iv_sql = lv_prune iv_ddl = abap_false ).
    ENDIF.
  ENDMETHOD.

  METHOD teardown.
    rv_error = zcl_erpl_rev_util=>check_server( ).
    IF rv_error IS NOT INITIAL. RETURN. ENDIF.
    DATA ls TYPE ty_plan.
    plan( EXPORTING iv_target = iv_target iv_action = 'DISABLE'
          IMPORTING es_plan = ls ev_error = rv_error ).
    IF rv_error IS NOT INITIAL. RETURN. ENDIF.
    " Best-effort: drop everything, keep the first error (so a missing object doesn't
    " abort the rest of the cleanup).
    LOOP AT ls-teardown_ddl INTO DATA(lv_ddl).
      DATA(lv_e) = exec_native( iv_sql = lv_ddl iv_ddl = abap_true ).
      IF lv_e IS NOT INITIAL AND rv_error IS INITIAL. rv_error = lv_e. ENDIF.
    ENDLOOP.
  ENDMETHOD.

  METHOD run_due.
    DATA(ls) = zcl_erpl_rev_util=>query(
      |SELECT target FROM _erpl_rev_cdc WHERE status IN ('SEEDED','ACTIVE')| ).
    IF ls-error IS NOT INITIAL OR ls-row_count = 0. RETURN. ENDIF.
    TYPES: BEGIN OF ty_t, target TYPE string, END OF ty_t.
    DATA lt TYPE STANDARD TABLE OF ty_t WITH EMPTY KEY.
    /ui2/cl_json=>deserialize( EXPORTING json = ls-rows CHANGING data = lt ).
    LOOP AT lt INTO DATA(ls_t).
      run( ls_t-target ).
      APPEND ls_t-target TO rt_targets.
    ENDLOOP.
  ENDMETHOD.

  METHOD to_int.
    IF iv CO ` 0123456789-`. rv = CONV i( iv ). ENDIF.
  ENDMETHOD.


  METHOD net_key_rows.
    " The server returns the net insert/update keys as JSON rows. Turn them back
    " into key tuples in KEY ORDER, which is what the predicate builder expects --
    " the order is what makes a composite tuple line up with its columns.
    CLEAR et_rows.
    DATA lt_generic TYPE STANDARD TABLE OF string WITH EMPTY KEY.
    SPLIT iv_json AT '},' INTO TABLE lt_generic.
    LOOP AT lt_generic INTO DATA(lv_obj).
      DATA lt_tuple TYPE string_table.
      CLEAR lt_tuple.
      LOOP AT it_key_cols INTO DATA(lv_col).
        DATA lv_val TYPE string.
        CLEAR lv_val.
        " IGNORING CASE because the CASE of the JSON key is not ours to predict. The
        " staging table is created by replicate_native from the HANA log, whose
        " columns are upper case, and DuckDB reports a column by the name it
        " stores -- so the rows come back as {"MANDT":...} however the server
        " spelled the SELECT list. Lower-casing the column and matching
        "mandt" found nothing, every tuple parsed empty, and the predicate
        " builder turned that into `1 = 0`: the re-read selected no rows, so
        " every net insert and update looked like a row that had vanished from
        " the source and was DELETED from the target instead of applied.
        "
        " Built by concatenation, not as a string template: inside |...| the
        " braces are expression delimiters, and a regex character class that
        " needs a literal '}' cannot be expressed there without escaping every
        " one of them.
        DATA(lv_pat) = `"` && lv_col && `"\s*:\s*"?([^",` && `}` && `]*)"?`.
        FIND REGEX lv_pat IN lv_obj IGNORING CASE SUBMATCHES lv_val.
        APPEND lv_val TO lt_tuple.
      ENDLOOP.
      " Skip a fragment that yielded nothing for EVERY key part: a trailing
      " separator, not a key.
      "
      " The guard used to also require lines( lt_tuple ) = 1, so it fired only
      " for a single-column key. A COMPOSITE key turned the trailing fragment
      " into a tuple of N empty strings, which the predicate builder rendered
      " as client = '' AND bukrs = '' AND ... -- and HANA refuses an empty
      " character literal outright, so the re-read failed and with it every
      " KEYS_IUD cycle on a multi-column key.
      DATA(lv_any) = abap_false.
      LOOP AT lt_tuple INTO DATA(lv_part).
        IF lv_part IS NOT INITIAL. lv_any = abap_true. EXIT. ENDIF.
      ENDLOOP.
      IF lv_any = abap_false.
        CONTINUE.
      ENDIF.
      APPEND lt_tuple TO et_rows.
    ENDLOOP.
  ENDMETHOD.

  METHOD key_types.
    " DDIC types for the key columns, so a numeric key is written unquoted. A
    " quoted numeric compares as text and matches nothing -- silently.
    CLEAR et_types.
    DATA(ld) = zcl_erpl_rev_util=>describe_table( iv_tab = iv_source iv_target = 'x' ).
    LOOP AT it_key_cols INTO DATA(lv_col).
      DATA(lv_up) = to_upper( lv_col ).
      DATA(lv_ty) = `CHAR`.
      LOOP AT ld-fields INTO DATA(lf) WHERE name = lv_up.
        lv_ty = lf-datatype.
      ENDLOOP.
      APPEND lv_ty TO et_types.
    ENDLOOP.
  ENDMETHOD.


  METHOD json_int.
    DATA lv_val TYPE string.
    DATA(lv_pat) = `"` && iv_key && `"\s*:\s*(-?[0-9]+)`.
    FIND REGEX lv_pat IN iv_json SUBMATCHES lv_val.
    IF sy-subrc = 0.
      rv = lv_val.
    ENDIF.
  ENDMETHOD.

ENDCLASS.
