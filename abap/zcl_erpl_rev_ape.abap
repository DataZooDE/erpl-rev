CLASS zcl_erpl_rev_ape DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    " The methods APE_FULL and APE_DELTA: everything that uses SAP's replication
    " engine (DHAPE), which extracts CDS views. ECC and older S/4HANA releases do
    " not have it, and there this class cannot be activated. So nothing else may
    " name it or the engine: zcl_erpl_rev_delta calls it by name, and only for a
    " target with one of the two methods. `erpl-rev setup` leaves it out on a
    " system without the engine.

    "! May this source be extracted? Asked when a target is registered: a CDS view,
    "! with the annotations the method needs, released by SAP or accepted as it is.
    CLASS-METHODS check_source
      IMPORTING is_state TYPE zcl_erpl_rev_delta=>ty_state
      EXPORTING ev_error TYPE string
                ev_warn  TYPE string.
    "! One cycle of a target with the method APE_FULL or APE_DELTA.
    CLASS-METHODS run
      IMPORTING is_state  TYPE zcl_erpl_rev_delta=>ty_state
      RETURNING VALUE(rs) TYPE zcl_erpl_rev_delta=>ty_run.
    "! Erase the subscription of a target that is dropped. Never raises; the note
    "! says what was seen.
    CLASS-METHODS drop_subscription
      IMPORTING iv_cds         TYPE csequence
                iv_sub         TYPE csequence
      RETURNING VALUE(rv_note) TYPE string.

  PRIVATE SECTION.

    "! SQL string-literal escaping (single quotes doubled).
    CLASS-METHODS q IMPORTING iv TYPE csequence RETURNING VALUE(rv) TYPE string.
    "! One APE FULL scan (seed path): seed the target, run a DHAPE initial load
    "! in THIS session (affinity by construction), forward every PORT_DATA
    "! envelope to Z_DUCKDB_APE_RUN, and let the server reconcile on lastBatch.
    "! rs-rows = staged rows, ins/upd/del = reconcile verdict. A scan ending
    "! without lastBatch is an error and leaves the target untouched (the server
    "! only merges on lastBatch). Cleanup (stop, subscription erase) is
    "! best-effort and never fails the cycle (HLD FR-4).
    CLASS-METHODS run_full IMPORTING is_state TYPE zcl_erpl_rev_delta=>ty_state RETURNING VALUE(rs) TYPE zcl_erpl_rev_delta=>ty_run.
    "! Thin wrapper over the Z_DUCKDB_APE_RUN FM (per-package server endpoint).
    CLASS-METHODS send_package
      IMPORTING iv_target  TYPE csequence
                iv_package TYPE string
                iv_batch   TYPE i
      EXPORTING ev_rows  TYPE i
                ev_ins   TYPE i
                ev_upd   TYPE i
                ev_del   TYPE i
                ev_done  TYPE abap_bool
                ev_error TYPE string.
    "! Stop a graph, swallowing everything: cleanup never fails the cycle.
    CLASS-METHODS stop_graph IMPORTING iv_uuid TYPE csequence.
    "! Seed shape check (BR-8): when the registration pins a column subset,
    "! an EXISTING target must already carry exactly the described field set
    "! (subset + auto-kept keys). A mismatch means the column set changed
    "! since the target was built -- refuse loudly (drop + re-register)
    "! instead of merging into the wrong shape. Full-width targets (no
    "! columns registered) are unchecked: sources evolve, and IF NOT EXISTS
    "! keeps today's behavior there.
    CLASS-METHODS check_seed_shape
      IMPORTING is_state TYPE zcl_erpl_rev_delta=>ty_state
                is_desc  TYPE zcl_erpl_rev_util=>ty_desc
      RETURNING VALUE(rv_error) TYPE string.
    "! Best-effort subscription erase for a finished FULL scan (FR-4): look the
    "! id up by graph and run the eraser graph. Never sets the caller's error.
    CLASS-METHODS erase_for_graph IMPORTING iv_uuid TYPE csequence.
    "! Best-effort subscription erase by id (FR-9/BR-5): run the eraser graph
    "! and WITNESS it. Returns true only when the engine raised no E/F/A
    "! across create + drain AND (when iv_cds/iv_sub name the subscription) a
    "! post re-lookup no longer finds it. Never raises: false means
    "! "unverified", and the caller reports it as such instead of claiming an
    "! erase it never saw.
    CLASS-METHODS erase
      IMPORTING iv_subid TYPE csequence
                iv_cds   TYPE csequence OPTIONAL
                iv_sub   TYPE csequence OPTIONAL
      RETURNING VALUE(rv_erased) TYPE abap_bool.
    "! One APE DELTA cycle: GC stale graphs -> replay the spill tail -> resume
    "! (or create) the named subscription -> poll until K consecutive empty
    "! roundtrips post-data -> stop (the subscription persists) -> purge the
    "! spill. Replication graphs never send lastBatch (honored if one arrives).
    "! rs-rows counts staged + replayed rows; ins = upserted after-images,
    "! del = keys-only deletes, upd = 0 (the engine does not split I/U).
    CLASS-METHODS run_delta IMPORTING is_state TYPE zcl_erpl_rev_delta=>ty_state RETURNING VALUE(rs) TYPE zcl_erpl_rev_delta=>ty_run.
    "! The engine's own retention procedure (protocol §13): flip session-less
    "! running graphs to stopped so they stop wedging subscriptions. Fail-closed
    "! with a telling error: an unrun GC leaves the wedge a cycle would trip on.
    CLASS-METHODS gc RETURNING VALUE(rv_error) TYPE string.
    "! Subscription id for (cds, subscriber_process) via the subscr.reader
    "! admin graph (verified shape, erpl ape_subscriptions.cpp). Only
    "! Replication-mode subscriptions resume (a wrong-mode resume inherits
    "! server-side state, protocol §13). Both empty: there is none, and the
    "! caller creates New. ev_error: SAP did not give the list, so nobody knows.
    CLASS-METHODS find_subscription
      IMPORTING iv_cds   TYPE csequence
                iv_sub   TYPE csequence
      EXPORTING ev_id    TYPE string
                ev_error TYPE string.
    "! Harvest a created graph's uuid: ev_graph_uuid when the engine fills it,
    "! else the "Graph UUID is <32 hex>." message text (this release leaves the
    "! export empty). '' = the create failed, read the messages instead.
    CLASS-METHODS harvest_uuid
      IMPORTING it_msg TYPE dhape_t_graph_msg
                iv_uuid TYPE char32
      RETURNING VALUE(rv_uuid) TYPE char32.
