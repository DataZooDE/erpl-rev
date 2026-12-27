
CLASS ZCL_ERPL_REV_CLI_R0123456789 DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS ZCL_ERPL_REV_CLI_R0123456789 IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    CONSTANTS lc_n TYPE string VALUE `0123456789`.
    DATA lv_jc TYPE tbtcjob-jobcount.
    " jobname is btcjob (CHAR 32), not a string. Passing an inline-declared
    " string here dumps inside JOB_OPEN rather than returning a subrc, which
    " surfaces as an opaque HTTP 500 from the classrun.
    DATA lv_jn TYPE btcjob.
    lv_jn = |ERPLCLI_{ sy-uzeit }|.

    " Submit the same report the SAP GUI runs, as a background job. The CLI
    " returns as soon as the job is queued: a full load can outlive any HTTP
    " read timeout, and a connection that dies mid-load must not look like a
    " failed load.
    CALL FUNCTION 'JOB_OPEN'
      EXPORTING jobname = lv_jn
      IMPORTING jobcount = lv_jc
      EXCEPTIONS OTHERS = 4.
    IF sy-subrc <> 0.
      out->write( |ERPL-CLI/{ lc_n } status=error| ).
      out->write( |ERPL-CLI/{ lc_n } error=JOB_OPEN failed subrc={ sy-subrc }| ).
      RETURN.
    ENDIF.

    SUBMIT z_erpl_rev_replicate
      WITH p_tab    = `T006`
      WITH p_target = `t006`
      WITH p_cols   = ``
      WITH p_where  = ``
      WITH p_cparm  = ``
      WITH p_init   = ``
      WITH p_up     = abap_true
      WITH p_ins    = abap_false
      WITH p_batch  = 50000
      WITH p_maxrow = 0
      WITH p_trunc  = abap_true
      WITH p_verify = abap_true
      WITH p_par    = abap_false
      WITH p_pcol   = ``
      WITH p_jobs   = 0
      WITH r_kd     = abap_true
      WITH r_kp     = abap_false
      WITH r_kt     = abap_false
      WITH p_dest   = ``
      WITH p_part   = ``
      VIA JOB lv_jn NUMBER lv_jc AND RETURN.

    CALL FUNCTION 'JOB_CLOSE'
      EXPORTING jobcount = lv_jc jobname = lv_jn strtimmed = abap_true
      EXCEPTIONS OTHERS = 4.
    IF sy-subrc <> 0.
      out->write( |ERPL-CLI/{ lc_n } status=error| ).
      out->write( |ERPL-CLI/{ lc_n } error=JOB_CLOSE failed subrc={ sy-subrc }| ).
      RETURN.
    ENDIF.

    out->write( |ERPL-CLI/{ lc_n } status=submitted| ).
    out->write( |ERPL-CLI/{ lc_n } job={ lv_jn }| ).
    out->write( |ERPL-CLI/{ lc_n } jobcount={ lv_jc }| ).
    out->write( |ERPL-CLI/{ lc_n } target=t006| ).
  ENDMETHOD.
ENDCLASS.
