*"* Unit tests for zcl_erpl_rev_util.
*"*
*"* These live in the class's testclasses section, not in a ZCL_*TEST class of
*"* their own: a separate class per unit would be a new SAP object each time and
*"* the footprint inventory counts objects. They are never embedded into the
*"* binary (cmake/embed_abap.cmake ships main sections only), so a customer
*"* install carries no test code.
*"*
*"* Run: erpl-adt test ZCL_ERPL_REV_UTIL

CLASS ltcl_pipe DEFINITION DEFERRED.
CLASS ltcl_keys DEFINITION DEFERRED.
CLASS ltcl_ddl DEFINITION DEFERRED.
CLASS ltcl_rights DEFINITION DEFERRED.
CLASS zcl_erpl_rev_util DEFINITION LOCAL FRIENDS ltcl_pipe ltcl_keys ltcl_ddl.

CLASS ltcl_pipe DEFINITION FINAL FOR TESTING
  DURATION SHORT
  RISK LEVEL HARMLESS.

  PRIVATE SECTION.
    METHODS drain_timeout_is_an_error FOR TESTING.
    METHODS drain_clean_reports_no_error FOR TESTING.
ENDCLASS.

CLASS ltcl_pipe IMPLEMENTATION.

  METHOD drain_timeout_is_an_error.
    " A WAIT that expires returns normally. Before the post-wait check, a drain
    " that gave up looked exactly like one that finished, and replicate went on
    " to report a short row count as success -- which becomes a lost row the
    " moment a cycle stages and the server merges the stage without the package
    " still in flight.
    DATA(lo) = NEW zcl_erpl_rev_util( ).
    lo->mv_wait    = 1.     " seconds; the production budget is 3600
    lo->mv_pending = 1.     " one package that will never complete

    lo->pipe_drain( ).

    cl_abap_unit_assert=>assert_not_initial(
      act = lo->mv_err
      msg = 'a drain that timed out must report an error, not return quietly' ).
    cl_abap_unit_assert=>assert_char_cp(
      act = lo->mv_err
      exp = '*in flight*'
      msg = 'the error should say how many packages were still outstanding' ).
  ENDMETHOD.

  METHOD drain_clean_reports_no_error.
    " Nothing pending: the drain must stay silent, or every clean load fails.
    DATA(lo) = NEW zcl_erpl_rev_util( ).
    lo->mv_wait    = 1.
    lo->mv_pending = 0.

    lo->pipe_drain( ).

    cl_abap_unit_assert=>assert_initial(
      act = lo->mv_err
      msg = 'a drain with nothing in flight must not invent an error' ).
  ENDMETHOD.

ENDCLASS.


CLASS ltcl_keys DEFINITION FINAL FOR TESTING
  DURATION SHORT
  RISK LEVEL HARMLESS.

  PRIVATE SECTION.
    METHODS single_key_is_a_plain_in_list FOR TESTING.
    METHODS composite_key_uses_tuples FOR TESTING.
    METHODS numeric_keys_are_unquoted FOR TESTING.
    METHODS quotes_in_a_value_are_escaped FOR TESTING.
    METHODS empty_key_set_selects_nothing FOR TESTING.
    METHODS a_large_key_set_is_chunked FOR TESTING.
ENDCLASS.

