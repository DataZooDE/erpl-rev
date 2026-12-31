CLASS zcl_erpl_rev_diag DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.
CLASS zcl_erpl_rev_diag IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    DATA: lv_req TYPE c LENGTH 255 VALUE 'hi',
          lv_echo TYPE c LENGTH 255, lv_resp TYPE c LENGTH 255,
          lv_msg TYPE c LENGTH 255.
    CALL FUNCTION 'STFC_CONNECTION' DESTINATION 'ERPL_REV'
      EXPORTING requtext = lv_req
      IMPORTING echotext = lv_echo resptext = lv_resp
      EXCEPTIONS system_failure = 1 MESSAGE lv_msg
                 communication_failure = 2 MESSAGE lv_msg
                 OTHERS = 3.
    out->write( |subrc={ sy-subrc }| ).
    out->write( |msg=[{ lv_msg }]| ).
    out->write( |msgid={ sy-msgid } msgno={ sy-msgno }| ).
    out->write( |v1=[{ sy-msgv1 }] v2=[{ sy-msgv2 }]| ).
    out->write( |echo=[{ lv_echo }] resp=[{ lv_resp }]| ).

    " May the calling user start the driver class, as sync and replicate do?
    " Checked, not tried: the driver would run whatever is in the queue. Older
    " systems have no S_ABPLNGVS, and there nothing checks it.
    AUTHORITY-CHECK OBJECT 'S_DEVELOP'
      ID 'DEVCLASS' DUMMY
      ID 'OBJTYPE'  FIELD 'CLAS'
      ID 'OBJNAME'  FIELD 'ZCL_ERPL_REV_CLIDRV'
      ID 'P_GROUP'  DUMMY
      ID 'ACTVT'    FIELD '03'.
    DATA(lv_display) = sy-subrc.
    AUTHORITY-CHECK OBJECT 'S_DEVELOP'
      ID 'DEVCLASS' DUMMY
      ID 'OBJTYPE'  FIELD 'CLAS'
      ID 'OBJNAME'  FIELD 'ZCL_ERPL_REV_CLIDRV'
      ID 'P_GROUP'  DUMMY
      ID 'ACTVT'    FIELD '16'.
    DATA(lv_start) = sy-subrc.
    DATA(lv_language) = 0.
    SELECT SINGLE objct FROM tobj WHERE objct = 'S_ABPLNGVS' INTO @DATA(lv_object).
    IF sy-subrc = 0.
      AUTHORITY-CHECK OBJECT lv_object
        ID 'ABP_LNG_VS' FIELD ' '
        ID 'ACTVT'      FIELD '16'.
      lv_language = sy-subrc.
    ENDIF.
    out->write( |driver display={ lv_display } start={ lv_start } language={ lv_language }| ).

    " Can the calling user create and activate a class? `erpl-rev setup`
    " deploys ABAP over ADT, and without the driver class sync/replicate generate
    " a throwaway class to carry their parameters -- both need S_DEVELOP. A
    " production RFC service user usually has none, and without this check the
    " first sign of that is an opaque object-create failure mid-deploy.
    " AUTHORITY-CHECK reads; it changes nothing, so doctor may run it.
    AUTHORITY-CHECK OBJECT 'S_DEVELOP'
      ID 'DEVCLASS' DUMMY
      ID 'OBJTYPE'  FIELD 'CLAS'
      ID 'OBJNAME'  DUMMY
      ID 'P_GROUP'  DUMMY
      ID 'ACTVT'    FIELD '01'.
    DATA(lv_create) = sy-subrc.
    AUTHORITY-CHECK OBJECT 'S_DEVELOP'
      ID 'DEVCLASS' DUMMY
      ID 'OBJTYPE'  FIELD 'CLAS'
      ID 'OBJNAME'  DUMMY
      ID 'P_GROUP'  DUMMY
      ID 'ACTVT'    FIELD '02'.
    out->write( |s_develop create={ lv_create } change={ sy-subrc } user={ sy-uname }| ).

    " Every erpl-rev destination and who answers there. Codes only: older command
    " lines search the whole output for words of an error message.
    SELECT rfcdest, rfcoptions FROM rfcdes
      WHERE ( rfcdest = 'ERPL_REV' OR rfcdest LIKE 'ERPL/_REV/_%' ESCAPE '/' ) AND rfctype = 'T'
      ORDER BY rfcdest INTO TABLE @DATA(lt_dest).
    out->write( |destinations count={ lines( lt_dest ) }| ).
    SELECT COUNT(*) FROM tfdir
      WHERE funcname LIKE 'Z/_DUCKDB/_%' ESCAPE '/' INTO @DATA(lv_modules).
    out->write( |functions count={ lv_modules }| ).
    " The release that wrote these objects; setup puts it in. Sent raw, none.
    out->write( |abap version=unknown| ).
    LOOP AT lt_dest INTO DATA(ls_dest).
      DATA(ls_srv) = zcl_erpl_rev_util=>probe_server( ls_dest-rfcdest ).
      out->write( |server={ ls_dest-rfcdest } rc={ ls_srv-rc } id={ ls_srv-id } | &&
                  |says={ COND string( WHEN ls_srv-says IS INITIAL THEN `-` ELSE ls_srv-says ) } | &&
                  |two={ COND string( WHEN ls_srv-two = abap_true THEN `1` ELSE `0` ) } | &&
                  |opts=[{ ls_dest-rfcoptions }]| ).
    ENDLOOP.
  ENDMETHOD.
ENDCLASS.
