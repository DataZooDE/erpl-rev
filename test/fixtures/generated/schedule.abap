
CLASS ZCL_ERPL_REV_CLI_J0123456789 DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS ZCL_ERPL_REV_CLI_J0123456789 IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    CONSTANTS lc_n TYPE string VALUE `0123456789`.
    DATA lv_jc TYPE tbtcjob-jobcount.
    DATA lv_jn TYPE btcjob.
    lv_jn = |ERPLCLI_{ sy-uzeit }|.

    " Installing a periodic job means BP_JOB_DELETE and JOB_CLOSE, which dump in
    " the HTTP work process a classrun runs in. So this does what the SAP GUI
    " does -- runs report Z_ERPL_REV_DELTA with its scheduling flags -- as a
    " background job, where those calls are allowed.
    CALL FUNCTION 'JOB_OPEN'
      EXPORTING jobname = lv_jn
      IMPORTING jobcount = lv_jc
      EXCEPTIONS OTHERS = 4.
    IF sy-subrc <> 0.
      out->write( |ERPL-CLI/{ lc_n } msg=ERROR: JOB_OPEN subrc={ sy-subrc }| ).
      RETURN.
    ENDIF.

    SUBMIT z_erpl_rev_delta
      WITH p_sched = abap_true
      WITH p_unsch = abap_false
      WITH p_min   = 5
      VIA JOB lv_jn NUMBER lv_jc AND RETURN.

    CALL FUNCTION 'JOB_CLOSE'
      EXPORTING jobcount = lv_jc jobname = lv_jn strtimmed = abap_true
      EXCEPTIONS OTHERS = 4.
    IF sy-subrc <> 0.
      out->write( |ERPL-CLI/{ lc_n } msg=ERROR: JOB_CLOSE subrc={ sy-subrc }| ).
      RETURN.
    ENDIF.

    out->write( |ERPL-CLI/{ lc_n } msg=submitted { lv_jn }| ).
  ENDMETHOD.
ENDCLASS.