CLASS ltcl_keys IMPLEMENTATION.

  METHOD single_key_is_a_plain_in_list.
    " The change-document re-read has always produced this shape; it must keep
    " producing it, because that path is covered by the existing delta e2e.
    DATA(lv) = zcl_erpl_rev_util=>key_in_predicate(
      it_key_cols  = VALUE #( ( `MATNR` ) )
      it_key_types = VALUE #( ( `CHAR` ) )
      it_rows      = VALUE #( ( VALUE #( ( `4711` ) ) ) ( VALUE #( ( `4712` ) ) ) ) ).
    cl_abap_unit_assert=>assert_equals(
      act = lv exp = |MATNR IN ( '4711','4712' )| ).
  ENDMETHOD.

  METHOD composite_key_uses_tuples.
    " What the single-key form could not express at all, and what the trigger
    " cycle needs: SFLIGHT is keyed on four columns.
    DATA(lv) = zcl_erpl_rev_util=>key_in_predicate(
      it_key_cols  = VALUE #( ( `MANDT` ) ( `CARRID` ) )
      it_key_types = VALUE #( ( `CLNT` ) ( `CHAR` ) )
      it_rows      = VALUE #( ( VALUE #( ( `001` ) ( `LH` ) ) )
                              ( VALUE #( ( `001` ) ( `AA` ) ) ) ) ).
    cl_abap_unit_assert=>assert_equals(
      act = lv exp = |( MANDT,CARRID ) IN ( ( '001','LH' ),( '001','AA' ) )| ).
  ENDMETHOD.

  METHOD numeric_keys_are_unquoted.
    " A quoted numeric compares as text, which silently matches nothing.
    DATA(lv) = zcl_erpl_rev_util=>key_in_predicate(
      it_key_cols  = VALUE #( ( `BELNR` ) )
      it_key_types = VALUE #( ( `INT4` ) )
      it_rows      = VALUE #( ( VALUE #( ( `17` ) ) ) ) ).
    cl_abap_unit_assert=>assert_equals( act = lv exp = |BELNR IN ( 17 )| ).
  ENDMETHOD.

  METHOD quotes_in_a_value_are_escaped.
    DATA(lv) = zcl_erpl_rev_util=>key_in_predicate(
      it_key_cols  = VALUE #( ( `NAME` ) )
      it_key_types = VALUE #( ( `CHAR` ) )
      it_rows      = VALUE #( ( VALUE #( ( `O'BRIEN` ) ) ) ) ).
    cl_abap_unit_assert=>assert_equals( act = lv exp = |NAME IN ( 'O''BRIEN' )| ).
  ENDMETHOD.

  METHOD empty_key_set_selects_nothing.
    " The dangerous default. An empty predicate means "no filter", so a cycle
    " with nothing to re-read would re-read the entire source table.
    DATA lt_none TYPE zcl_erpl_rev_util=>tt_keyrows.
    DATA(lv) = zcl_erpl_rev_util=>key_in_predicate(
      it_key_cols  = VALUE #( ( `MATNR` ) )
      it_key_types = VALUE #( ( `CHAR` ) )
      it_rows      = lt_none ).
    cl_abap_unit_assert=>assert_equals( act = lv exp = |1 = 0| ).
  ENDMETHOD.

  METHOD a_large_key_set_is_chunked.
    " One IN list of thousands of values is refused by the parser; the chunks are
    " OR-ed so every key is still selected.
    DATA lt_rows TYPE zcl_erpl_rev_util=>tt_keyrows.
    DO 7 TIMES.
      APPEND VALUE #( ( |K{ sy-index }| ) ) TO lt_rows.
    ENDDO.
    DATA(lv) = zcl_erpl_rev_util=>key_in_predicate(
      it_key_cols  = VALUE #( ( `MATNR` ) )
      it_key_types = VALUE #( ( `CHAR` ) )
      it_rows      = lt_rows
      iv_chunk     = 3 ).
    cl_abap_unit_assert=>assert_char_cp( act = lv exp = '*OR*' ).
    " All seven still present.
    DO 7 TIMES.
      cl_abap_unit_assert=>assert_char_cp( act = lv exp = |*'K{ sy-index }'*| ).
    ENDDO.
  ENDMETHOD.

ENDCLASS.


CLASS ltcl_ddl DEFINITION FINAL FOR TESTING
  DURATION SHORT
  RISK LEVEL HARMLESS.

  PRIVATE SECTION.
    METHODS reserved_word_is_quoted FOR TESTING.
    METHODS names_for_open_sql_stay_plain FOR TESTING.
    METHODS quote_names_handles_a_list FOR TESTING.
    METHODS quoted_names_are_left_alone FOR TESTING.
ENDCLASS.

CLASS ltcl_ddl IMPLEMENTATION.

  METHOD reserved_word_is_quoted.
    " T006 has a column named PRIMARY. Unquoted, its CREATE TABLE is a parser
    " error in DuckDB and the unit table cannot be replicated at all.
    DATA(ls) = zcl_erpl_rev_util=>describe_table( iv_tab = 'T006' iv_target = 't006_ut' ).
    " Backquotes: a literal in single quotes would lose the blank at the end.
    cl_abap_unit_assert=>assert_true( act = xsdbool( ls-ddl CS `"PRIMARY" ` ) msg = ls-ddl ).
    cl_abap_unit_assert=>assert_true(
      act = xsdbool( ls-ddl CS `PRIMARY KEY ("MANDT","MSEHI")` ) msg = ls-ddl ).
    cl_abap_unit_assert=>assert_true( act = xsdbool( ls-ddl_nopk CS `"PRIMARY" ` ) msg = ls-ddl_nopk ).
    cl_abap_unit_assert=>assert_true( act = xsdbool( ls-ddl_nopk NS `PRIMARY KEY` ) msg = ls-ddl_nopk ).
  ENDMETHOD.

  METHOD names_for_open_sql_stay_plain.
    " The same names feed Open SQL, IV_KEYS and the control tables, which do not
    " take quotes.
    DATA(ls) = zcl_erpl_rev_util=>describe_table( iv_tab = 'T006' iv_target = 't006_ut' ).
    cl_abap_unit_assert=>assert_equals( act = ls-keys exp = `MANDT,MSEHI` ).
    cl_abap_unit_assert=>assert_true( act = xsdbool( ls-col_list NS `"` ) msg = ls-col_list ).
  ENDMETHOD.

  METHOD quote_names_handles_a_list.
    cl_abap_unit_assert=>assert_equals(
      act = zcl_erpl_rev_util=>quote_names( `MANDT, /BIC/ZF` ) exp = `"MANDT","/BIC/ZF"` ).
    cl_abap_unit_assert=>assert_initial( zcl_erpl_rev_util=>quote_names( `` ) ).
  ENDMETHOD.

  METHOD quoted_names_are_left_alone.
    DATA(lt_lists) = VALUE string_table(
      ( `"primary",*` )
      ( `'GJAHR'` )
      ( `(gjahr, bukrs)` )
      ( `"A,B"` )
      ( `"A  B"` )
      ( `h.gjahr` ) ).
    LOOP AT lt_lists INTO DATA(lv_list).
      cl_abap_unit_assert=>assert_equals(
        act = zcl_erpl_rev_util=>quote_names( lv_list ) exp = lv_list ).
    ENDLOOP.
  ENDMETHOD.

ENDCLASS.

" The refusals themselves need a user with few rights: scripts/e2e-driver-rights.sh.
CLASS ltcl_rights DEFINITION FINAL FOR TESTING
  DURATION SHORT
  RISK LEVEL HARMLESS.
  PRIVATE SECTION.
    METHODS a_source_is_one_name FOR TESTING.
    METHODS tables_in_a_condition FOR TESTING.
    METHODS literals_name_no_table FOR TESTING.
    METHODS only_trigger_tier_statements FOR TESTING.
ENDCLASS.

CLASS ltcl_rights IMPLEMENTATION.

  METHOD a_source_is_one_name.
    LOOP AT VALUE string_table( ( `` ) ( `T000 AS a INNER JOIN T006 AS b ON a~mandt = b~mandt` )
                                ( `T000( p = 1 )` ) ( `T000;` ) ) INTO DATA(lv_bad).
      cl_abap_unit_assert=>assert_char_cp(
        act = zcl_erpl_rev_util=>check_source( lv_bad ) exp = 'not the name*' ).
    ENDLOOP.
    LOOP AT VALUE string_table( ( `t000` ) ( `/BIC/AFLIGHT` ) ( `I_Currency` ) ) INTO DATA(lv_good).
      cl_abap_unit_assert=>assert_false( xsdbool(
        zcl_erpl_rev_util=>check_source( lv_good ) CP 'not the name*' ) ).
    ENDLOOP.
  ENDMETHOD.

  METHOD tables_in_a_condition.
    cl_abap_unit_assert=>assert_equals(
      act = zcl_erpl_rev_util=>tables_in(
              `carrid IN ( SELECT carrid FROM spfli AS p INNER JOIN /bic/x AS x ON 1 = 1 )` &&
              ` AND EXISTS ( select * from` && cl_abap_char_utilities=>newline && ` ( t000 ) )` )
      exp = VALUE string_table( ( `SPFLI` ) ( `/BIC/X` ) ( `T000` ) ) ).
  ENDMETHOD.

  METHOD literals_name_no_table.
    cl_abap_unit_assert=>assert_initial(
      zcl_erpl_rev_util=>tables_in( `city = 'from berlin' AND a = 'it''s from x' AND b = ``join y``` ) ).
  ENDMETHOD.

  METHOD only_trigger_tier_statements.
    cl_abap_unit_assert=>assert_true( zcl_erpl_rev_cdc=>fits(
      iv_sql = `CREATE SEQUENCE "ZCDC_SFLIGHT_SEQ" START WITH 1 INCREMENT BY 1`
      iv_shape = zcl_erpl_rev_cdc=>c_sql_sequence ) ).
    cl_abap_unit_assert=>assert_true( zcl_erpl_rev_cdc=>fits(
      iv_sql = `DELETE FROM "ZCDC_SFLIGHT_LOG" WHERE "_SEQ" <= 7`
      iv_shape = zcl_erpl_rev_cdc=>c_sql_prune ) ).
    DATA lv_source TYPE string.
    cl_abap_unit_assert=>assert_true( zcl_erpl_rev_cdc=>fits(
      EXPORTING
        iv_sql = `CREATE TRIGGER "ZCDC__BIC_X_D" AFTER DELETE ON "/BIC/X" REFERENCING OLD ROW AS oldr ` &&
                 `FOR EACH ROW BEGIN INSERT INTO "ZCDC__BIC_X_LOG" ("A","_OP","_SEQ","_TS") VALUES ` &&
                 `(:oldr."A",'D',"ZCDC__BIC_X_SEQ".NEXTVAL,CURRENT_TIMESTAMP); END`
        iv_shape = zcl_erpl_rev_cdc=>c_sql_trigger && zcl_erpl_rev_cdc=>c_sql_body
      IMPORTING ev_name = lv_source ) ).
    cl_abap_unit_assert=>assert_equals( act = lv_source exp = `/BIC/X` ).
    " Refused before it reaches the database. Not one of these names exists.
    LOOP AT VALUE string_table(
        ( `DROP TABLE "ZERPL_UT_NONE"` )
        ( `DROP TABLE "ZCDC_UT_NONE_LOG" CASCADE` )
        ( `CREATE VIEW "ZCDC_UT_NONE_LOG" AS SELECT * FROM "ZERPL_UT_NONE"` ) ) INTO DATA(lv_sql).
      cl_abap_unit_assert=>assert_char_cp(
        act = zcl_erpl_rev_cdc=>repair_exec( lv_sql ) exp = 'not a statement*' ).
    ENDLOOP.
    cl_abap_unit_assert=>assert_initial(
      zcl_erpl_rev_cdc=>probe_names( `SELECT MANDT FROM T000` ) ).
  ENDMETHOD.

ENDCLASS.