ENDCLASS.

CLASS zcl_erpl_rev_ape IMPLEMENTATION.

  METHOD q.
    rv = iv.
    REPLACE ALL OCCURRENCES OF `'` IN rv WITH `''`.
  ENDMETHOD.

  METHOD check_source.
    CLEAR: ev_error, ev_warn.
    " Gate 1: APE/DHAPE present on this system at all.
    DATA lv_apev TYPE char30.
    TRY.
        CALL FUNCTION 'DHAPE_GRAPH_VERSION'
          EXPORTING iv_version = ''
          IMPORTING ev_version = lv_apev.
      CATCH cx_root INTO DATA(lx_ape).
        ev_error = |this system has no APE/DHAPE engine, so APE_FULL/APE_DELTA | &&
                   |cannot run here: { lx_ape->get_text( ) }|.
        RETURN.
    ENDTRY.
    " Gate 2: the source is a CDS view (definition service, OBJECTTYPE).
    DATA lt_ape_prm TYPE dhbas_t_name_value_string.
    DATA lv_ape_def TYPE string.
    DATA lv_ape_http TYPE i.
    DATA lv_ape_dstat TYPE string.
    CALL FUNCTION 'DHAMB_SERVICE_DSET_DEFINITION'
      EXPORTING iv_path        = |/CDS/{ is_state-source_from }|
                it_parameters  = lt_ape_prm
      IMPORTING ev_result_json = lv_ape_def
                ev_http_status = lv_ape_http
                ev_status      = lv_ape_dstat.
    DATA(lv_otype) = zcl_erpl_rev_delta=>jstr( iv_json = lv_ape_def iv_key = 'OBJECTTYPE' ).
    IF lv_ape_http <> 200 OR lv_otype <> 'CDS'.
      ev_error = |{ is_state-source_from } is not a CDS view (OBJECTTYPE=| &&
                 |{ lv_otype }); APE methods read CDS entities only|.
      RETURN.
    ENDIF.
    " Gate 3: the extraction annotations (protocol §13: enabled for load,
    " changeDataCapture.automatic additionally for replication).
    TRY.
        cl_dd_ddl_annotation_service=>get_direct_annoval_4_entity(
          EXPORTING entityname = CONV ddstrucobjname( is_state-source_from )
                    annoname   = 'ANALYTICS.DATAEXTRACTION.ENABLED'
          IMPORTING values     = DATA(lt_ape_av) ).
      CATCH cx_root INTO DATA(lx_ape_an).
        ev_error = |cannot read annotations of { is_state-source_from }: | &&
                   |{ lx_ape_an->get_text( ) }|.
        RETURN.
    ENDTRY.
    READ TABLE lt_ape_av INDEX 1 INTO DATA(ls_ape_av).
    DATA(lv_ape_en) = condense( CONV string( ls_ape_av ) ).
    TRANSLATE lv_ape_en TO UPPER CASE.
    IF sy-subrc <> 0 OR lv_ape_en <> 'TRUE'.
      ev_error = |{ is_state-source_from } lacks | &&
                 |@Analytics.dataExtraction.enabled: true; APE methods need it|.
      RETURN.
    ENDIF.
    IF is_state-method = 'APE_DELTA'.
      TRY.
          cl_dd_ddl_annotation_service=>get_direct_annoval_4_entity(
            EXPORTING entityname = CONV ddstrucobjname( is_state-source_from )
                      annoname   = 'ANALYTICS.DATAEXTRACTION.DELTA.CHANGEDATACAPTURE.AUTOMATIC'
            IMPORTING values     = DATA(lt_ape_ac) ).
        CATCH cx_root INTO DATA(lx_ape_ac).
          ev_error = |cannot read delta annotations of { is_state-source_from }: | &&
                     |{ lx_ape_ac->get_text( ) }|.
          RETURN.
      ENDTRY.
      READ TABLE lt_ape_ac INDEX 1 INTO DATA(ls_ape_ac).
      DATA(lv_ape_ac) = condense( CONV string( ls_ape_ac ) ).
      TRANSLATE lv_ape_ac TO UPPER CASE.
      IF sy-subrc <> 0 OR lv_ape_ac <> 'TRUE'.
        ev_error = |{ is_state-source_from } is not enabled for replication, | &&
                   |only initial load is possible: APE_DELTA needs | &&
                   |@Analytics.dataExtraction.delta.changeDataCapture.automatic|.
        RETURN.
      ENDIF.
    ENDIF.
    " Gate 4: released API under C1 (ARS catalog, BRD §6 AC-4). Not XCO --
    " its STOB existence check fails before ARS is consulted -- and not
    " CDS_PUBLISHED, which is empty even for SAP views. DDLDEPENDENCY maps
    " the DDLS name to the entity; the catalog answers RELEASED or nothing.
    " Only RELEASED passes; DEPRECATED is refused like unreleased (the
    " override covers it) so no untested branch decides a registration.
    DATA(lv_ape_entity) = CONV ddldependency-objectname( is_state-source_from ).
    SELECT SINGLE objectname FROM ddldependency
      WHERE ddlname = @is_state-source_from
        AND objecttype = 'STOB' AND state = 'A'
      INTO @lv_ape_entity.
    DATA lv_ape_relstate TYPE string.
    " By name: the catalogue is younger than the engine. Without it nothing
    " counts as released.
    TRY.
        SELECT SINGLE ('RELEASESTATE') FROM ('I_APISFORCLOUDDEVELOPMENT')
          WHERE ('RELEASEDOBJECTTYPE = ''CDS_STOB'' AND RELEASEDOBJECTNAME = @LV_APE_ENTITY')
          INTO @lv_ape_relstate.
      CATCH cx_sy_dynamic_osql_error.
        lv_ape_relstate = 'unknown, this system has no catalogue of released APIs'.
    ENDTRY.
    IF lv_ape_relstate <> 'RELEASED'.
      IF is_state-allow_unreleased = 'true'.
        ev_warn = |WARN: { is_state-source_from } is not a C1-RELEASED API | &&
                  |(state={ COND string( WHEN lv_ape_relstate IS NOT INITIAL THEN lv_ape_relstate
                                         ELSE 'unreleased' ) }); | &&
                  |--allow-unreleased accepted, extraction runs unprotected|.
      ELSE.
        ev_error = |{ is_state-source_from } is not a C1-RELEASED API | &&
                   |(state={ COND string( WHEN lv_ape_relstate IS NOT INITIAL THEN lv_ape_relstate
                                          ELSE 'unreleased' ) }); | &&
                   |APE methods extract released APIs only -- re-register | &&
                   |with --allow-unreleased to override (logged)|.
        RETURN.
      ENDIF.
    ENDIF.
  ENDMETHOD.

  METHOD run.
    rs = COND #( WHEN is_state-method = 'APE_FULL' THEN run_full( is_state )
                 ELSE run_delta( is_state ) ).
  ENDMETHOD.

  METHOD drop_subscription.
    find_subscription( EXPORTING iv_cds = iv_cds iv_sub = iv_sub
                       IMPORTING ev_id = DATA(lv_subid) ev_error = DATA(lv_why) ).
    IF lv_why IS NOT INITIAL.
      rv_note = |erase unverified, { lv_why }; look for { iv_sub } on { iv_cds } | &&
                |in DHAPE_SUBSCR; state dropped|.
      RETURN.
    ENDIF.
    IF lv_subid IS INITIAL.
      rv_note = |no live subscription; state dropped|.
      RETURN.
    ENDIF.
    " Honest report, best-effort act: confirmed only when the engine
    " raised nothing and the subscription is gone on re-lookup.
    DATA(lv_ok) = erase( iv_subid = lv_subid iv_cds = iv_cds iv_sub = iv_sub ).
    rv_note = COND string( WHEN lv_ok = abap_true
              THEN |subscription { lv_subid } erase confirmed; state dropped|
              ELSE |subscription { lv_subid } erase unverified; state dropped| ).
  ENDMETHOD.

  METHOD run_full.
    " Seed the target first (the same seed contract replicate() honours, so a
    " later APE_DELTA registration on this target just works, HLD §4). A
    " registered subset shapes the table (keys auto-kept); a changed set on
    " an existing target is refused -- drop + re-register.
    DATA(ld) = zcl_erpl_rev_util=>describe_table(
      iv_tab = is_state-source_from iv_target = is_state-target
      iv_columns = is_state-columns ).
    IF ld-error IS NOT INITIAL. rs-error = ld-error. RETURN. ENDIF.
    DATA(lc) = zcl_erpl_rev_util=>query( ld-ddl ).
    IF lc-error IS NOT INITIAL. rs-error = lc-error. RETURN. ENDIF.
    DATA(lv_shape) = check_seed_shape( is_state = is_state is_desc = ld ).
    IF lv_shape IS NOT INITIAL. rs-error = lv_shape. RETURN. ENDIF.
    " A unique-per-scan subscription: the engine refuses create when the name
    " exists (protocol §11), so a crashed scan's leftover must not block the
    " next one. The tail (timestamp) is what makes it unique, so a >30 name
    " loses its head, never its tail.
    DATA(lv_sub) = |{ zcl_erpl_rev_delta=>ape_sub_name( is_state-subscriber_process ) }_{ sy-datum }{ sy-uzeit }|.
    DATA(lv_l) = strlen( lv_sub ).
    IF lv_l > 30.
      DATA(lv_off) = lv_l - 30.
      lv_sub = lv_sub+lv_off(30).
    ENDIF.
    " The graph JSON comes from the server (tested builder, HLD §4 reuse).
    DATA(ls_g) = zcl_erpl_rev_delta=>plan_json( iv_action = 'APE_GRAPH' iv_target = is_state-target
                            iv_params = |\{"subscription_name":"{ lv_sub }"\}| ).
    IF ls_g-error IS NOT INITIAL. rs-error = ls_g-error. RETURN. ENDIF.
    " The action returns the graph JSON raw (wrapping it would defeat the
    " flat extractors on both sides).
    DATA(lv_graph) = ls_g-json.
    IF lv_graph IS INITIAL.
      rs-error = 'APE_GRAPH returned no graph and no reason'.
      RETURN.
    ENDIF.
    " Create (v6 auto-starts; do NOT send R, protocol §11).
    DATA lv_uuid TYPE char32.
    DATA lt_cmsg TYPE dhape_t_graph_msg.
    CALL FUNCTION 'DHAPE_GRAPH_MANAGER'
      EXPORTING iv_mode = 'C' iv_appid = 'ERPL_REV' iv_graph = lv_graph
      IMPORTING ev_graph_uuid = lv_uuid et_msg = lt_cmsg.
    lv_uuid = harvest_uuid( it_msg = lt_cmsg iv_uuid = lv_uuid ).
    IF lv_uuid IS INITIAL.
      READ TABLE lt_cmsg INTO DATA(ls_cm) INDEX 1.
      rs-error = |graph create failed: { COND string( WHEN sy-subrc = 0 THEN ls_cm-text
                                                      ELSE 'no uuid, no message' ) }|.
      RETURN.
    ENDIF.
    " Poll: preparation is asynchronous (tens of seconds to minutes), so an
    " empty roundtrip before first data means "still preparing", bounded by
    " the preparation timeout. lastBatch on any envelope ends the scan.
    DATA: lt_in TYPE dhape_t_graph_port, lt_nothing TYPE dhape_t_graph_msg,
          lt_pmsg TYPE dhape_t_graph_msg, lt_eport TYPE dhape_t_graph_port.
    DATA: lv_post TYPE i VALUE 0, lv_polls TYPE i VALUE 0,
          lv_got TYPE abap_bool VALUE abap_false, lv_done TYPE abap_bool VALUE abap_false,
          lv_fwd TYPE abap_bool VALUE abap_false.
    DATA lv_rows TYPE i VALUE 0.
    " Post-data stall tracking (W5): consecutive rowless polls after first
    " data. Pre-declared (never loop-local DATA) for the same once-created
    " reason as lv_fwd.
    DATA: lv_stall TYPE i VALUE 0, lv_rows_before TYPE i VALUE 0.
    WHILE lv_done = abap_false.
      lv_polls = lv_polls + 1.
      " Per-poll reset, NOT a loop-local DATA: ABAP creates a loop-local data
      " object once, so a VALUE initialisation inside the loop would keep the
      " first posted poll's value forever (a stuck lv_fwd would poll fast but
      " never time out -- the M4B restore taught us that on the delta side).
      lv_fwd = abap_false.
      lv_rows_before = lv_rows.
      CLEAR lt_in.
      APPEND VALUE #( graph_uuid = lv_uuid port_number = 0 direction = 'O'
                      port_status = 'R' ) TO lt_in.
      CLEAR lt_eport. CLEAR lt_pmsg.
      CALL FUNCTION 'DHAPE_GRAPH_ROUNDTRIP'
        EXPORTING iv_graph_uuid = lv_uuid it_port = lt_in it_msg = lt_nothing
        IMPORTING et_port = lt_eport et_msg = lt_pmsg.
      " Engine errors (TYPE E/F/A, the erpl_ape rule) abort the scan.
      LOOP AT lt_pmsg INTO DATA(ls_pm) WHERE ( type = 'E' OR type = 'F' OR type = 'A' ).
        rs-error = |engine: { ls_pm-text }|.
      ENDLOOP.
      IF rs-error IS NOT INITIAL. EXIT. ENDIF.
      " Every non-empty handover goes to the server -- including control
      " envelopes, whose lastBatch is what finalises the scan.
      LOOP AT lt_eport INTO DATA(ls_ep).
        IF ls_ep-port_data IS INITIAL. CONTINUE. ENDIF.
        lv_fwd = abap_true.
        send_package( EXPORTING iv_target = is_state-target iv_package = ls_ep-port_data
                           iv_batch = lv_post
                 IMPORTING ev_rows = DATA(lv_r) ev_ins = rs-ins ev_upd = rs-upd
                           ev_del = rs-del ev_done = DATA(lv_d) ev_error = DATA(lv_e) ).
        IF lv_e IS NOT INITIAL. rs-error = lv_e. EXIT. ENDIF.
        IF lv_r > 0. lv_got = abap_true. ENDIF.
        lv_rows = lv_rows + lv_r.
        lv_post = lv_post + 1.
        IF lv_d = abap_true. lv_done = abap_true. ENDIF.
      ENDLOOP.
      IF rs-error IS NOT INITIAL. EXIT. ENDIF.
      IF lv_done = abap_true. EXIT. ENDIF.
      " Stall accounting: rows this poll reset the counter, anything else
      " after first data grows it. Control envelopes (forwarded, zero rows)
      " count as stalled -- only row delivery proves the stream alive.
      IF lv_got = abap_true AND lv_rows = lv_rows_before.
        lv_stall = lv_stall + 1.
      ELSE.
        lv_stall = 0.
      ENDIF.
      " Termination is the shared rule: 60 pre-data polls bound preparation
      " (unchanged message), and 360 rowless polls after first data end a
      " stalled scan as an ERROR -- without lastBatch the server merged
      " nothing, so a clean exit would lie. stop still runs below, so
      " the graph never leaks.
      zcl_erpl_rev_delta=>ape_poll_state(
        EXPORTING iv_got_data = lv_got iv_empty = lv_stall iv_polls = lv_polls
                  iv_prep_max = 60 iv_idle_max = 360 iv_idle_ok = abap_false
        IMPORTING ev_timeout = DATA(lv_to) ).
      IF lv_to = abap_true.
        IF lv_got = abap_false.
          rs-error = |APE preparation timeout: no data after { lv_polls } polls; | &&
                     |check the CDC background jobs (S_DHCDC* authorisations)|.
        ELSE.
          rs-error = |APE stream stalled: no rows for { lv_stall } polls after first data; | &&
                     |scan ended without lastBatch (target untouched: the server only merges on lastBatch)|.
        ENDIF.
        EXIT.
      ENDIF.
      " Lease heartbeat: a healthy scan legitimately outlasts the 600 s
      " reclaim TTL, and a second cycle staging into the same __apesnap would
      " corrupt this one. One cheap UPDATE per poll holds the lease.
      zcl_erpl_rev_util=>query(
        |UPDATE _erpl_rev_delta_state SET lease_ts=now() | &&
        |WHERE target='{ q( is_state-target ) }'| ).
      " Adaptive pause: preparation waits the full 10 s, but a flowing stream
      " polls fast (2 s). A fixed 10 s per poll would turn a 100k-row volume
      " scan into an hour of sleeping (AC-1).
      IF lv_fwd = abap_true.
        WAIT UP TO 2 SECONDS.
      ELSE.
        WAIT UP TO 10 SECONDS.
      ENDIF.
    ENDWHILE.
    " Cleanup is best-effort and never fails the cycle (HLD FR-4).
    stop_graph( lv_uuid ).
    " Also after an error. The subscription is for this scan only, and its
    " triggers in SAP would go on logging for nobody.
    erase_for_graph( lv_uuid ).
    IF rs-error IS NOT INITIAL. RETURN. ENDIF.
    IF lv_done = abap_false.
      " No merge ran (the server only merges on lastBatch), so the target is
      " untouched: report the incomplete scan, do not invent counts.
      rs-error = |scan ended without lastBatch ({ lv_post } packages staged, | &&
                 |target untouched)|.
      RETURN.
    ENDIF.
    rs-rows = lv_rows.
    GET TIME STAMP FIELD DATA(lv_ts).
    rs-wm = condense( |{ lv_ts }| ).
  ENDMETHOD.

  METHOD harvest_uuid.
    " This engine release reports the new uuid in the message text ("Graph
    " UUID is <32 hex>.") and leaves ev_graph_uuid empty: harvest it there
    " before calling the create failed. FIND REGEX, not PCRE: the latter
    " fails on this kernel (measured).
    rv_uuid = iv_uuid.
    IF rv_uuid IS NOT INITIAL. RETURN. ENDIF.
    LOOP AT it_msg INTO DATA(ls_cm).
      FIND REGEX `Graph UUID is ([0-9A-Fa-f]{32})` IN ls_cm-text SUBMATCHES rv_uuid.
      IF sy-subrc = 0. RETURN. ENDIF.
    ENDLOOP.
    CLEAR rv_uuid.
  ENDMETHOD.

  METHOD gc.
    TRY.
        DATA(lo_db) = cl_dhape_engine_factory=>new( )->new_db( ).
        DATA(lo_sm) = cl_dhape_engine_factory=>get_graph_session_manager( ).
        LOOP AT lo_db->read_graph_ids_by_status( if_dhape_db_facade=>gc_status-running )
             INTO DATA(lv_gu).
          " Flips to stopped when nothing holds the graph: the documented
          " recovery, not a guess at liveness (received: a functional call's
          " return cannot be discarded).
          DATA(lv_held) = lo_sm->is_session_active( lv_gu ).
        ENDLOOP.
      CATCH cx_root INTO DATA(lx).
        rv_error = |stale-graph GC failed, the cycle would trip on the wedge: | &&
                   |{ lx->get_text( ) }|.
    ENDTRY.
  ENDMETHOD.

  METHOD find_subscription.
    " The reader admin graph returns {"subscriptions":[{subscriptionID,
    " field1 (CDS), field2 (mode), description (name), ...}]} on its string
    " outport. Chunks are concatenated whole before parsing, so a payload
    " split across packages still parses. Without any subscription the
    " list is there and empty.
    CLEAR: ev_id, ev_error.
    DATA(lv_json) =
      `{"Attributes":{"graphid":"erpl_rev_subs","protocol":"v6",` &&
      `"graphkind":"user","multiplicity":"1"},` &&
      `"Processes":{"reader":{"Component":"com.sap.abap.subscr.reader.v1",` &&
      `"Metadata":{"Config":{"reader":"com.sap.abap.cds.reader"}}}},` &&
      `"Connections":[],"Outports":{"0":{"Process":"reader","Port":"out",` &&
      `"Metadata":{"portNumber":0,"type":"string"}}},"vTypes":{}}`.
    DATA lv_uuid TYPE char32.
    DATA lt_m TYPE dhape_t_graph_msg.
    CALL FUNCTION 'DHAPE_GRAPH_MANAGER'
      EXPORTING iv_mode = 'C' iv_appid = 'ERPL_REV' iv_graph = lv_json
      IMPORTING ev_graph_uuid = lv_uuid et_msg = lt_m.
    lv_uuid = harvest_uuid( it_msg = lt_m iv_uuid = lv_uuid ).
    IF lv_uuid IS INITIAL.
      READ TABLE lt_m INTO DATA(ls_m) INDEX 1.
      ev_error = |SAP did not list its subscriptions: { COND string(
                   WHEN sy-subrc = 0 THEN ls_m-text ELSE 'no uuid, no message' ) }|.
      RETURN.
    ENDIF.
    TRY.
        DATA: lt_in TYPE dhape_t_graph_port, lt_nothing TYPE dhape_t_graph_msg,
              lt_pmsg TYPE dhape_t_graph_msg, lt_eport TYPE dhape_t_graph_port.
        DATA lv_payload TYPE string.
        DO 10 TIMES.
          CLEAR lt_in.
          APPEND VALUE #( graph_uuid = lv_uuid port_number = 0 direction = 'O'
                          port_status = 'R' ) TO lt_in.
          CLEAR lt_eport. CLEAR lt_pmsg.
          CALL FUNCTION 'DHAPE_GRAPH_ROUNDTRIP'
            EXPORTING iv_graph_uuid = lv_uuid it_port = lt_in it_msg = lt_nothing
            IMPORTING et_port = lt_eport et_msg = lt_pmsg.
          LOOP AT lt_eport INTO DATA(ls_ep).
            lv_payload = lv_payload && ls_ep-port_data.
          ENDLOOP.
          LOOP AT lt_pmsg INTO DATA(ls_pm) WHERE ( type = 'E' OR type = 'F' OR type = 'A' ).
            ev_error = |SAP did not list its subscriptions: { ls_pm-text }|.
          ENDLOOP.
          IF ev_error IS NOT INITIAL. EXIT. ENDIF.
          WAIT UP TO 1 SECONDS.
        ENDDO.
        " A list that is absent or cut off is not an empty one.
        FIND ALL OCCURRENCES OF '{' IN lv_payload MATCH COUNT DATA(lv_opened).
        FIND ALL OCCURRENCES OF '}' IN lv_payload MATCH COUNT DATA(lv_closed).
        IF ev_error IS INITIAL AND ( lv_payload NS '"subscriptions"' OR lv_opened <> lv_closed ).
          ev_error = |SAP did not list its subscriptions: { strlen( lv_payload ) } characters came|.
        ENDIF.
        TYPES: BEGIN OF ty_sub,
                 subscriptionid TYPE string,
                 field1         TYPE string,
                 field2         TYPE string,
                 description    TYPE string,
               END OF ty_sub,
               BEGIN OF ty_list, subscriptions TYPE STANDARD TABLE OF ty_sub WITH EMPTY KEY,
               END OF ty_list.
        DATA ls_list TYPE ty_list.
        /ui2/cl_json=>deserialize( EXPORTING json = lv_payload CHANGING data = ls_list ).
        DATA(lv_want_sub) = iv_sub.
        DATA(lv_want_cds) = iv_cds.
        TRANSLATE lv_want_sub TO UPPER CASE.
        TRANSLATE lv_want_cds TO UPPER CASE.
        LOOP AT ls_list-subscriptions INTO DATA(ls_s).
          DATA(lv_got_sub) = ls_s-description.
          DATA(lv_got_cds) = ls_s-field1.
          DATA(lv_got_mode) = ls_s-field2.
          TRANSLATE lv_got_sub TO UPPER CASE.
          TRANSLATE lv_got_cds TO UPPER CASE.
          TRANSLATE lv_got_mode TO UPPER CASE.
          IF lv_got_sub = lv_want_sub AND lv_got_cds = lv_want_cds AND
             lv_got_mode = 'REPLICATION'.
            ev_id = ls_s-subscriptionid.
            EXIT.
          ENDIF.
        ENDLOOP.
      CATCH cx_root INTO DATA(lx).
        ev_error = |SAP did not list its subscriptions: { lx->get_text( ) }|.
    ENDTRY.
    stop_graph( lv_uuid ).
  ENDMETHOD.

  METHOD run_delta.
    " GC first: a crashed cycle's running graph wedges the subscription
    " (FR-9/R-4), and only this procedure unwedges it.
    DATA(lv_gc) = gc( ).
    IF lv_gc IS NOT INITIAL. rs-error = lv_gc. RETURN. ENDIF.
    " The target must exist before anything reads it -- including the replay
    " below (a never-cycled target has no table yet). Same seed contract as
    " FULL (subset-shaped when columns are registered); DuckDB-local, no SAP
    " contact. A changed set on an existing target is refused.
    DATA(ld) = zcl_erpl_rev_util=>describe_table(
      iv_tab = is_state-source_from iv_target = is_state-target
      iv_columns = is_state-columns ).
    IF ld-error IS NOT INITIAL. rs-error = ld-error. RETURN. ENDIF.
    DATA(lc) = zcl_erpl_rev_util=>query( ld-ddl ).
    IF lc-error IS NOT INITIAL. rs-error = lc-error. RETURN. ENDIF.
    DATA(lv_shape) = check_seed_shape( is_state = is_state is_desc = ld ).
    IF lv_shape IS NOT INITIAL. rs-error = lv_shape. RETURN. ENDIF.
    " Replay the spill tail before touching SAP: a graph would advance the
    " subscription past owed changes (FR-6). A clean state is a no-op.
    DATA(ls_rec) = zcl_erpl_rev_delta=>plan_json( iv_action = 'APE_RECOVER' iv_target = is_state-target ).
    IF ls_rec-error IS NOT INITIAL. rs-error = ls_rec-error. RETURN. ENDIF.
    DATA lv_rows TYPE i VALUE 0.
    DATA(lv_r) = zcl_erpl_rev_delta=>jstr( iv_json = ls_rec-json iv_key = 'rows' ).
    DATA(lv_u) = zcl_erpl_rev_delta=>jstr( iv_json = ls_rec-json iv_key = 'upserted' ).
    DATA(lv_d) = zcl_erpl_rev_delta=>jstr( iv_json = ls_rec-json iv_key = 'deleted' ).
    IF lv_r CO ' 0123456789'. lv_rows = CONV i( lv_r ). ENDIF.
    IF lv_u CO ' 0123456789'. rs-ins = CONV i( lv_u ). ENDIF.
    IF lv_d CO ' 0123456789'. rs-del = CONV i( lv_d ). ENDIF.
    " Resume the named subscription when it exists (no "already exists"
    " failure), else create it. The name travels unstated: DELTA resumes an
    " identity, FULL mints unique-per-scan names.
    find_subscription( EXPORTING iv_cds = is_state-source_from
                                 iv_sub = zcl_erpl_rev_delta=>ape_sub_name( is_state-subscriber_process )
                       IMPORTING ev_id = DATA(lv_subid) ev_error = rs-error ).
    IF rs-error IS NOT INITIAL. RETURN. ENDIF.
    " A missing subscription means this cycle creates it: pre-data quiet is
    " then preparation (warn-bound), not an established drained stream (K).
    DATA(lv_created) = xsdbool( lv_subid IS INITIAL ).
    DATA(ls_g) = zcl_erpl_rev_delta=>plan_json( iv_action = 'APE_GRAPH' iv_target = is_state-target
                            iv_params = |\{"subscription_name":"{ zcl_erpl_rev_delta=>ape_sub_name( is_state-subscriber_process ) }",| &&
                                        |\{"subscription_id":"{ lv_subid }"\}| ).
    IF ls_g-error IS NOT INITIAL. rs-error = ls_g-error. RETURN. ENDIF.
    DATA(lv_graph) = ls_g-json.
    IF lv_graph IS INITIAL.
      rs-error = 'APE_GRAPH returned no graph and no reason'.
      RETURN.
    ENDIF.
    DATA lv_uuid TYPE char32.
    DATA lt_cmsg TYPE dhape_t_graph_msg.
    CALL FUNCTION 'DHAPE_GRAPH_MANAGER'
      EXPORTING iv_mode = 'C' iv_appid = 'ERPL_REV' iv_graph = lv_graph
      IMPORTING ev_graph_uuid = lv_uuid et_msg = lt_cmsg.
    lv_uuid = harvest_uuid( it_msg = lt_cmsg iv_uuid = lv_uuid ).
    IF lv_uuid IS INITIAL.
      READ TABLE lt_cmsg INTO DATA(ls_cm) INDEX 1.
      rs-error = |graph create failed: { COND string( WHEN sy-subrc = 0 THEN ls_cm-text
                                                      ELSE 'no uuid, no message' ) }|.
      RETURN.
    ENDIF.
    " A replication stream never ends: K consecutive ROWLESS roundtrips mean
    " "nothing more right now" (ADR-3) -- idle or drained, both end clean. An
    " idle stream's Element lastBatch terminator is one such rowless poll, NOT
    " an exit (exiting on it ends the cycle before lagging CDC changes arrive;
    " the m4 carry proved it). Merges commit per package, so any exit below
    " loses nothing; the subscription position is the resume point.
    " K = 3 rowless polls ends a drained stream and 36 pre-data polls bound
    " preparation; both live in ape_poll_state now, this cap stays absolute.
    CONSTANTS lc_poll_cap TYPE i VALUE 360.
    DATA: lt_in TYPE dhape_t_graph_port, lt_nothing TYPE dhape_t_graph_msg,
          lt_pmsg TYPE dhape_t_graph_msg, lt_eport TYPE dhape_t_graph_port.
    " Seed the package counter past the merged position: the recover above
    " may have advanced spill_batch, so the entry snapshot is stale --
    " re-read. A counter restarted at 0 would collide with surviving spill
    " rows (a kill between spill and merge would then replay nothing), and
    " the server refuses such batches loudly; counting past the position
    " keeps every index unique within the generation. The clean-end purge
    " returns the position to -1, so ordinary cycles still count 0, 1, ....
    DATA(ls_fresh) = zcl_erpl_rev_delta=>state( is_state-target ).
    IF ls_fresh-target IS INITIAL.
      rs-error = |APE DELTA { is_state-target }: state lost mid-cycle, cannot seed batch counter|.
      stop_graph( lv_uuid ).
      RETURN.
    ENDIF.
    DATA(lv_post) = ls_fresh-spill_batch + 1.
    DATA: lv_polls TYPE i VALUE 0, lv_empty TYPE i VALUE 0,
          lv_poll TYPE i VALUE 0.
    " Stream rows seen (never replay rows): flips pre-data preparation rules
    " to post-data K rules. Per-poll reset does not apply -- once data has
    " streamed, the cycle is post-data for good.
    DATA lv_got TYPE abap_bool VALUE abap_false.
    WHILE abap_true = abap_true.
      lv_polls = lv_polls + 1.
      " Per-poll reset, NOT a loop-local DATA: ABAP creates a loop-local data
      " object once, so a VALUE initialisation inside the loop would keep the
      " first posted poll's row count forever -- lv_empty would pin at 0 and
      " the K rowless exit below could never fire (the M4B restore looped 92
      " rowless polls on exactly this).
      lv_poll = 0.
      CLEAR lt_in.
      APPEND VALUE #( graph_uuid = lv_uuid port_number = 0 direction = 'O'
                      port_status = 'R' ) TO lt_in.
      CLEAR lt_eport. CLEAR lt_pmsg.
      CALL FUNCTION 'DHAPE_GRAPH_ROUNDTRIP'
        EXPORTING iv_graph_uuid = lv_uuid it_port = lt_in it_msg = lt_nothing
        IMPORTING et_port = lt_eport et_msg = lt_pmsg.
      LOOP AT lt_pmsg INTO DATA(ls_pm) WHERE ( type = 'E' OR type = 'F' OR type = 'A' ).
        rs-error = |engine: { ls_pm-text }|.
      ENDLOOP.
      IF rs-error IS NOT INITIAL. EXIT. ENDIF.
      " Rows, not packages: terminators and control envelopes forward zero
      " rows and count as empty. ev_done is ignored (see above): it arrives
      " on every idle poll.
      LOOP AT lt_eport INTO DATA(ls_ep).
        IF ls_ep-port_data IS INITIAL. CONTINUE. ENDIF.
        send_package( EXPORTING iv_target = is_state-target iv_package = ls_ep-port_data
                           iv_batch = lv_post
                 IMPORTING ev_rows = DATA(lv_pr) ev_ins = DATA(lv_pi) ev_del = DATA(lv_pd)
                           ev_done = DATA(lv_dd) ev_error = DATA(lv_e) ).
        IF lv_e IS NOT INITIAL. rs-error = lv_e. EXIT. ENDIF.
        lv_poll = lv_poll + lv_pr.
        lv_rows = lv_rows + lv_pr.
        rs-ins = rs-ins + lv_pi.
        rs-del = rs-del + lv_pd.
        lv_post = lv_post + 1.
      ENDLOOP.
      IF rs-error IS NOT INITIAL. EXIT. ENDIF.
      IF lv_poll > 0.
        lv_empty = 0.
        lv_got = abap_true.
      ELSE.
        lv_empty = lv_empty + 1.
      ENDIF.
      " Termination is the shared rule (FR-5): K rowless polls end a drained
      " stream, and pre-data empties never count toward K. A NEW subscription
      " that stays quiet only raises a WARNING: a drained established stream
      " must exit fast and clean -- erroring it would fail every idle cycle
      " on a quiet source (AC-3). The warning names the CDC jobs and stays
      " observable on the row; the exit stays clean and lossless (no handover
      " means the subscription position never moved). lv_got is stream rows
      " only: replay rows (lv_rows) must not flip a still-preparing graph to
      " post-data rules.
      zcl_erpl_rev_delta=>ape_poll_state(
        EXPORTING iv_got_data = lv_got iv_empty = lv_empty iv_polls = lv_polls
                  iv_prep_max = 0 iv_idle_max = 3 iv_idle_ok = abap_true
                  iv_warn_at = COND #( WHEN lv_created = abap_true THEN 36 ELSE 0 )
                  iv_new_sub = lv_created
        IMPORTING ev_done = DATA(lv_end) ev_warn = DATA(lv_prewarn) ).
      IF lv_prewarn = abap_true.
        zcl_erpl_rev_util=>query(
          |UPDATE _erpl_rev_delta_state SET last_warning='no stream data after { lv_polls } polls | &&
          |on a new subscription; check the CDC background jobs (S_DHCDC* authorisations)' | &&
          |WHERE target='{ q( is_state-target ) }'| ).
        EXIT.
      ENDIF.
      IF lv_end = abap_true.
        EXIT.
      ENDIF.
      IF lv_polls >= lc_poll_cap.
        " Runaway backstop: a constantly-written source streams forever.
        " Exiting is lossless (per-package commits + subscription position),
        " the next cycle resumes where this one stopped.
        EXIT.
      ENDIF.
      zcl_erpl_rev_util=>query(
        |UPDATE _erpl_rev_delta_state SET lease_ts=now() | &&
        |WHERE target='{ q( is_state-target ) }'| ).
      IF lv_empty = 0.
        WAIT UP TO 2 SECONDS.
      ELSE.
        WAIT UP TO 10 SECONDS.
      ENDIF.
    ENDWHILE.
    " Stop, but keep the subscription: position IS the subscription (HLD §4).
    stop_graph( lv_uuid ).
    IF rs-error IS NOT INITIAL. RETURN. ENDIF.
    " Clean end: the spill is garbage (every spilled batch merged). Best
    " effort -- a missed purge replays idempotently next cycle, it never loses.
    " (Received into a dummy: a functional call's return cannot be discarded.)
    DATA(ls_purge) = zcl_erpl_rev_delta=>plan_json( iv_action = 'APE_PURGE' iv_target = is_state-target ).
    rs-rows = lv_rows.
    GET TIME STAMP FIELD DATA(lv_ts).
    rs-wm = condense( |{ lv_ts }| ).
  ENDMETHOD.

  METHOD send_package.
    DATA: lv_rows TYPE string, lv_ins TYPE string, lv_upd TYPE string,
          lv_del TYPE string, lv_done TYPE string.
    DATA lv_msg TYPE c LENGTH 255.
    CLEAR: ev_rows, ev_ins, ev_upd, ev_del, ev_error.
    ev_done = abap_false.
    CALL FUNCTION 'Z_DUCKDB_APE_RUN' DESTINATION zcl_erpl_rev_util=>gv_dest
      EXPORTING iv_target      = CONV string( iv_target )
                iv_package     = iv_package
                iv_batch_index = CONV string( iv_batch )
      IMPORTING ev_rows  = lv_rows
                ev_ins   = lv_ins
                ev_upd   = lv_upd
                ev_del   = lv_del
                ev_done  = lv_done
                ev_error = ev_error
      EXCEPTIONS system_failure = 1 MESSAGE lv_msg
                 communication_failure = 2 MESSAGE lv_msg
                 OTHERS = 3.
    IF sy-subrc <> 0.
      ev_error = |RFC subrc={ sy-subrc } { lv_msg }|.
      RETURN.
    ENDIF.
    IF ev_error IS NOT INITIAL. RETURN. ENDIF.
    IF lv_rows CO ' 0123456789'. ev_rows = CONV i( lv_rows ). ENDIF.
    IF lv_ins CO ' 0123456789'. ev_ins = CONV i( lv_ins ). ENDIF.
    IF lv_upd CO ' 0123456789'. ev_upd = CONV i( lv_upd ). ENDIF.
    IF lv_del CO ' 0123456789'. ev_del = CONV i( lv_del ). ENDIF.
    ev_done = xsdbool( lv_done = 'X' ).
  ENDMETHOD.

  METHOD stop_graph.
    " A throwing stop out of cleanup would fail a cycle whose data already
    " merged -- and a retry would then re-run the whole scan.
    TRY.
        DATA lt_m TYPE dhape_t_graph_msg.
        CALL FUNCTION 'DHAPE_GRAPH_MANAGER'
          EXPORTING iv_mode = 'S' iv_appid = 'ERPL_REV' iv_graph_uuid = iv_uuid
          IMPORTING et_msg = lt_m.
      CATCH cx_root ##NO_HANDLER.
    ENDTRY.
  ENDMETHOD.

  METHOD check_seed_shape.
    IF is_state-columns IS INITIAL. RETURN. ENDIF.
    DATA(ls) = zcl_erpl_rev_util=>query(
      |SELECT lower(column_name) AS c FROM duckdb_columns() | &&
      |WHERE lower(table_name) = '{ q( to_lower( CONV string( is_state-target ) ) ) }'| ).
    IF ls-error IS NOT INITIAL. rv_error = ls-error. RETURN. ENDIF.
    IF ls-row_count = 0. RETURN. ENDIF.  " no table yet: the seed DDL builds it
    TYPES: BEGIN OF ty_c, c TYPE string, END OF ty_c.
    DATA lt_have TYPE STANDARD TABLE OF ty_c WITH EMPTY KEY.
    /ui2/cl_json=>deserialize( EXPORTING json = ls-rows CHANGING data = lt_have ).
    DATA lt_want TYPE SORTED TABLE OF string WITH UNIQUE KEY table_line.
    LOOP AT is_desc-fields INTO DATA(ls_f).
      INSERT to_lower( CONV string( ls_f-name ) ) INTO TABLE lt_want.
    ENDLOOP.
    DATA lt_got TYPE SORTED TABLE OF string WITH UNIQUE KEY table_line.
    LOOP AT lt_have INTO DATA(ls_h).
      INSERT ls_h-c INTO TABLE lt_got.
    ENDLOOP.
    IF lt_want <> lt_got.
      rv_error = |target { is_state-target } carries a different column set than registered | &&
                 |({ is_state-columns }); drop and re-register to change the column set|.
    ENDIF.
  ENDMETHOD.

  METHOD erase_for_graph.
    " The subscription id lives by the graph that created it; without it there
    " is nothing to erase (a create that never ran, or an engine that names
    " things differently -- both are best-effort exits, not errors).
    TRY.
        SELECT SINGLE subscription_id FROM dhape_subscr
          WHERE graph_uuid = @iv_uuid INTO @DATA(lv_id).
        IF sy-subrc <> 0 OR lv_id IS INITIAL. RETURN. ENDIF.
        " Best-effort and reportless here (FR-4): the witness only matters
        " where a message is produced (drop). Received into a dummy: a
        " functional call's return cannot be discarded.
        DATA(lv_erase_ok) = erase( lv_id ).
      CATCH cx_root ##NO_HANDLER.
    ENDTRY.
  ENDMETHOD.

  METHOD erase.
    " The eraser graph shape is erpl's verified one (ape_subscriptions.cpp):
    " every reader-family id key must be present, only cdsSubscrID is read.
    DATA(lv_json) =
      `{"Attributes":{"graphid":"erpl_rev_erase","protocol":"v6",` &&
      `"graphkind":"user","multiplicity":"1"},` &&
      `"Processes":{"eraser":{"Component":"com.sap.abap.subscr.eraser.v1",` &&
      `"Metadata":{"Config":{"readerObj":"CDS Views","allSubscrID":"",` &&
      `"tablesSubscrID":"","cdsSubscrID":"` && iv_subid &&
      `","odpSubscrID":""}}}},` &&
      `"Connections":[],"Outports":{"0":{"Process":"eraser","Port":"out",` &&
      `"Metadata":{"portNumber":0,"type":"string"}}},"vTypes":{}}`.
    " Witness, not hope: every engine message on the eraser graph is
    " scanned for E/F/A (the erpl_ape rule the poll loops live by), and when
    " the caller names the subscription a post re-lookup must no longer find
    " it. Anything else -- create failure, engine complaint, lookup residue,
    " exception -- returns false ("unverified"), never raises.
    rv_erased = abap_false.
    TRY.
        DATA lv_uuid TYPE char32.
        DATA lt_m TYPE dhape_t_graph_msg.
        CALL FUNCTION 'DHAPE_GRAPH_MANAGER'
          EXPORTING iv_mode = 'C' iv_appid = 'ERPL_REV' iv_graph = lv_json
          IMPORTING ev_graph_uuid = lv_uuid et_msg = lt_m.
        LOOP AT lt_m INTO DATA(ls_cm) WHERE ( type = 'E' OR type = 'F' OR type = 'A' ).
          EXIT.
        ENDLOOP.
        IF sy-subrc = 0 OR lv_uuid IS INITIAL. RETURN. ENDIF.
        DATA: lt_in TYPE dhape_t_graph_port, lt_nothing TYPE dhape_t_graph_msg,
              lt_pmsg TYPE dhape_t_graph_msg, lt_eport TYPE dhape_t_graph_port.
        DO 8 TIMES.
          CLEAR lt_in.
          APPEND VALUE #( graph_uuid = lv_uuid port_number = 0 direction = 'O'
                          port_status = 'R' ) TO lt_in.
          CLEAR lt_eport. CLEAR lt_pmsg.
          CALL FUNCTION 'DHAPE_GRAPH_ROUNDTRIP'
            EXPORTING iv_graph_uuid = lv_uuid it_port = lt_in it_msg = lt_nothing
            IMPORTING et_port = lt_eport et_msg = lt_pmsg.
          LOOP AT lt_pmsg INTO DATA(ls_pm) WHERE ( type = 'E' OR type = 'F' OR type = 'A' ).
            EXIT.
          ENDLOOP.
          IF sy-subrc = 0.
            CALL FUNCTION 'DHAPE_GRAPH_MANAGER'
              EXPORTING iv_mode = 'S' iv_appid = 'ERPL_REV' iv_graph_uuid = lv_uuid
              IMPORTING et_msg = lt_m.
            RETURN.
          ENDIF.
          WAIT UP TO 1 SECONDS.
        ENDDO.
        CALL FUNCTION 'DHAPE_GRAPH_MANAGER'
          EXPORTING iv_mode = 'S' iv_appid = 'ERPL_REV' iv_graph_uuid = lv_uuid
          IMPORTING et_msg = lt_m.
        rv_erased = abap_true.
        IF iv_cds IS NOT INITIAL AND iv_sub IS NOT INITIAL.
          find_subscription( EXPORTING iv_cds = iv_cds iv_sub = iv_sub
                             IMPORTING ev_id = DATA(lv_left) ev_error = DATA(lv_why) ).
          rv_erased = xsdbool( lv_left IS INITIAL AND lv_why IS INITIAL ).
        ENDIF.
      CATCH cx_root ##NO_HANDLER.
    ENDTRY.
  ENDMETHOD.

ENDCLASS.
