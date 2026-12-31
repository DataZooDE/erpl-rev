CLASS zcl_erpl_rev_cdstest DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
  PRIVATE SECTION.
    DATA: mv_pass TYPE i, mv_fail TYPE i, mo TYPE REF TO if_oo_adt_classrun_out.
    METHODS ok IMPORTING cond TYPE abap_bool what TYPE string detail TYPE string DEFAULT ''.
    METHODS join_view.
    METHODS purge_join_rows.
    METHODS cnt IMPORTING iv_sql TYPE string RETURNING VALUE(rv) TYPE i.
ENDCLASS.

CLASS zcl_erpl_rev_cdstest IMPLEMENTATION.
  METHOD ok.
    IF cond = abap_true. mv_pass = mv_pass + 1.
    ELSE. mv_fail = mv_fail + 1. mo->write( |FAIL { what }: { detail }| ). ENDIF.
  ENDMETHOD.

  METHOD cnt.
    rv = zcl_erpl_rev_delta=>scalar( iv_sql ).
  ENDMETHOD.

  METHOD purge_join_rows.
    " Connection 9999 is this test's own; no row of SAP's demo data is touched.
    DELETE FROM sflight WHERE carrid = 'LH' AND connid = '9999'.
    DELETE FROM spfli WHERE carrid = 'LH' AND connid = '9999'.
    COMMIT WORK AND WAIT.
  ENDMETHOD.

  METHOD join_view.
    " A view with a join and a condition: only flights whose connection starts in
    " Germany. Every way of loading reads the view, so no other row may arrive.
    purge_join_rows( ).
    INSERT spfli FROM @( VALUE #( carrid = 'LH' connid = '9999' countryfr = 'DE' ) ).
    DATA lt_f TYPE STANDARD TABLE OF sflight WITH EMPTY KEY.
    lt_f = VALUE #( ( carrid = 'LH' connid = '9999' fldate = '19900101' )
                    ( carrid = 'LH' connid = '9999' fldate = '19900102' ) ).
    INSERT sflight FROM TABLE @lt_f.
    COMMIT WORK AND WAIT.

    " The expected counts come from a join of our own, not from the view.
    SELECT COUNT(*) FROM sflight AS f INNER JOIN spfli AS c
        ON c~carrid = f~carrid AND c~connid = f~connid
      WHERE c~countryfr = 'DE' INTO @DATA(lv_de).
    SELECT COUNT(*) FROM sflight INTO @DATA(lv_all).
    ok( cond = xsdbool( lv_de >= 2 AND lv_de < lv_all )
        what = 'join: the condition leaves some flights out' detail = |de={ lv_de } all={ lv_all }| ).

    LOOP AT VALUE string_table( ( `cds_de` ) ( `cds_de_par` ) ( `cds_de_wm` ) ) INTO DATA(lv_t).
      zcl_erpl_rev_util=>query( |DELETE FROM _erpl_rev_delta_state WHERE target='{ lv_t }'| ).
      zcl_erpl_rev_util=>query( |DROP TABLE IF EXISTS { lv_t }| ).
    ENDLOOP.

    " (a) SNAPSHOT, serial. Added plus updated is what left SAP for the target.
    zcl_erpl_rev_delta=>register( VALUE #(
      target = 'cds_de' method = 'SNAPSHOT' source_from = 'ZERPL_C_FLIGHTS_DE'
      keys = 'CARRID,CONNID,FLDATE' cadence = 'manual' ) ).
    DATA(r) = zcl_erpl_rev_delta=>run( 'cds_de' ).
    ok( cond = xsdbool( r-error IS INITIAL AND r-ins + r-upd = lv_de )
        what = 'join: snapshot reads exactly the rows of the join'
        detail = |{ r-error } ins={ r-ins } upd={ r-upd } sap={ lv_de }| ).
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM cds_de WHERE countryfr<>'DE'| ) = 0 )
        what = 'join: no row of another country in the target' ).

    " (b) two jobs. A snapshot falls back to a serial read without saying so,
    " so the parallel load of the view is also called on its own.
    DATA(p) = zcl_erpl_rev_util=>replicate_parallel(
      iv_tab = 'ZERPL_C_FLIGHTS_DE' iv_target = 'cds_de_par' iv_part_col = 'CONNID' iv_jobs = 2 ).
    ok( cond = xsdbool( p-error IS INITIAL AND p-rows_affected = lv_de )
        what = 'join: the parallel load of the view'
        detail = |{ p-error } rows={ p-rows_affected } sap={ lv_de }| ).
    zcl_erpl_rev_delta=>register( VALUE #(
      target = 'cds_de' method = 'SNAPSHOT' source_from = 'ZERPL_C_FLIGHTS_DE'
      keys = 'CARRID,CONNID,FLDATE' cadence = 'manual'
      extra = '{"jobs":2,"part_col":"CONNID"}' ) ).
    r = zcl_erpl_rev_delta=>run( 'cds_de' ).
    ok( cond = xsdbool( r-error IS INITIAL AND r-ins + r-upd = lv_de
                        AND cnt( |SELECT count(*) AS c FROM cds_de WHERE countryfr<>'DE'| ) = 0 )
        what = 'join: snapshot with two jobs' detail = |{ r-error } ins={ r-ins } upd={ r-upd }| ).

    " (c) WATERMARK on the flight date. A DATE watermark never reads today.
    SELECT COUNT(*) FROM sflight AS f INNER JOIN spfli AS c
        ON c~carrid = f~carrid AND c~connid = f~connid
      WHERE c~countryfr = 'DE' AND f~fldate < @sy-datum INTO @DATA(lv_past).
    zcl_erpl_rev_delta=>register( VALUE #(
      target = 'cds_de_wm' method = 'WATERMARK' source_from = 'ZERPL_C_FLIGHTS_DE'
      keys = 'CARRID,CONNID,FLDATE' chg_col = 'FLDATE' wm_kind = 'DATE' cadence = 'manual' ) ).
    r = zcl_erpl_rev_delta=>run( 'cds_de_wm' ).
    ok( cond = xsdbool( r-error IS INITIAL AND r-rows = lv_past
                        AND cnt( |SELECT count(*) AS c FROM cds_de_wm WHERE countryfr<>'DE'| ) = 0 )
        what = 'join: watermark reads the view' detail = |{ r-error } rows={ r-rows } sap={ lv_past }| ).

    " (d) validate, both sides cell by cell.
    zcl_erpl_rev_clidrv=>execute( EXPORTING iv_verb = 'validate'
                                            iv_params = '{"target":"cds_de","mode":"full"}'
                                  IMPORTING ev_result = DATA(lv_res) ev_error = DATA(lv_err) ).
    ok( cond = xsdbool( lv_err IS INITIAL AND lv_res CS '"verdict":"PASSED"' )
        what = 'join: validate passes' detail = |{ lv_err }{ lv_res }| ).

    " The text of the view that was read is kept: one row, the text as it stands.
    ok( cond = xsdbool( cnt( |SELECT count(*) AS c FROM _erpl_rev_source_def | &&
                             |WHERE source='ZERPL_C_FLIGHTS_DE' AND contains(definition,'countryfr')| ) = 1 )
        what = 'join: the text of the view is kept' ).

    " (e) the connection moves to another country: its flights disappear. The
    " snapshot sees that by itself, the watermark needs a full reload.
    UPDATE spfli SET countryfr = 'US' WHERE carrid = 'LH' AND connid = '9999'.
    COMMIT WORK AND WAIT.
    r = zcl_erpl_rev_delta=>run( 'cds_de' ).
    ok( cond = xsdbool( r-error IS INITIAL AND r-del = 2
                        AND cnt( |SELECT count(*) AS c FROM cds_de WHERE connid='9999'| ) = 0 )
        what = 'join: the flights left the snapshot target' detail = |{ r-error } del={ r-del }| ).
    r = zcl_erpl_rev_delta=>run( iv_target = 'cds_de_wm' iv_load_type = 'F' ).
    ok( cond = xsdbool( r-error IS INITIAL
                        AND cnt( |SELECT count(*) AS c FROM cds_de_wm WHERE connid='9999'| ) = 0 )
        what = 'join: the flights left the watermark target after a full reload' detail = r-error ).

    purge_join_rows( ).
    LOOP AT VALUE string_table( ( `cds_de` ) ( `cds_de_par` ) ( `cds_de_wm` ) ) INTO lv_t.
      zcl_erpl_rev_util=>query( |DELETE FROM _erpl_rev_delta_state WHERE target='{ lv_t }'| ).
      zcl_erpl_rev_util=>query( |DROP TABLE IF EXISTS { lv_t }| ).
    ENDLOOP.
  ENDMETHOD.

  METHOD if_oo_adt_classrun~main.
    mo = out.
    " Replicate a CDS VIEW ENTITY (ZERPL_C_FLIGHTS over SFLIGHT) through the normal
    " path. DDIF_FIELDINFO_GET resolves the CDS with correct datatypes + key flags;
    " the only CDS-specific handling is filtering the synthetic .NODE pseudo-field.
    TRY.
        " (1) describe: scalar columns only (NODE filtered), keys auto-detected.
        DATA(d) = zcl_erpl_rev_util=>describe_table( iv_tab = 'ZERPL_C_FLIGHTS' iv_target = 'cds_flights' ).
        DATA(lv_hasnode) = abap_false.
        LOOP AT d-fields INTO DATA(f) WHERE name CP '.*' OR duckdb_type = 'NODE'.
          lv_hasnode = abap_true.
        ENDLOOP.
        ok( cond = xsdbool( d-error IS INITIAL AND lines( d-fields ) = 7 AND lv_hasnode = abap_false )
            what = 'describe_no_node' detail = |fields={ lines( d-fields ) } node={ lv_hasnode } err=[{ d-error }]| ).
        ok( cond = xsdbool( d-keys = 'CARRID,CONNID,FLDATE' )
            what = 'keys_auto_detected' detail = |keys=[{ d-keys }]| ).

        " (2) serial replicate -> DuckDB, full count parity vs the CDS.
        SELECT COUNT(*) FROM zerpl_c_flights INTO @DATA(lv_sap).
        DATA(r) = zcl_erpl_rev_util=>replicate(
          iv_tab = 'ZERPL_C_FLIGHTS' iv_target = 'cds_flights' iv_init = 'SET threads TO 1;' ).
        DATA(qc) = zcl_erpl_rev_util=>query( |SELECT count(*) AS c FROM cds_flights| ).
        ok( cond = xsdbool( r-error IS INITIAL AND r-rows_affected = lv_sap AND qc-rows CS |"c":{ lv_sap }| )
            what = 'replicate_count_parity' detail = |err=[{ r-error }] rep={ r-rows_affected } sap={ lv_sap } duck={ qc-rows }| ).

        " (3) value parity: an integer aggregate must match exactly on both sides.
        SELECT SUM( seatsocc ) FROM zerpl_c_flights INTO @DATA(lv_sum).
        DATA(qs) = zcl_erpl_rev_util=>query( |SELECT sum(seatsocc) AS s FROM cds_flights| ).
        ok( cond = xsdbool( qs-rows CS |"s":{ lv_sum }| )
            what = 'value_parity_sum_seatsocc' detail = |sap={ lv_sum } duck={ qs-rows }| ).

        " (4) CDS -> external target (parquet) via stage-then-publish.
        DATA(p) = zcl_erpl_rev_util=>publish(
          iv_source = 'cds_flights' iv_kind = 'PARQUET' iv_dest = '/tmp/erpl_cds.parquet' ).
        DATA(cp) = zcl_erpl_rev_util=>query(
          |SELECT count(*) AS c FROM read_parquet('/tmp/erpl_cds.parquet')| ).
        ok( cond = xsdbool( p-error IS INITIAL AND cp-rows CS |"c":{ lv_sap }| )
            what = 'cds_to_parquet' detail = |perr=[{ p-error }] cnt={ cp-rows }| ).

        " (5) CDS WITH PARAMETERS: replicate a parameterized view, parity for p_carrid=LH.
        SELECT COUNT(*) FROM zerpl_cp_flights( p_carrid = 'LH' ) INTO @DATA(lv_lh).
        DATA(rp) = zcl_erpl_rev_util=>replicate(
          iv_tab = 'ZERPL_CP_FLIGHTS' iv_target = 'cds_lh'
          iv_params = |p_carrid = 'LH'| iv_init = 'SET threads TO 1;' ).
        DATA(ql) = zcl_erpl_rev_util=>query( |SELECT count(*) AS c FROM cds_lh| ).
        ok( cond = xsdbool( rp-error IS INITIAL AND rp-rows_affected = lv_lh AND ql-rows CS |"c":{ lv_lh }| )
            what = 'cds_with_parameters' detail = |err=[{ rp-error }] rep={ rp-rows_affected } sap={ lv_lh } duck={ ql-rows }| ).

        " (6) F4 discovery: search_tables surfaces CDS entities (from DDLS/TADIR).
        DATA(lt_hits) = zcl_erpl_rev_util=>search_tables( iv_pattern = 'ZERPL_C' ).
        DATA(lv_found) = abap_false.
        LOOP AT lt_hits INTO DATA(h) WHERE tabname = 'ZERPL_C_FLIGHTS'. lv_found = abap_true. ENDLOOP.
        ok( cond = lv_found what = 'search_finds_cds' detail = |hits={ lines( lt_hits ) }| ).

        " (7) is_cds drives the report's conditional CDS-field show/hide.
        ok( cond = xsdbool( zcl_erpl_rev_util=>is_cds( 'ZERPL_C_FLIGHTS' ) = abap_true
                            AND zcl_erpl_rev_util=>is_cds( 'SFLIGHT' ) = abap_false )
            what = 'is_cds_detection'
            detail = |cds=[{ zcl_erpl_rev_util=>is_cds( 'ZERPL_C_FLIGHTS' ) }] tab=[{ zcl_erpl_rev_util=>is_cds( 'SFLIGHT' ) }]| ).

        " (7b) a view of the older kind whose DDL source has another name. SAP
        " delivers some; without one there is nothing to test.
        SELECT SINGLE objectname, ddlname FROM ddldependency
          WHERE objecttype = 'STOB' AND state = 'A' AND objectname <> ddldependency~ddlname
          INTO @DATA(ls_older).
        IF sy-subrc = 0.
          ok( cond = zcl_erpl_rev_util=>is_cds( ls_older-objectname ) what = 'is_cds_other_source_name'
              detail = |entity=[{ ls_older-objectname }] source=[{ ls_older-ddlname }]| ).
        ENDIF.

        " (8) a view with a join, loaded every way.
        join_view( ).

        zcl_erpl_rev_util=>query( |DROP TABLE IF EXISTS cds_flights; DROP TABLE IF EXISTS cds_lh| ).
        out->write( |CDS sap_rows={ lv_sap }| ).
        out->write( |CDS RESULT pass={ mv_pass } fail={ mv_fail }| ).
      CATCH cx_root INTO DATA(lx).
        purge_join_rows( ).
        out->write( |DUMP: { lx->get_text( ) }| ).
    ENDTRY.
  ENDMETHOD.
ENDCLASS.
