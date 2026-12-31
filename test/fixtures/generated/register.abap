
CLASS ZCL_ERPL_REV_CLI_C0123456789 DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS ZCL_ERPL_REV_CLI_C0123456789 IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    CONSTANTS lc_n TYPE string VALUE `0123456789`.

    " Registering through the ABAP API rather than writing the DuckDB table
    " from the CLI keeps one writer and reuses the granularity gate that
    " rejects, for instance, a date-only column on a sub-hourly cadence.
    DATA(lv_err) = zcl_erpl_rev_delta=>register( VALUE #(
      target            = `t006`
      method            = `SNAPSHOT`
      source_from       = `T006`
      keys              = `MANDT,MSEHI`
      chg_col           = ``
      time_col          = ``
      wm_kind           = ``
      wm_value          = ``
      safety_secs       = 120
      safety_units      = 0
      cadence           = `nightly`
      extra             = ``
      log_enabled       = ``
      load_type_default = ``
      allow_empty_reload = ``
      subscriber_process = ``
      chunk_size        = 0
      wireformat        = ``
      allow_unreleased  = ``
      columns           = `` ) ).

    DATA(lv_e) = replace( val = lv_err
                          sub = cl_abap_char_utilities=>newline
                          with = ` ` occ = 0 ).
    out->write( |ERPL-CLI/{ lc_n } status={ COND string(
                   WHEN lv_err IS INITIAL THEN `ok` ELSE `error` ) }| ).
    out->write( |ERPL-CLI/{ lc_n } error={ lv_e }| ).
  ENDMETHOD.
ENDCLASS.
