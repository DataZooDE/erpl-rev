
CLASS ZCL_ERPL_REV_CLI_S0123456789 DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS ZCL_ERPL_REV_CLI_S0123456789 IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    CONSTANTS lc_n TYPE string VALUE `0123456789`.
    DATA lt TYPE zcl_erpl_rev_delta=>tt_run.

    IF `t006` IS INITIAL.
      lt = zcl_erpl_rev_delta=>run_due( ).
    ELSE.
      APPEND zcl_erpl_rev_delta=>run( `t006` ) TO lt.
    ENDIF.

    out->write( |ERPL-CLI/{ lc_n } count={ lines( lt ) }| ).
    LOOP AT lt INTO DATA(ls).
      DATA(lv_e) = replace( val = ls-error
                            sub = cl_abap_char_utilities=>newline
                            with = ` ` occ = 0 ).
      out->write( |ERPL-CLI/{ lc_n } run={ ls-target }| &&
                  |;method={ ls-method };rows={ ls-rows }| &&
                  |;ins={ ls-ins };upd={ ls-upd };del={ ls-del }| &&
                  |;wm={ ls-wm };skipped={ ls-skipped };error={ lv_e }| ).
    ENDLOOP.
  ENDMETHOD.
ENDCLASS.
