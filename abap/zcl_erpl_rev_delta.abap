CLASS zcl_erpl_rev_delta DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    " Delta (incremental) extraction engine. The ABAP side stays a thin reader:
    " it selects the changed rows with plain Open SQL and streams them through the
    " existing replicate()/MERGE path; the merge, the snapshot diff and ALL delta
    " state live in the C++/DuckDB server (_erpl_rev_delta_state, read/written via
    " Z_DUCKDB_QUERY — no new SAP Z table). Four methods, one merge engine:
    "   WATERMARK   - chg_col > wm (numeric high-water): keyed upsert.
    "   INSERT_ONLY - append-only source driven by CDHDR change numbers (2-step):
    "                 keyed upsert (the DDIC key dedups re-delivered rows).
    "   CHANGEDOC   - CDHDR(objectclas) feed -> business keys -> re-read source by
    "                 key -> keyed upsert (catches every change path; e.g. MARA/MAKT).
    "   SNAPSHOT    - full reload into <target>__snap + server-side anti-join merge
    "                 (the only path that reflects PHYSICAL deletes).
    " Every cycle is idempotent (key-based merge) and re-runnable; a per-target
    " lease prevents overlapping ticks. See docs/delta.md and HLD §3-§7.

    CONSTANTS c_lease_ttl TYPE i VALUE 600.   " a RUNNING lease older than this is stale

    TYPES: BEGIN OF ty_state,
             target      TYPE string,
             method      TYPE string,
             source_from TYPE string,
             keys        TYPE string,
             chg_col     TYPE string,
             wm_kind     TYPE string,   " NUMTS | TIMESTAMPL | DATETIME | DATE | INT
             time_col    TYPE string,   " DATETIME only: the TIMS half of the pair
             wm_value    TYPE string,
             safety_secs TYPE i,        " overlap in seconds, clock-based kinds
             safety_units TYPE i,       " overlap in values, counter kinds (INT)
             cadence     TYPE string,   " micro:<sec> | hourly | nightly | manual
             extra       TYPE string,   " JSON, e.g. {"objectclas":"MATERIAL"}
             " Three controls the server reads and nothing could write. The
             " change log itself, the load type the daemon schedules, and the
             " escape hatch the reload refusal names in its own error message --
             " all reachable only by hand-written SQL until they were added
             " here. Exactly the failure the comment in register() warns about.
             " TRI-STATE, and string rather than abap_bool for exactly that
             " reason: 'true', 'false', or empty meaning "the caller did not
             " say". abap_bool has no third value, so a re-registration that
             " never mentioned logging was indistinguishable from one that
             " asked for it off -- and silently turned it off.
             log_enabled       TYPE string,      " keep a per-target change log
             load_type_default TYPE string,      " D | F | I | L; F and L are one-shot
             allow_empty_reload TYPE string,     " let a reload empty the target
             " APE registration (BRD FR-1): the named SAP-side subscription plus
             " the graph knobs. chunk_size 0 = engine default. The driver maps
             " these by RTTI, so they travel the queue path from the day they
             " are added here.
             subscriber_process TYPE string,    " SAP-side subscription name
             chunk_size      TYPE i,             " graph package size, 0 = default
             wireformat      TYPE string,        " graph wire format
             " BR-8 column subset (CSV of stream field names, empty = all).
             " The seed shapes the target from it (keys the subset omits are
             " auto-kept, describe_table convention); changing it on an
             " existing target is refused at seed -- drop + re-register.
             columns         TYPE string,
             " DELTA crash position: the last merged spill batch (-1 = none).
             " run_ape_delta seeds its package counter from spill_batch + 1
             " AFTER the recover replay (which advances it), so indexes stay
             " unique across cycles; the server refuses any batch at/below
             " this position instead of silently losing it. ABAP i headroom
             " is not a concern: each clean purge returns the position to -1.
             spill_batch     TYPE i,
             " FR-2 release gate (ARS catalog, not XCO, not CDS_PUBLISHED).
             " allow_unreleased is INPUT, last_warning is register()'s answer:
             " never set last_warning by hand, it is rewritten on every call.
             allow_unreleased TYPE string,      " 'true' = accept unreleased API
             last_warning  TYPE string,         " WARN from the last register()
             status      TYPE string,
           END OF ty_state.

    TYPES: BEGIN OF ty_run,
             target  TYPE string,
             method  TYPE string,
             rows    TYPE i,
             ins     TYPE i,
             upd     TYPE i,
             del     TYPE i,
             wm      TYPE string,
             skipped TYPE abap_bool,
             " The server already committed this cycle: it advanced the
             " watermark, released the target and finished its own statistics
             " row, all inside one transaction. ABAP must then do NONE of those
             " again -- a second, unfenced UPDATE of wm_value can move the
             " watermark BACKWARDS if another cycle claimed the target in
             " between, and a second stats INSERT double-counts every run.
             server_committed TYPE abap_bool,
             error   TYPE string,
           END OF ty_run.
    TYPES tt_run TYPE STANDARD TABLE OF ty_run WITH EMPTY KEY.

    "! Register (or idempotently update) one delta target in _erpl_rev_delta_state.
    "! Enforces the granularity gate: a date-only change column (wm_kind=DATE)
    "! cannot run at micro cadence (set rv_error). Returns '' on success.
    CLASS-METHODS register
      IMPORTING is_state        TYPE ty_state
      RETURNING VALUE(rv_error) TYPE string.


    "! What the planning FM answered: the plan, or why there is none.
    "!
    "! Two fields rather than an empty string, because "no plan" and "the server
    "! refused, and here is why" are different things. Collapsing them cost the
    "! operator every reason a cycle was refused -- they all arrived as
    "! "BEGIN_CYCLE returned nothing".
    TYPES: BEGIN OF ty_plan_result,
             json  TYPE string,
             error TYPE string,
           END OF ty_plan_result.

    "! Call the server's planning FM. One function module, many actions, because
    "! the alternative is a new stub -- and a new upgrade event on every installed
    "! system -- per decision the server needs to make.
    CLASS-METHODS plan_json
      IMPORTING iv_action TYPE string
                iv_target TYPE string DEFAULT ''
                iv_params TYPE string DEFAULT ''
      RETURNING VALUE(rs) TYPE ty_plan_result.

    "! One scalar out of a flat JSON object the server produced.
    CLASS-METHODS jstr
      IMPORTING iv_json   TYPE string
                iv_key    TYPE string
      RETURNING VALUE(rv) TYPE string.

    "! The STRINGS of a JSON array, unescaped, as a table.
    "!
    "! Splitting the raw token on a separator does not work for the values that
    "! need it most: a CREATE TRIGGER body is full of commas and quoted
    "! identifiers, so a naive split produces fragments that are not SQL. This
    "! walks the array honouring backslash escapes.
    CLASS-METHODS jarr_items
      IMPORTING iv_json TYPE string
                iv_key  TYPE string
      RETURNING VALUE(rt) TYPE string_table.

    "! The operator monitor's rows: one per target, worst first.
    "!
    "! Reads erpl_rev_targets -- the SAME view the CLI, the TUI and the metrics
    "! endpoint read. Four surfaces over one definition of "healthy". A second
    "! query here would be a second opinion, and the two would disagree the
    "! first time either changed.
    CLASS-METHODS monitor_rows
      RETURNING VALUE(rs) TYPE zcl_erpl_rev_util=>ty_query.

    "! The one-row health summary, including whether the daemon is beating.
    "! "Nothing is replicating" is usually the daemon rather than the targets.
    CLASS-METHODS monitor_health
      RETURNING VALUE(rs) TYPE zcl_erpl_rev_util=>ty_query.

    "! One JSON ARRAY token out of a flat object, returned verbatim including
    "! its brackets. jstr stops at the first quote and cannot carry a list.
    CLASS-METHODS jarr
      IMPORTING iv_json   TYPE string
                iv_key    TYPE string
      RETURNING VALUE(rv) TYPE string.

    "! Read the full config+state row for a target ('' target => not registered).
    CLASS-METHODS state
      IMPORTING iv_target    TYPE csequence
      RETURNING VALUE(rs)    TYPE ty_state.

    "! Advance the watermark + rows + last_run_ts and set status back to IDLE.
    CLASS-METHODS commit
      IMPORTING iv_target TYPE csequence
                iv_wm     TYPE string
                iv_rows   TYPE i.

    "! Try to take the per-target lease. False if another cycle holds a FRESH
    "! RUNNING lease (< c_lease_ttl old); a stale lease is reclaimed.
    CLASS-METHODS try_lease
      IMPORTING iv_target    TYPE csequence
      RETURNING VALUE(rv_ok) TYPE abap_bool.

    "! Release the lease, recording final status + last_error.
    CLASS-METHODS release
      IMPORTING iv_target TYPE csequence
                iv_status TYPE string DEFAULT 'IDLE'
                iv_error  TYPE string DEFAULT ''.

    "! Run ONE delta cycle for a target: lease -> dispatch by method -> commit ->
    "! release. rs-skipped=X when the lease is held by another cycle.
    "! One cycle. iv_load_type selects which of the four a run is:
    "!   D delta (default) - the bounded window
    "!   F full reload, watermark untouched - a data repair, not a re-seed
    "!   I init without data - adopt a position, transfer nothing
    "!   L init + full load
    CLASS-METHODS run
      IMPORTING iv_target    TYPE csequence
                iv_load_type TYPE csequence DEFAULT 'D'
      RETURNING VALUE(rs)    TYPE ty_run.

    "! Targets currently DUE (cadence elapsed since last_run_ts, lease free).
    "! cadence='manual' is never due. Used by the Z_ERPL_REV_DELTA job loop.
    CLASS-METHODS due
      RETURNING VALUE(rt) TYPE string_table.

    "! Run one tick: every due target, in order. Returns one ty_run per target.
    CLASS-METHODS run_due
      RETURNING VALUE(rt) TYPE tt_run.

    "! Drop a target (FR-9): erase the SAP-side subscription when the target
    "! has one, then delete the local state row and its spill (a spill without
    "! state is orphaned: RECOVER refuses unregistered targets). Refuses when a
    "! cycle holds a fresh RUNNING lease. The final delete carries that
    "! predicate itself, so a cycle starting mid-drop loses atomically (drop
    "! refused, row survives) instead of interleaving. Idempotent: unknown
    "! targets report, they do not fail. The DuckDB target table itself stays
    "! (data retention is the operator's call, not the drop's). 'ERROR:'
    "! prefix on failure, following schedule().
    CLASS-METHODS drop
      IMPORTING iv_target    TYPE csequence
      RETURNING VALUE(rv_msg) TYPE string.

    "! Current CDHDR high-water for an object class as 14-char YYYYMMDDHHMMSS
    "! (latest UDATE+UTIME). Use it to seed a CHANGEDOC/INSERT_ONLY watermark so the
    "! first cycle only picks up changes made AFTER registration.
    CLASS-METHODS cdhdr_highwater
      IMPORTING iv_cls    TYPE csequence
      RETURNING VALUE(rv) TYPE string.

    "! Evaluate a single-cell numeric DuckDB query (e.g. SELECT count(*) ...) and
    "! return the integer value. (query()'s row_count is the #result-rows, not the
    "! cell value, so a count needs the cell parsed out of the rows JSON.)
    CLASS-METHODS scalar
      IMPORTING iv_sql    TYPE string
      RETURNING VALUE(rv) TYPE i.

    "! Thin wrapper over the Z_DUCKDB_SNAPSHOT_MERGE FM (server anti-join merge).
    CLASS-METHODS snapshot_merge
      IMPORTING iv_target TYPE csequence
                iv_staging TYPE csequence
                iv_keys    TYPE string
      EXPORTING ev_ins     TYPE i
                ev_upd     TYPE i
                ev_del     TYPE i
                ev_error   TYPE string.

    "! Install (or remove) the periodic SAP background job that drives the sync —
    "! the supported way to run delta on a cron. It schedules report Z_ERPL_REV_DELTA
    "! (one tick = run_due, i.e. every DUE target) to start now and repeat every
    "! iv_minutes minutes; one tick at the finest period gates each target by its own
    "! `cadence`. Any existing job of the same name is removed first, so calling it
    "! again just re-times it. iv_remove=X removes it and does not reschedule.
    "! NB: a SAP background-job period is >= 1 minute; for sub-minute cadence use the
    "! report's loop mode (p_loop) or an external trigger. Returns a status line.
    CLASS-METHODS schedule
      IMPORTING iv_minutes TYPE i DEFAULT 1
                iv_remove  TYPE abap_bool DEFAULT abap_false
      RETURNING VALUE(rv_msg) TYPE string.

    "! Period in MINUTES implied by a cadence string (micro:N -> N/60, hourly->60,
    "! nightly->1440, manual/unknown->0). Used to derive the heartbeat-job period from
    "! a target's chosen refresh interval, so one setting drives both.
    CLASS-METHODS cadence_minutes
      IMPORTING iv_cadence TYPE csequence
      RETURNING VALUE(rv)  TYPE i.

    "! Pure poll-termination rule shared by both APE loops (W4/W5). PUBLIC
    "! so headless probes (and operators) can exercise it without an engine.
    "! Pre-data polls are preparation: iv_prep_max bounds them with an error
    "! (FULL -- without lastBatch nothing merged, so clean would lie), while
    "! iv_warn_at only RAISES ev_warn (DELTA on a new subscription -- a quiet
    "! established stream must stay a fast clean exit, never an error, or
    "! every idle cycle on a drained source would fail; AC-3). Post-data
    "! rowless polls end the scan after iv_idle_max -- cleanly when iv_idle_ok
    "! (DELTA K) or as an error (FULL stall). A RESUMED subscription
    "! (iv_new_sub initial) ends pre-data quiet with the same K rule: its
    "! position is
    "! established, so quiet means drained, not preparing. A new subscription
    "! never ends pre-data clean -- its first quiet past iv_warn_at warns
    "! instead. Zero disables a bound.
    CLASS-METHODS ape_poll_state
      IMPORTING iv_got_data TYPE abap_bool
                iv_empty    TYPE i
                iv_polls    TYPE i
                iv_prep_max TYPE i
                iv_idle_max TYPE i
                iv_idle_ok  TYPE abap_bool
                iv_warn_at  TYPE i DEFAULT 0
                iv_new_sub  TYPE abap_bool DEFAULT abap_false
      EXPORTING ev_done    TYPE abap_bool
                ev_timeout TYPE abap_bool
                ev_warn    TYPE abap_bool.

  PRIVATE SECTION.

    "! SQL string-literal escaping (single quotes doubled).
    CLASS-METHODS q IMPORTING iv TYPE csequence RETURNING VALUE(rv) TYPE string.
    "! Parse the extra-JSON objectclas (CHANGEDOC/INSERT_ONLY driver class).
    CLASS-METHODS objectclas IMPORTING iv_extra TYPE string RETURNING VALUE(rv) TYPE string.
    "! Current max(chg_col) of a (numeric-watermark) source, as text.
    CLASS-METHODS source_max
      IMPORTING is_state     TYPE ty_state
      RETURNING VALUE(rv)    TYPE string.
    "! The four dispatch implementations (each returns rows/ins/upd/del/wm/error).
    CLASS-METHODS run_watermark   IMPORTING is_state     TYPE ty_state
                                            iv_load_type TYPE string DEFAULT 'D'
                                  RETURNING VALUE(rs)    TYPE ty_run.
    CLASS-METHODS run_changedoc   IMPORTING is_state TYPE ty_state RETURNING VALUE(rs) TYPE ty_run.
    CLASS-METHODS run_insert_only IMPORTING is_state TYPE ty_state RETURNING VALUE(rs) TYPE ty_run.
    CLASS-METHODS run_snapshot    IMPORTING is_state TYPE ty_state RETURNING VALUE(rs) TYPE ty_run.
    "! One APE FULL scan (seed path): seed the target, run a DHAPE initial load
    "! in THIS session (affinity by construction), forward every PORT_DATA
    "! envelope to Z_DUCKDB_APE_RUN, and let the server reconcile on lastBatch.
    "! rs-rows = staged rows, ins/upd/del = reconcile verdict. A scan ending
    "! without lastBatch is an error and leaves the target untouched (the server
    "! only merges on lastBatch). Cleanup (stop, subscription erase) is
    "! best-effort and never fails the cycle (HLD FR-4).
    CLASS-METHODS run_ape_full IMPORTING is_state TYPE ty_state RETURNING VALUE(rs) TYPE ty_run.
    "! Thin wrapper over the Z_DUCKDB_APE_RUN FM (per-package server endpoint).
    CLASS-METHODS ape_run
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
    CLASS-METHODS ape_stop IMPORTING iv_uuid TYPE csequence.
    "! Seed shape check (BR-8): when the registration pins a column subset,
    "! an EXISTING target must already carry exactly the described field set
    "! (subset + auto-kept keys). A mismatch means the column set changed
    "! since the target was built -- refuse loudly (drop + re-register)
    "! instead of merging into the wrong shape. Full-width targets (no
    "! columns registered) are unchecked: sources evolve, and IF NOT EXISTS
    "! keeps today's behavior there.
    CLASS-METHODS ape_check_seed_shape
      IMPORTING is_state TYPE ty_state
                is_desc  TYPE zcl_erpl_rev_util=>ty_desc
      RETURNING VALUE(rv_error) TYPE string.
    "! Best-effort subscription erase for a finished FULL scan (FR-4): look the
    "! id up by graph and run the eraser graph. Never sets the caller's error.
    CLASS-METHODS ape_erase_for_graph IMPORTING iv_uuid TYPE csequence.
    "! Best-effort subscription erase by id (FR-9/BR-5): run the eraser graph
    "! and WITNESS it. Returns true only when the engine raised no E/F/A
    "! across create + drain AND (when iv_cds/iv_sub name the subscription) a
    "! post re-lookup no longer finds it. Never raises: false means
    "! "unverified", and the caller reports it as such instead of claiming an
    "! erase it never saw.
    CLASS-METHODS ape_erase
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
    CLASS-METHODS run_ape_delta IMPORTING is_state TYPE ty_state RETURNING VALUE(rs) TYPE ty_run.
    "! The engine's own retention procedure (protocol §13): flip session-less
    "! running graphs to stopped so they stop wedging subscriptions. Fail-closed
    "! with a telling error: an unrun GC leaves the wedge a cycle would trip on.
    CLASS-METHODS ape_gc RETURNING VALUE(rv_error) TYPE string.
    "! The subscription name in SAP. Another server than ERPL_REV adds what
    "! follows ERPL_REV_ in its name, so that two servers never share one.
    CLASS-METHODS ape_sub_name
      IMPORTING iv        TYPE csequence
      RETURNING VALUE(rv) TYPE string.
    "! Subscription id for (cds, subscriber_process) via the subscr.reader
    "! admin graph (verified shape, erpl ape_subscriptions.cpp). '' = none:
    "! the caller creates New. Only Replication-mode subscriptions resume (a
    "! wrong-mode resume inherits server-side state, protocol §13).
    CLASS-METHODS ape_find_subscription
      IMPORTING iv_cds TYPE csequence
                iv_sub TYPE csequence
      RETURNING VALUE(rv_id) TYPE string.
    "! Harvest a created graph's uuid: ev_graph_uuid when the engine fills it,
    "! else the "Graph UUID is <32 hex>." message text (this release leaves the
    "! export empty). '' = the create failed, read the messages instead.
    CLASS-METHODS ape_harvest_uuid
      IMPORTING it_msg TYPE dhape_t_graph_msg
                iv_uuid TYPE char32
      RETURNING VALUE(rv_uuid) TYPE char32.
    "! CDHDR change feed since a 14-char YYYYMMDDHHMMSS watermark: change numbers,
    "! object ids, and the new high-water (max udate+utime). cls = OBJECTCLAS.
    CLASS-METHODS cdhdr_feed
      IMPORTING iv_cls     TYPE csequence
                iv_wm      TYPE string
      EXPORTING et_changenr TYPE string_table
                et_objectid TYPE string_table
                ev_new_wm   TYPE string.
ENDCLASS.

CLASS zcl_erpl_rev_delta IMPLEMENTATION.

  METHOD q.
    rv = iv.
    REPLACE ALL OCCURRENCES OF `'` IN rv WITH `''`.
  ENDMETHOD.

  METHOD objectclas.
    IF iv_extra IS INITIAL. RETURN. ENDIF.
    TYPES: BEGIN OF ty_x, objectclas TYPE string, END OF ty_x.
    DATA ls_x TYPE ty_x.
    TRY.
        /ui2/cl_json=>deserialize( EXPORTING json = iv_extra CHANGING data = ls_x ).
      CATCH cx_root ##NO_HANDLER.
    ENDTRY.
    rv = ls_x-objectclas.
  ENDMETHOD.

  METHOD register.
    " Granularity gate: a date-only change column cannot be sub-hourly (HLD §7).
    IF is_state-wm_kind = 'DATE' AND is_state-cadence CP 'micro:*'.
      rv_error = |granularity gate: wm_kind=DATE cannot use cadence { is_state-cadence }|.
      RETURN.
    ENDIF.
    " Keys are not optional. Every merge, every delete anti-join and every log
    " op is keyed, so a keyless registration produces a cycle that cannot merge
    " and a reload whose delete accounting renders as a broken predicate. The
    " trigger tier already refuses this at registration; so does this one now.
    IF is_state-keys IS INITIAL.
      rv_error = |keys are required: a cycle merges, deletes and logs by key|.
      RETURN.
    ENDIF.
    IF is_state-load_type_default IS NOT INITIAL AND
       is_state-load_type_default <> 'D' AND is_state-load_type_default <> 'F' AND
       is_state-load_type_default <> 'I' AND is_state-load_type_default <> 'L'.
      rv_error = |unknown load type { is_state-load_type_default }; expected D, F, I or L|.
      RETURN.
    ENDIF.
    " Cross-checked against the METHOD, here, where it is a typo an operator can
    " still fix. Accepted, it becomes a target the planner hands an impossible
    " load type on every due tick -- refused each time, and until the refusal
    " learned to block, never backed off.
    IF is_state-load_type_default IS NOT INITIAL AND is_state-load_type_default <> 'D' AND
       is_state-method <> 'WATERMARK'.
      rv_error = |load type { is_state-load_type_default } is not implemented for | &&
                 |method { is_state-method }; only WATERMARK targets support one|.
      RETURN.
    ENDIF.
    " APE static rules (BRD FR-1/FR-2, NFR-2). Defense in depth behind the CLI
    " validator: the queue path reaches register() without passing through it.
    " The FR-2 probes run here -- before any state is written -- so a target
    " that can never run is refused at registration, not at the first cycle.
    IF is_state-method = 'APE_FULL' OR is_state-method = 'APE_DELTA'.
      IF is_state-subscriber_process IS INITIAL.
        rv_error = |APE registration requires subscriber_process: the named | &&
                   |SAP-side subscription the cycle resumes|.
        RETURN.
      ENDIF.
      " Two targets or two servers must not resume, or erase, one subscription.
      " Only a new name is refused: what a target already holds keeps working.
      IF is_state-subscriber_process <> state( is_state-target )-subscriber_process.
        DATA(lv_new) = is_state-subscriber_process.
        " ape_sub_name puts __ before the server's part, so no other name may hold it.
        IF lv_new CS '__'.
          rv_error = |subscriber_process { lv_new } holds __, which | &&
                     |separates the server's part: SALES__QA is SALES of the server ERPL_REV_QA|.
          RETURN.
        ENDIF.
        DATA(ls_same) = zcl_erpl_rev_util=>query(
          |SELECT target FROM _erpl_rev_delta_state WHERE method IN ('APE_FULL','APE_DELTA') | &&
          |AND upper(subscriber_process)=upper('{ q( lv_new ) }') | &&
          |AND upper(source_from)=upper('{ q( is_state-source_from ) }') | &&
          |AND target<>'{ q( is_state-target ) }'| ).
        IF ls_same-error IS INITIAL AND ls_same-row_count > 0.
          TYPES: BEGIN OF ty_same, target TYPE string, END OF ty_same.
          DATA lt_same TYPE STANDARD TABLE OF ty_same WITH EMPTY KEY.
          /ui2/cl_json=>deserialize( EXPORTING json = ls_same-rows CHANGING data = lt_same ).
          READ TABLE lt_same INTO DATA(ls_first) INDEX 1.
          rv_error = |{ lv_new } is already the subscriber name of target | &&
                     |{ ls_first-target } for { is_state-source_from }|.
          RETURN.
        ENDIF.
      ENDIF.
      IF zcl_erpl_rev_util=>gv_dest <> 'ERPL_REV' AND
         strlen( ape_sub_name( is_state-subscriber_process ) ) > 30.
        rv_error = |subscriber_process with the server's part, | &&
                   |{ ape_sub_name( is_state-subscriber_process ) }, is longer than 30 characters|.
        RETURN.
      ENDIF.
      IF is_state-cadence CP 'micro:*'.
        rv_error = |cadence { is_state-cadence } is refused for APE methods: | &&
                   |graph preparation alone takes tens of seconds (NFR-2)|.
        RETURN.
      ENDIF.
      " Gate 4 writes its WARN here; the INSERT below renders it. Declared up
      " front because ABAP sees a DATA only below its declaration.
      DATA lv_warn TYPE string.
      " Gate 1: APE/DHAPE present on this system at all.
      DATA lv_apev TYPE char30.
      TRY.
          CALL FUNCTION 'DHAPE_GRAPH_VERSION'
            EXPORTING iv_version = ''
            IMPORTING ev_version = lv_apev.
        CATCH cx_root INTO DATA(lx_ape).
          rv_error = |this system has no APE/DHAPE engine, so APE_FULL/APE_DELTA | &&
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
      DATA(lv_otype) = jstr( iv_json = lv_ape_def iv_key = 'OBJECTTYPE' ).
      IF lv_ape_http <> 200 OR lv_otype <> 'CDS'.
        rv_error = |{ is_state-source_from } is not a CDS view (OBJECTTYPE=| &&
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
          rv_error = |cannot read annotations of { is_state-source_from }: | &&
                     |{ lx_ape_an->get_text( ) }|.
          RETURN.
      ENDTRY.
      READ TABLE lt_ape_av INDEX 1 INTO DATA(ls_ape_av).
      DATA(lv_ape_en) = condense( CONV string( ls_ape_av ) ).
      TRANSLATE lv_ape_en TO UPPER CASE.
      IF sy-subrc <> 0 OR lv_ape_en <> 'TRUE'.
        rv_error = |{ is_state-source_from } lacks | &&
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
            rv_error = |cannot read delta annotations of { is_state-source_from }: | &&
                       |{ lx_ape_ac->get_text( ) }|.
            RETURN.
        ENDTRY.
        READ TABLE lt_ape_ac INDEX 1 INTO DATA(ls_ape_ac).
        DATA(lv_ape_ac) = condense( CONV string( ls_ape_ac ) ).
        TRANSLATE lv_ape_ac TO UPPER CASE.
        IF sy-subrc <> 0 OR lv_ape_ac <> 'TRUE'.
          rv_error = |{ is_state-source_from } is not enabled for replication, | &&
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
      SELECT SINGLE releasestate FROM i_apisforclouddevelopment
        WHERE releasedobjecttype = 'CDS_STOB'
          AND releasedobjectname = @lv_ape_entity
        INTO @lv_ape_relstate.
      IF sy-subrc <> 0 OR lv_ape_relstate <> 'RELEASED'.
        IF is_state-allow_unreleased = 'true'.
          lv_warn = |WARN: { is_state-source_from } is not a C1-RELEASED API | &&
                    |(state={ COND string( WHEN sy-subrc = 0 THEN lv_ape_relstate
                                           ELSE 'unreleased' ) }); | &&
                    |--allow-unreleased accepted, extraction runs unprotected|.
        ELSE.
          rv_error = |{ is_state-source_from } is not a C1-RELEASED API | &&
                     |(state={ COND string( WHEN sy-subrc = 0 THEN lv_ape_relstate
                                            ELSE 'unreleased' ) }); | &&
                     |APE methods extract released APIs only -- re-register | &&
                     |with --allow-unreleased to override (logged)|.
          RETURN.
        ENDIF.
      ENDIF.
    ENDIF.
    " Gate 5: the BR-8 column subset resolves against the source at plan
    " time (AC-4). describe_table is the single authority: unknown names
    " fail here, keys the subset omits are auto-kept (SLT convention), and
    " the same field set shapes the seed target below. The DDL is built but
    " never executed here -- registration writes intent, cycles build.
    IF is_state-columns IS NOT INITIAL.
      IF is_state-method <> 'APE_FULL' AND is_state-method <> 'APE_DELTA'.
        rv_error = |columns is an APE-only knob ({ is_state-method } has no registered column set; | &&
                   |use the read path's own column selection or switch to an APE method)|.
        RETURN.
      ENDIF.
      DATA(ld_cols) = zcl_erpl_rev_util=>describe_table(
        iv_tab = is_state-source_from iv_target = '__ape_col_probe__'
        iv_columns = is_state-columns ).
      IF ld_cols-error IS NOT INITIAL.
        rv_error = |{ is_state-source_from }: { ld_cols-error }|.
        RETURN.
      ENDIF.
    ENDIF.
    " `sync create` is CREATE-OR-UPDATE: re-running it on an existing target
    " updates it, and that is deliberate -- it is what makes registration
    " idempotent and scriptable.
    "
    " The rule that makes it safe: registration writes INTENT and never engine
    " state. Intent is what the operator asked for -- method, source, keys,
    " cadence, the flags. Engine state is what replication has since done:
    " wm_value after the first cycle, status, fail_count, active_run_id,
    " one_shot_spent, rows_applied. Those have exactly one writer each, and it
    " is not this method.
    "
    " Three defects came from that rule being implicit rather than stated. Any
    " column added below must be intent; anything else belongs to the engine and
    " is written where the engine decides it.
    "
    " And every column of intent is written here. A field added to ty_state but
    " forgotten in this statement is not a compile error and not a runtime error:
    " it simply arrives at the server as empty, and the feature that needed it
    " does nothing. time_col was exactly that -- a DATETIME target registered
    " cleanly, replicated its first batch, and then silently stopped, because the
    " server was comparing a pair whose time half it had never been told about.
    " Rendered before the statement: a multi-line COND inside a string template
    " is not a template any more.
    " NULL for "not said", which is what makes the coalescing upsert below mean
    " anything. These used to render 'false'/'false'/'D' for an unset field, so
    " every registration asserted all three whether the caller had mentioned
    " them or not -- and a re-registration for an unrelated reason silently
    " turned off a target's change log and cancelled its pending seed.
    DATA(lv_log) = COND string( WHEN is_state-log_enabled IS INITIAL THEN 'NULL'
                                WHEN is_state-log_enabled = 'true' THEN 'true' ELSE 'false' ).
    DATA(lv_aer) = COND string( WHEN is_state-allow_empty_reload IS INITIAL THEN 'NULL'
                                WHEN is_state-allow_empty_reload = 'true' THEN 'true'
                                ELSE 'false' ).
    " lv_warn (declared with the gates): empty unless gate 4 overrode, so a
    " clean re-registration clears the warning with the override.
    DATA(lv_lt)  = COND string( WHEN is_state-load_type_default IS INITIAL THEN 'NULL'
                                ELSE |'{ q( is_state-load_type_default ) }'| ).
    DATA(lv_sql) =
      |INSERT INTO _erpl_rev_delta_state | &&
      |(target,method,source_from,keys,chg_col,time_col,wm_kind,wm_value,| &&
      |safety_secs,safety_units,cadence,extra,log_enabled,load_type_default,| &&
      |allow_empty_reload,subscriber_process,chunk_size,wireformat,columns,| &&
      |allow_unreleased,last_warning,status) VALUES (| &&
      |'{ q( is_state-target ) }','{ q( is_state-method ) }','{ q( is_state-source_from ) }',| &&
      |'{ q( is_state-keys ) }','{ q( is_state-chg_col ) }',| &&
      |{ COND string( WHEN is_state-time_col IS INITIAL THEN 'NULL' ELSE |'{ q( is_state-time_col ) }'| ) },| &&
      |'{ q( is_state-wm_kind ) }',| &&
      |{ COND string( WHEN is_state-wm_value IS INITIAL THEN 'NULL' ELSE |'{ q( is_state-wm_value ) }'| ) },| &&
      |{ is_state-safety_secs },{ is_state-safety_units },'{ q( is_state-cadence ) }',| &&
      |{ COND string( WHEN is_state-extra IS INITIAL THEN 'NULL' ELSE |'{ q( is_state-extra ) }'| ) },| &&
      |{ lv_log },{ lv_lt },{ lv_aer },| &&
      |{ COND string( WHEN is_state-subscriber_process IS INITIAL THEN 'NULL' ELSE |'{ q( is_state-subscriber_process ) }'| ) },| &&
      |{ is_state-chunk_size },| &&
      |{ COND string( WHEN is_state-wireformat IS INITIAL THEN 'NULL' ELSE |'{ q( is_state-wireformat ) }'| ) },| &&
      |{ COND string( WHEN is_state-columns IS INITIAL THEN 'NULL' ELSE |'{ q( is_state-columns ) }'| ) },| &&
      |{ COND string( WHEN is_state-allow_unreleased = 'true' THEN 'true' ELSE 'false' ) },| &&
      |{ COND string( WHEN lv_warn IS INITIAL THEN 'NULL' ELSE |'{ q( lv_warn ) }'| ) },| &&
      |'IDLE') | &&
      |ON CONFLICT (target) DO UPDATE SET method=excluded.method, source_from=excluded.source_from, | &&
      |keys=excluded.keys, chg_col=excluded.chg_col, time_col=excluded.time_col, | &&
      |wm_kind=excluded.wm_kind, | &&
      |safety_secs=excluded.safety_secs, safety_units=excluded.safety_units, | &&
      |cadence=excluded.cadence, extra=excluded.extra, | &&
      |subscriber_process=coalesce(excluded.subscriber_process, | &&
      |                            _erpl_rev_delta_state.subscriber_process), | &&
      |chunk_size=excluded.chunk_size, | &&
      |wireformat=coalesce(excluded.wireformat, | &&
      |                     _erpl_rev_delta_state.wireformat), | &&
      " columns coalesces like the other APE knobs: unstated keeps the
      " stored subset (a re-registration for an unrelated reason must not
      " widen the target), and a changed set is refused at seed -- drop +
      " re-register to change it.
      |columns=coalesce(excluded.columns, | &&
      |                   _erpl_rev_delta_state.columns), | &&
      |log_enabled=coalesce(excluded.log_enabled, _erpl_rev_delta_state.log_enabled), | &&
      |load_type_default=coalesce(excluded.load_type_default, | &&
      |                           _erpl_rev_delta_state.load_type_default), | &&
      |allow_empty_reload=coalesce(excluded.allow_empty_reload, | &&
      |                            _erpl_rev_delta_state.allow_empty_reload), | &&
      " allow_unreleased is present-tense intent: SET, never coalesced, so an
      " unstated re-registration re-enforces the gate. last_warning is
      " register()'s answer and rewritten every call for the same reason.
      |allow_unreleased=excluded.allow_unreleased, | &&
      |last_warning=excluded.last_warning, | &&
      " one_shot_spent is the ENGINE's column and registration does not set it.
      " It is only CLEARED here, and only when this call actually states a load
      " type: saying 'L' again means "seed it again", while a registration that
      " never mentions the load type must leave a spent one spent.
      |one_shot_spent=CASE WHEN excluded.load_type_default IS NOT NULL | &&
      |                    THEN false ELSE _erpl_rev_delta_state.one_shot_spent END, | &&
      " BLOCKED needs an exit, and re-registering is it: the operator has just
      " restated what the target should be, and the validations above ran
      " against that. Without this a blocked target is invisible forever and
      " the only cure is hand-written SQL.
      |status=CASE WHEN coalesce(_erpl_rev_delta_state.status,'')='BLOCKED' | &&
      |            THEN 'IDLE' ELSE _erpl_rev_delta_state.status END, | &&
      |last_error=CASE WHEN coalesce(_erpl_rev_delta_state.status,'')='BLOCKED' | &&
      |                THEN NULL ELSE _erpl_rev_delta_state.last_error END, | &&
      " wm_value is ENGINE state once a cycle has run -- the ownership rule
      " above -- so registration seeds it and never overwrites it. It was
      " excluded.wm_value unconditionally, which silently rewound a live
      " target's watermark on any re-registration.
      |wm_value=coalesce(excluded.wm_value, _erpl_rev_delta_state.wm_value)|.
    DATA(ls) = zcl_erpl_rev_util=>query( lv_sql ).
    rv_error = ls-error.
  ENDMETHOD.

  METHOD jarr_items.
    DATA(lv_arr) = jarr( iv_json = iv_json iv_key = iv_key ).
    DATA(lv_len) = strlen( lv_arr ).
    DATA lv_i TYPE i VALUE 0.
    DATA lv_in TYPE abap_bool VALUE abap_false.
    DATA lv_cur TYPE string.
    WHILE lv_i < lv_len.
      DATA(lv_c) = lv_arr+lv_i(1).
      IF lv_in = abap_false.
        IF lv_c = `"`. lv_in = abap_true. CLEAR lv_cur. ENDIF.
      ELSE.
        IF lv_c = `\`.   " one backslash: inside backticks it is literal
          " An escape: take the NEXT character literally, mapping the two that
          " actually occur in generated DDL.
          lv_i = lv_i + 1.
          IF lv_i < lv_len.
            DATA(lv_n) = lv_arr+lv_i(1).
            CASE lv_n.
              WHEN 'n'. lv_cur = lv_cur && cl_abap_char_utilities=>newline.
              WHEN 't'. lv_cur = lv_cur && cl_abap_char_utilities=>horizontal_tab.
              WHEN OTHERS. lv_cur = lv_cur && lv_n.
            ENDCASE.
          ENDIF.
        ELSEIF lv_c = `"`.
          APPEND lv_cur TO rt.
          lv_in = abap_false.
        ELSE.
          lv_cur = lv_cur && lv_c.
        ENDIF.
      ENDIF.
      lv_i = lv_i + 1.
    ENDWHILE.
  ENDMETHOD.

  METHOD monitor_rows.
    " Ordered the way the operator needs it, not alphabetically: an operator
    " opening a monitor is looking for the problem. Blocked first, then parked,
    " then never-run, then most overdue.
    rs = zcl_erpl_rev_util=>query(
      |SELECT target, method, cadence, status, lag_seconds, last_rows, | &&
      |fail_count, is_healthy, is_blocked, is_parked, | &&
      |coalesce(park_reason, coalesce(last_error,'')) AS note | &&
      |FROM erpl_rev_targets | &&
      |ORDER BY is_blocked DESC, is_parked DESC, (lag_seconds IS NULL) DESC, | &&
      |fail_count DESC, lag_seconds DESC NULLS LAST, target| ).
  ENDMETHOD.

  METHOD monitor_health.
    rs = zcl_erpl_rev_util=>query(
      |SELECT targets, healthy, blocked, parked, failing, never_run, | &&
      |worst_lag_seconds, daemon_status, daemon_heartbeat_age_s, daemon_ticks | &&
      |FROM erpl_rev_health| ).
  ENDMETHOD.

  METHOD jarr.
    " Everything between the key's opening bracket and its matching close. The
    " arrays here are flat lists of strings, so the first ']' ends it.
    " Greedy to the LAST ']', because a generated DDL string can contain one.
    " A lazy match stops inside the payload and truncates the array.
    DATA(lv_pat) = `"` && iv_key && `"\s*:\s*(\[.*\])`.
    FIND REGEX lv_pat IN iv_json SUBMATCHES rv.
    IF sy-subrc <> 0. rv = `[]`. ENDIF.
  ENDMETHOD.

  METHOD state.
    DATA(ls) = zcl_erpl_rev_util=>query(
      |SELECT target, method, source_from, keys, coalesce(chg_col,'') AS chg_col, | &&
      |coalesce(time_col,'') AS time_col, | &&
      |coalesce(wm_kind,'') AS wm_kind, coalesce(wm_value,'') AS wm_value, | &&
      |coalesce(safety_secs,0) AS safety_secs, | &&
      |coalesce(safety_units,0) AS safety_units, coalesce(cadence,'manual') AS cadence, | &&
      |coalesce(extra,'') AS extra, | &&
      |CASE WHEN log_enabled THEN 'true' ELSE 'false' END AS log_enabled, | &&
      |coalesce(load_type_default,'D') AS load_type_default, | &&
      |CASE WHEN allow_empty_reload THEN 'true' ELSE 'false' END AS allow_empty_reload, | &&
      |coalesce(subscriber_process,'') AS subscriber_process, | &&
      |coalesce(chunk_size,0) AS chunk_size, | &&
      |coalesce(wireformat,'') AS wireformat, | &&
      |coalesce(columns,'') AS columns, | &&
      |coalesce(spill_batch,-1) AS spill_batch, | &&
      |CASE WHEN allow_unreleased THEN 'true' ELSE 'false' END AS allow_unreleased, | &&
      |coalesce(last_warning,'') AS last_warning, | &&
      |coalesce(status,'IDLE') AS status | &&
      |FROM _erpl_rev_delta_state WHERE target='{ q( iv_target ) }'| ).
    IF ls-error IS NOT INITIAL OR ls-row_count = 0. RETURN. ENDIF.
    DATA lt TYPE STANDARD TABLE OF ty_state WITH EMPTY KEY.
    /ui2/cl_json=>deserialize( EXPORTING json = ls-rows CHANGING data = lt ).
    READ TABLE lt INTO rs INDEX 1.
  ENDMETHOD.

  METHOD commit.
    zcl_erpl_rev_util=>query(
      |UPDATE _erpl_rev_delta_state SET | &&
      |wm_value={ COND string( WHEN iv_wm IS INITIAL THEN 'wm_value' ELSE |'{ q( iv_wm ) }'| ) }, | &&
      |rows_applied={ iv_rows }, last_run_ts=now(), status='IDLE', last_error=NULL | &&
      |WHERE target='{ q( iv_target ) }'| ).
  ENDMETHOD.

  METHOD try_lease.
    " Test and take in ONE statement: free unless another cycle holds a fresh
    " RUNNING lease, and RETURNING says whether this call took it. Checking first
    " and updating second let two drivers started at the same moment both find
    " the lease free and run one target twice over the same staging table. The
    " server repeats a statement that loses that race, so the loser gets no row.
    DATA(ls) = zcl_erpl_rev_util=>query(
      |UPDATE _erpl_rev_delta_state SET status='RUNNING', lease_ts=now() | &&
      |WHERE target='{ q( iv_target ) }' AND NOT (coalesce(status,'') = 'RUNNING' | &&
      |AND lease_ts IS NOT NULL AND lease_ts >= now() - INTERVAL '{ c_lease_ttl }' SECOND) | &&
      |RETURNING target| ).
    IF ls-error IS NOT INITIAL. RETURN. ENDIF.
    " No row is also what a dropped registration looks like; that is let through
    " so that run()'s fence reports it rather than calling it a held lease.
    rv_ok = xsdbool( ls-row_count > 0 OR state( iv_target )-target IS INITIAL ).
  ENDMETHOD.

  METHOD release.
    " A failed cycle INCREMENTS fail_count, and that is what makes the planner's
    " backoff and parking exist at all. Nothing incremented it before: the column
    " was created with DEFAULT 0 and reset on success, so the delay never grew,
    " a target was never parked, and a broken one retried at the full micro
    " cadence forever -- hammering SAP for as long as it stayed broken. The
    " planner's backoff tests were passing against behaviour no runtime path
    " could reach.
    "
    " Only once for a run: when the server refused the commit, it has written
    " ERROR and counted already. A run starts as RUNNING.
    "
    " active_run_id is cleared here too: an errored cycle no longer owns the
    " target, and leaving the token set would block every later claim.
    " fail_count is zeroed only by SUCCESS. It used to be zeroed by every
    " non-ERROR release -- including a refusal -- so a target turned away for a
    " bad parameter wiped whatever backoff a genuinely failing target had
    " accumulated, and went straight back to full cadence.
    DATA(lv_fail) = COND string(
      WHEN iv_status = 'ERROR'
      THEN |, fail_count = coalesce(fail_count,0) + CASE WHEN status='ERROR' THEN 0 ELSE 1 END, active_run_id = NULL|
      WHEN iv_error IS NOT INITIAL
      THEN |, active_run_id = NULL|
      ELSE |, fail_count = 0, active_run_id = NULL| ).
    " BLOCKED is never downgraded here. A blocked target that is somehow reached
    " again -- an in-flight cycle finishing, a manual run -- must not be handed
    " back to the planner by its own error path, or the outage this status
    " exists to stop simply resumes.
    DATA(lv_guard) = COND string( WHEN iv_status = 'BLOCKED' THEN ``
                                  ELSE | AND coalesce(status,'') <> 'BLOCKED'| ).
    zcl_erpl_rev_util=>query(
      |UPDATE _erpl_rev_delta_state SET status='{ q( iv_status ) }', | &&
      |last_error={ COND string( WHEN iv_error IS INITIAL THEN 'NULL' ELSE |'{ q( iv_error ) }'| ) }| &&
      |{ lv_fail } | &&
      |WHERE target='{ q( iv_target ) }'{ lv_guard }| ).
  ENDMETHOD.

  METHOD run.
    rs-target = iv_target.
    " Before the lease: at a wrong server it and an ERROR status would be
    " written into a foreign database.
    rs-error = zcl_erpl_rev_util=>check_server( ).
    IF rs-error IS NOT INITIAL. RETURN. ENDIF.
    DATA(ls_state) = state( iv_target ).
    rs-method = ls_state-method.
    IF ls_state-target IS INITIAL.
      rs-error = |no delta registration for { iv_target }|.
      RETURN.
    ENDIF.
    IF try_lease( iv_target ) = abap_false.
      rs-skipped = abap_true.
      RETURN.
    ENDIF.
    " Fence against drop: the registration may have vanished between the
    " read above and the lease take (drop deletes the row). Refuse here,
    " loudly and at once, instead of failing mid-merge on a ghost. No
    " release is needed: a missing row holds no lease.
    DATA(ls_fresh) = state( iv_target ).
    IF ls_fresh-target IS INITIAL.
      rs-error = |registration for { iv_target } dropped after lease take; cycle refused|.
      RETURN.
    ENDIF.
    " Defensive only -- the server refuses this in BEGIN_CYCLE, before anything
    " is claimed, because it is a decision about the request rather than an
    " executor's business. Kept here so an older server cannot silently drop the
    " parameter on the floor and run an ordinary cycle while reporting a repair.
    "
    " Released as BLOCKED, and that is the whole point.
    "
    " It was released as IDLE, on the reasoning that an operator typo is not a
    " target failure. True, and it produced a REPLICATION OUTAGE. A refused
    " target's last_run_ts never moves, so its overdue grows without bound; the
    " planner sorts by overdue and the budget is max_workers (two by default),
    " so one or two mis-registered targets permanently occupied the entire
    " budget and no healthy target was ever planned again -- with status IDLE,
    " fail_count 0 and no run-statistics row to show for it.
    "
    " Whatever refuses a target has to remove it from the due set on the same
    " tick. BLOCKED is the status the planner already skips. It is also not a
    " failure count: this is a registration that cannot run, not a run that
    " failed, and the operator fixes it by re-registering.
    IF iv_load_type <> 'D' AND ls_state-method <> 'WATERMARK'.
      rs-error = |load type { iv_load_type } is not implemented for method | &&
                 |{ ls_state-method }; only WATERMARK targets support one|.
      release( iv_target = iv_target iv_status = 'BLOCKED' iv_error = rs-error ).
      RETURN.
    ENDIF.

    GET TIME STAMP FIELD DATA(lv_t0).
    " Here for all methods: not each of them reads through replicate( ).
    rs-error = zcl_erpl_rev_util=>check_source( ls_state-source_from ).
    IF rs-error IS INITIAL.
      zcl_erpl_rev_util=>record_source_def( ls_state-source_from ).
    ENDIF.

    CASE COND string( WHEN rs-error IS INITIAL THEN ls_state-method ELSE `REFUSED` ).
      WHEN 'REFUSED'.
      WHEN 'WATERMARK'.   rs = run_watermark( is_state = ls_state iv_load_type = CONV string( iv_load_type ) ).
      WHEN 'INSERT_ONLY'. rs = run_insert_only( ls_state ).
      WHEN 'CHANGEDOC'.   rs = run_changedoc( ls_state ).
      WHEN 'SNAPSHOT'.    rs = run_snapshot( ls_state ).
      WHEN 'CDC'.
        " Triggers: the server writes state and statistics of a good cycle.
        DATA(ls_cdc) = zcl_erpl_rev_cdc=>run( CONV string( iv_target ) ).
        rs-error = ls_cdc-error.
        rs-ins   = ls_cdc-ins.
        rs-upd   = ls_cdc-upd.
        rs-del   = ls_cdc-del.
        rs-rows  = ls_cdc-ins + ls_cdc-upd + ls_cdc-del.
        IF rs-error IS INITIAL.
          rs-server_committed = abap_true.
          release( iv_target = iv_target iv_status = 'IDLE' ).
        ENDIF.
      WHEN 'APE_FULL'.    rs = run_ape_full( ls_state ).
      WHEN 'APE_DELTA'.   rs = run_ape_delta( ls_state ).
      WHEN OTHERS.        rs-error = |unknown delta method { ls_state-method }|.
    ENDCASE.
    rs-target = iv_target.
    rs-method = ls_state-method.
    GET TIME STAMP FIELD DATA(lv_t1).
    IF rs-server_committed = abap_true.
      " Nothing to do. CYCLE_COMMIT advanced the watermark, cleared
      " active_run_id, set the status and finished the run-statistics row -- in
      " one transaction, fenced on the run id. Repeating any of it here would
      " undo the fencing that transaction exists to provide.
      IF rs-error IS NOT INITIAL.
        release( iv_target = iv_target iv_status = 'ERROR' iv_error = rs-error ).
      ENDIF.
    ELSEIF rs-error IS INITIAL.
      commit( iv_target = iv_target iv_wm = rs-wm iv_rows = rs-rows ).
      release( iv_target = iv_target iv_status = 'IDLE' ).
    ELSE.
      release( iv_target = iv_target iv_status = 'ERROR' iv_error = rs-error ).
    ENDIF.
    " Dashboard stats: one DELTA run row per cycle (every method). WATERMARK/CHANGEDOC/
    " INSERT_ONLY report a row count but not an I/U/D split, so attribute it to ins so
    " rows_applied is meaningful; SNAPSHOT carries the real ins/upd/del.
    " The server writes its own statistics row for a cycle it committed; a second
    " one here would double every count in the dashboard view and carry
    " duration_ms=0, making rows_per_sec meaningless for half the rows.
    IF rs-server_committed = abap_true.
      RETURN.
    ENDIF.
    zcl_erpl_rev_util=>record_run(
      iv_target   = iv_target
      iv_source   = ls_state-source_from
      iv_run_type = 'DELTA'
      iv_method   = ls_state-method
      iv_status   = COND #( WHEN rs-error IS INITIAL THEN 'SUCCESS' ELSE 'ERROR' )
      iv_ms       = CONV i( cl_abap_tstmp=>subtract( tstmp1 = lv_t1 tstmp2 = lv_t0 ) * 1000 )
      iv_read     = rs-rows
      iv_ins      = COND i( WHEN rs-ins + rs-upd + rs-del = 0 THEN rs-rows ELSE rs-ins )
      iv_upd      = rs-upd
      iv_del      = rs-del
      iv_wm_from  = ls_state-wm_value
      iv_wm_to    = rs-wm
      iv_error    = rs-error ).
  ENDMETHOD.

  METHOD source_max.
    " Numeric high-water: max(chg_col) over the source, as plain text. DEC(21,7)
    " holds a TIMESTAMPL (sub-second) precisely and an integer/CHANGENR acceptably.
    DATA lv_max TYPE p LENGTH 11 DECIMALS 7.
    DATA lt_sel TYPE string_table.
    APPEND |max( { is_state-chg_col } )| TO lt_sel.
    TRY.
        SELECT SINGLE (lt_sel) FROM (is_state-source_from) INTO @lv_max.
      CATCH cx_root ##NO_HANDLER.
    ENDTRY.
    rv = condense( |{ lv_max }| ).
  ENDMETHOD.

  METHOD run_watermark.
    " The cycle contract. The server decides the window and owns the commit; this
    " reads and stages.
    "
    " BEGIN_CYCLE returns VALUES -- a floor, a ceiling, an as-of date, a run id --
    " and the predicate is composed here, so the driver's "parameters are only
    " ever read as values" posture holds on this path too.
    "
    " The watermark advances to the CEILING inside CYCLE_COMMIT, never to the
    " maximum of whatever happened to arrive. A row that commits during a read
    " longer than the safety window carries a value below that maximum, and
    " advancing to the maximum would put it below the next floor permanently.
    DATA(ls_begin) = plan_json( iv_action = 'BEGIN_CYCLE'
                               iv_target = is_state-target
                               " SAP's own clock travels with the request. A DATS
                               " or TIMS column is wall-clock in THIS system's
                               " timezone, and the server has no way to know what
                               " that is -- on A4H it is UTC while the server sat
                               " at UTC+2, which showed up not as a timezone
                               " complaint but as a DATETIME target that
                               " replicated once and then went quiet.
                               iv_params = |\{"load_type":"{ iv_load_type }",| &&
                                           |"sap_now":"{ sy-datum }{ sy-uzeit }"\}| ).
    IF ls_begin-error IS NOT INITIAL.
      rs-error = ls_begin-error.
      RETURN.
    ENDIF.
    DATA(lv_plan) = ls_begin-json.
    IF lv_plan IS INITIAL.
      rs-error = 'BEGIN_CYCLE returned no plan and no reason'.
      RETURN.
    ENDIF.

    DATA(lv_stage)  = jstr( iv_json = lv_plan iv_key = 'stage' ).
    DATA(lv_run_id) = jstr( iv_json = lv_plan iv_key = 'run_id' ).
    DATA(lv_floor)  = jstr( iv_json = lv_plan iv_key = 'floor' ).
    DATA(lv_ceil)   = jstr( iv_json = lv_plan iv_key = 'ceiling' ).
    DATA(lv_asof)   = jstr( iv_json = lv_plan iv_key = 'as_of_date' ).
    DATA(lv_chg)    = jstr( iv_json = lv_plan iv_key = 'chg_col' ).
    DATA(lv_tcol)   = jstr( iv_json = lv_plan iv_key = 'time_col' ).
    " The server decides what this cycle reads, and it already ships the answer.
    " Reading is_state-source_from instead meant one registration row had two
    " independent readers per cycle -- the state() SELECT here and the server's
    " own LoadState inside the fenced transaction. register() is an upsert, so a
    " re-registration between the two left the stage read from one source and
    " merged on another registration's keys, inside a transaction that believed
    " itself consistent. Falls back to the local copy only if an older server
    " does not send it.
    DATA(lv_src)    = jstr( iv_json = lv_plan iv_key = 'source_from' ).
    IF lv_src IS INITIAL. lv_src = is_state-source_from. ENDIF.

    IF lv_stage IS INITIAL OR lv_run_id IS INITIAL.
      rs-error = |BEGIN_CYCLE gave no run: { lv_plan }|.
      RETURN.
    ENDIF.

    " A load type that transfers nothing still opens and commits a cycle: that is
    " how it adopts a position without moving data.
    DATA lv_rows TYPE i.
    IF lv_plan CS '"read_rows":true'.
      DATA lv_where TYPE string.

      IF lv_tcol IS NOT INITIAL AND lv_floor IS NOT INITIAL.
        " A DATS + TIMS pair, compared as one value. The parentheses matter: the
        " same-day case has to bind tighter than the later-day case, or every row
        " after the floor's time-of-day is selected on every later day.
        "
        " The substring is taken INSIDE this guard, not before it. On an initial
        " load there is no floor at all, and offsetting into an empty string is a
        " short dump rather than an empty predicate.
        DATA(lv_fd) = lv_floor(8).
        DATA(lv_ft) = COND string( WHEN strlen( lv_floor ) >= 14 THEN lv_floor+8(6)
                                   ELSE '000000' ).
        lv_where = |( { lv_chg } > '{ lv_fd }' OR | &&
                   |( { lv_chg } = '{ lv_fd }' AND { lv_tcol } > '{ lv_ft }' ) )|.
      ELSEIF lv_tcol IS INITIAL AND lv_floor IS NOT INITIAL.
        lv_where = |{ lv_chg } > '{ lv_floor }'|.
      ENDIF.

      " The ceiling bounds the READ only when the server says it should, which is
      " the day-granular case: today is not a complete day, so reading it would
      " lose everything posted later today.
      "
      " For a clock-based column it must NOT bound the read. The ceiling is the
      " read start minus the safety window, so capping the read there would hide
      " every change until that window elapsed -- 120 seconds of latency on a
      " 2-second tick. The cycle reads everything above the floor and advances the
      " watermark only to the ceiling; rows above it are delivered now and
      " re-delivered next cycle, which the keyed merge absorbs.
      IF lv_ceil IS NOT INITIAL AND lv_plan CS '"ceiling_bounds_read":true'.
        DATA(lv_ub) = |{ lv_chg } < '{ lv_ceil }'|.
        lv_where = COND string( WHEN lv_where IS INITIAL THEN lv_ub
                                ELSE |{ lv_where } AND { lv_ub }| ).
      ENDIF.

      DATA(r) = zcl_erpl_rev_util=>replicate(
        iv_tab      = lv_src
        iv_target   = lv_stage
        iv_mode     = 'INSERT'
        iv_truncate = abap_true
        iv_where    = lv_where
        iv_record   = abap_false      " the cycle is recorded by run() as one DELTA row
        iv_allow_empty = abap_true    " a stage; the commit compares it with the target
        " No primary key on the stage. Building one is right for a full load,
        " whose target keeps the index for the rest of its life; a delta stage is
        " created, read exactly once by the merge, and dropped. Measured by
        " P-STAGE-PK: the index never pays for itself and costs 37% of the cycle
        " at 100k rows -- a fixed tax on the hot path of every streaming tick.
        iv_build_pk = abap_false
        " Drift is about the TARGET, not the stage this cycle happens to be
        " filling. Without this the watchdog compared the DDIC field list against
        " a staging table that does not exist yet and quietly did nothing.
        iv_drift_target = is_state-target ).
      IF r-error IS NOT INITIAL.
        rs-error = r-error.
        RETURN.
      ENDIF.
      lv_rows = r-rows_affected.
    ENDIF.

    " One transaction on the server: merge the stage, append the change log,
    " advance the watermark to the ceiling, finish the stats row, drop the stage.
    DATA(ls_done) = plan_json( iv_action = 'CYCLE_COMMIT'
                               iv_target = is_state-target
                               iv_params = |\{"run_id":{ lv_run_id },"rows_read":{ lv_rows }\}| ).
    IF ls_done-error IS NOT INITIAL.
      rs-error = ls_done-error.
      RETURN.
    ENDIF.
    DATA(lv_done) = ls_done-json.
    IF lv_done IS INITIAL.
      rs-error = 'CYCLE_COMMIT returned no result and no reason'.
      RETURN.
    ENDIF.

    rs-rows = lv_rows.
    rs-wm   = jstr( iv_json = lv_done iv_key = 'wm' ).
    rs-server_committed = abap_true.
  ENDMETHOD.

  METHOD cdhdr_feed.
    " The canonical incremental CDHDR read (HLD §5.2 / research): watermark on
    " UDATE+UTIME (CHANGENR is buffered/non-monotonic — never `changenr > wm`).
    DATA lv_d TYPE d.
    DATA lv_t TYPE t.
    IF iv_wm IS NOT INITIAL AND strlen( iv_wm ) >= 14.
      lv_d = iv_wm(8).
      lv_t = iv_wm+8(6).
    ENDIF.
    DATA lv_cls TYPE cdobjectcl.
    lv_cls = iv_cls.
    TYPES: BEGIN OF ty_h, changenr TYPE cdchangenr, objectid TYPE cdobjectv,
                          udate TYPE cddatum, utime TYPE cduzeit, END OF ty_h.
    DATA lt_h TYPE STANDARD TABLE OF ty_h.
    IF lv_d IS INITIAL.
      SELECT changenr objectid udate utime FROM cdhdr
        INTO TABLE lt_h
        WHERE objectclas = lv_cls
        ORDER BY udate utime changenr.
    ELSE.
      SELECT changenr objectid udate utime FROM cdhdr
        INTO TABLE lt_h
        WHERE objectclas = lv_cls
          AND ( udate > lv_d OR ( udate = lv_d AND utime > lv_t ) )
        ORDER BY udate utime changenr.
    ENDIF.
    DATA lv_maxd TYPE d.
    DATA lv_maxt TYPE t.
    lv_maxd = lv_d.
    lv_maxt = lv_t.
    LOOP AT lt_h INTO DATA(ls_h).
      APPEND |{ ls_h-changenr }| TO et_changenr.
      APPEND condense( |{ ls_h-objectid }| ) TO et_objectid.
      IF ls_h-udate > lv_maxd OR ( ls_h-udate = lv_maxd AND ls_h-utime > lv_maxt ).
        lv_maxd = ls_h-udate.
        lv_maxt = ls_h-utime.
      ENDIF.
    ENDLOOP.
    IF lv_maxd IS NOT INITIAL.
      ev_new_wm = |{ lv_maxd }{ lv_maxt }|.
    ELSE.
      ev_new_wm = iv_wm.
    ENDIF.
  ENDMETHOD.

  METHOD run_changedoc.
    " CDHDR(objectclas) feed -> distinct business keys -> re-read current rows from
    " the real source by key -> keyed upsert (op I/U; deletes ride the nightly
    " SNAPSHOT). source_from = the table to re-read (e.g. MARA/MAKT); the key field
    " is the first DDIC key (e.g. MATNR), matched against CDHDR.OBJECTID.
    DATA lt_chg TYPE string_table.
    DATA lt_oid TYPE string_table.
    cdhdr_feed( EXPORTING iv_cls = objectclas( is_state-extra ) iv_wm = is_state-wm_value
                IMPORTING et_changenr = lt_chg et_objectid = lt_oid ev_new_wm = rs-wm ).
    SORT lt_oid.
    DELETE ADJACENT DUPLICATES FROM lt_oid.
    IF lt_oid IS INITIAL.
      rs-wm = is_state-wm_value.
      RETURN.
    ENDIF.
    " Business key field = the first NON-client key column (CDHDR.OBJECTID is the
    " business key without the client, e.g. MATNR for MANDT,MATNR,SPRAS).
    SPLIT is_state-keys AT ',' INTO TABLE DATA(lt_keys).
    DATA lv_keyf TYPE string.
    LOOP AT lt_keys INTO DATA(lv_k).
      DATA(lv_ku) = to_upper( condense( lv_k ) ).
      IF lv_ku = 'MANDT' OR lv_ku = 'CLIENT' OR lv_ku = 'MANDANT'. CONTINUE. ENDIF.
      lv_keyf = lv_ku.
      EXIT.
    ENDLOOP.
    IF lv_keyf IS INITIAL. lv_keyf = to_upper( VALUE string( lt_keys[ 1 ] OPTIONAL ) ). ENDIF.
    " Built by the shared predicate helper rather than by hand here: the trigger
    " tier re-reads by the FULL composite key and needs the same code, and a
    " hand-rolled IN list has no chunking -- a change document touching thousands
    " of objects would exceed what the parser accepts.
    DATA lt_rows TYPE zcl_erpl_rev_util=>tt_keyrows.
    LOOP AT lt_oid INTO DATA(lv_oid).
      APPEND VALUE #( ( lv_oid ) ) TO lt_rows.
    ENDLOOP.
    DATA(lv_where) = zcl_erpl_rev_util=>key_in_predicate(
      it_key_cols  = VALUE #( ( lv_keyf ) )
      it_key_types = VALUE #( ( `CHAR` ) )
      it_rows      = lt_rows ).
    DATA(r) = zcl_erpl_rev_util=>replicate(
      iv_tab      = is_state-source_from
      iv_target   = is_state-target
      iv_mode     = 'MERGE'
      iv_truncate = abap_false
      iv_where    = lv_where
      iv_record   = abap_false ).   " the cycle is recorded by run() as one DELTA row
    rs-rows  = r-rows_affected.
    rs-error = r-error.
    IF r-error IS NOT INITIAL. rs-wm = is_state-wm_value. ENDIF.
  ENDMETHOD.

  METHOD run_insert_only.
    " Append-only source driven by CDHDR change numbers (2-step, portable across
    " ECC cluster / S4 transparent CDPOS): CDHDR feed -> CHANGENR list -> re-read
    " by CHANGENR -> keyed upsert (DDIC key dedups re-delivered rows). chg_col is
    " informational; the high-water is the CDHDR UDATE+UTIME pair.
    DATA lt_chg TYPE string_table.
    DATA lt_oid TYPE string_table.
    cdhdr_feed( EXPORTING iv_cls = objectclas( is_state-extra ) iv_wm = is_state-wm_value
                IMPORTING et_changenr = lt_chg et_objectid = lt_oid ev_new_wm = rs-wm ).
    SORT lt_chg.
    DELETE ADJACENT DUPLICATES FROM lt_chg.
    IF lt_chg IS INITIAL.
      rs-wm = is_state-wm_value.
      RETURN.
    ENDIF.
    DATA lt_crows TYPE zcl_erpl_rev_util=>tt_keyrows.
    LOOP AT lt_chg INTO DATA(lv_c).
      APPEND VALUE #( ( lv_c ) ) TO lt_crows.
    ENDLOOP.
    DATA(lv_where) = zcl_erpl_rev_util=>key_in_predicate(
      it_key_cols  = VALUE #( ( `CHANGENR` ) )
      it_key_types = VALUE #( ( `CHAR` ) )
      it_rows      = lt_crows ).
    DATA(r) = zcl_erpl_rev_util=>replicate(
      iv_tab      = is_state-source_from
      iv_target   = is_state-target
      iv_mode     = 'MERGE'
      iv_truncate = abap_false
      iv_where    = lv_where
      iv_record   = abap_false ).   " the cycle is recorded by run() as one DELTA row
    rs-rows  = r-rows_affected.
    rs-error = r-error.
    IF r-error IS NOT INITIAL. rs-wm = is_state-wm_value. ENDIF.
  ENDMETHOD.

  METHOD run_snapshot.
    " Full reload into <target>__snap, then a server-side anti-join merge onto the
    " target (upsert all + delete keys absent from the snapshot). The only path
    " that reflects PHYSICAL deletes. Self-seeds the target (CREATE IF NOT EXISTS
    " + PK) so the first snapshot cycle also works.
    DATA(lv_stg) = |{ is_state-target }__snap|.
    DATA(ld) = zcl_erpl_rev_util=>describe_table(
      iv_tab = is_state-source_from iv_target = is_state-target ).
    IF ld-error IS NOT INITIAL. rs-error = ld-error. RETURN. ENDIF.
    DATA(lc) = zcl_erpl_rev_util=>query( ld-ddl ).   " ensure target exists (+PK)
    IF lc-error IS NOT INITIAL. rs-error = lc-error. RETURN. ENDIF.

    " Optional parallel reload: extra may carry {"jobs":N,"part_col":"X"} (e.g. set by
    " Z_ERPL_REV_REPLICATE when the seed used the Parallel tab). With jobs>1 and a
    " numeric partition column, the per-cycle full reload runs across N background
    " workers via the proven parallel full-load engine; otherwise it's a serial read.
    TYPES: BEGIN OF ty_par, jobs TYPE i, part_col TYPE string, END OF ty_par.
    DATA ls_par TYPE ty_par.
    IF is_state-extra IS NOT INITIAL.
      TRY.
          /ui2/cl_json=>deserialize( EXPORTING json = is_state-extra CHANGING data = ls_par ).
        CATCH cx_root ##NO_HANDLER.
      ENDTRY.
    ENDIF.

    DATA r TYPE zcl_erpl_rev_util=>ty_repl.
    DATA(lv_pcol) = ls_par-part_col.
    IF ls_par-jobs > 1 AND lv_pcol IS INITIAL.
      lv_pcol = zcl_erpl_rev_util=>pick_partition_col( ld-fields ).
    ENDIF.
    IF ls_par-jobs > 1 AND lv_pcol IS NOT INITIAL.
      r = zcl_erpl_rev_util=>replicate_parallel(
            iv_tab      = is_state-source_from
            iv_target   = lv_stg
            iv_part_col = lv_pcol
            iv_jobs     = ls_par-jobs
            iv_allow_empty = abap_true    " a stage; the merge compares it with the target
            iv_record   = abap_false ).   " staging reload; the cycle is one DELTA row
    ENDIF.
    " Serial reload when not parallel, or as a safe fallback if the parallel reload
    " could not run (e.g. no suitable numeric partition column / no free batch WPs).
    IF NOT ( ls_par-jobs > 1 AND lv_pcol IS NOT INITIAL ) OR r-error IS NOT INITIAL.
      r = zcl_erpl_rev_util=>replicate(
            iv_tab      = is_state-source_from
            iv_target   = lv_stg
            iv_truncate = abap_true
            iv_allow_empty = abap_true
            iv_record   = abap_false ).
    ENDIF.
    IF r-error IS NOT INITIAL. rs-error = r-error. RETURN. ENDIF.
    snapshot_merge( EXPORTING iv_target = is_state-target iv_staging = lv_stg iv_keys = is_state-keys
                    IMPORTING ev_ins = rs-ins ev_upd = rs-upd ev_del = rs-del ev_error = rs-error ).
    rs-rows = rs-ins + rs-upd + rs-del.
    " Bookkeeping watermark = current run timestamp (snapshot is full each cycle).
    GET TIME STAMP FIELD DATA(lv_ts).
    rs-wm = condense( |{ lv_ts }| ).
  ENDMETHOD.

  METHOD cdhdr_highwater.
    DATA lv_cls TYPE cdobjectcl.
    lv_cls = iv_cls.
    DATA lv_maxd TYPE cddatum.
    DATA lv_maxt TYPE cduzeit.
    SELECT MAX( udate ) FROM cdhdr WHERE objectclas = @lv_cls INTO @lv_maxd.
    IF lv_maxd IS INITIAL. RETURN. ENDIF.
    SELECT MAX( utime ) FROM cdhdr
      WHERE objectclas = @lv_cls AND udate = @lv_maxd INTO @lv_maxt.
    rv = |{ lv_maxd }{ lv_maxt }|.
  ENDMETHOD.

  METHOD scalar.
    DATA(ls) = zcl_erpl_rev_util=>query( iv_sql ).
    IF ls-error IS NOT INITIAL. RETURN. ENDIF.
    FIND REGEX ':\s*(-?[0-9]+)' IN ls-rows SUBMATCHES DATA(lv).
    IF sy-subrc = 0. rv = CONV i( lv ). ENDIF.
  ENDMETHOD.

  METHOD run_ape_full.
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
    DATA(lv_shape) = ape_check_seed_shape( is_state = is_state is_desc = ld ).
    IF lv_shape IS NOT INITIAL. rs-error = lv_shape. RETURN. ENDIF.
    " A unique-per-scan subscription: the engine refuses create when the name
    " exists (protocol §11), so a crashed scan's leftover must not block the
    " next one. The tail (timestamp) is what makes it unique, so a >30 name
    " loses its head, never its tail.
    DATA(lv_sub) = |{ ape_sub_name( is_state-subscriber_process ) }_{ sy-datum }{ sy-uzeit }|.
    DATA(lv_l) = strlen( lv_sub ).
    IF lv_l > 30.
      DATA(lv_off) = lv_l - 30.
      lv_sub = lv_sub+lv_off(30).
    ENDIF.
    " The graph JSON comes from the server (tested builder, HLD §4 reuse).
    DATA(ls_g) = plan_json( iv_action = 'APE_GRAPH' iv_target = is_state-target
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
    lv_uuid = ape_harvest_uuid( it_msg = lt_cmsg iv_uuid = lv_uuid ).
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
        ape_run( EXPORTING iv_target = is_state-target iv_package = ls_ep-port_data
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
      " nothing, so a clean exit would lie. ape_stop still runs below, so
      " the graph never leaks.
      ape_poll_state(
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
    ape_stop( lv_uuid ).
    " Also after an error. The subscription is for this scan only, and its
    " triggers in SAP would go on logging for nobody.
    ape_erase_for_graph( lv_uuid ).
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

  METHOD ape_harvest_uuid.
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

  METHOD ape_gc.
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

  METHOD ape_sub_name.
    rv = iv.
    IF zcl_erpl_rev_util=>gv_dest <> 'ERPL_REV'.
      DATA(lv_dest) = CONV string( zcl_erpl_rev_util=>gv_dest ).
      " No destination holds two underscores, so two servers never build the same name.
      rv = |{ rv }__{ substring_after( val = lv_dest sub = `ERPL_REV_` ) }|.
    ENDIF.
  ENDMETHOD.

  METHOD ape_find_subscription.
    " The reader admin graph returns {"subscriptions":[{subscriptionID,
    " field1 (CDS), field2 (mode), description (name), ...}]} on its string
    " outport. Chunks are concatenated whole before parsing, so a payload
    " split across packages still parses.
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
    lv_uuid = ape_harvest_uuid( it_msg = lt_m iv_uuid = lv_uuid ).
    IF lv_uuid IS INITIAL. RETURN. ENDIF.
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
          WAIT UP TO 1 SECONDS.
        ENDDO.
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
            rv_id = ls_s-subscriptionid.
            EXIT.
          ENDIF.
        ENDLOOP.
      CATCH cx_root ##NO_HANDLER.
    ENDTRY.
    ape_stop( lv_uuid ).
  ENDMETHOD.

  METHOD run_ape_delta.
    " GC first: a crashed cycle's running graph wedges the subscription
    " (FR-9/R-4), and only this procedure unwedges it.
    DATA(lv_gc) = ape_gc( ).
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
    DATA(lv_shape) = ape_check_seed_shape( is_state = is_state is_desc = ld ).
    IF lv_shape IS NOT INITIAL. rs-error = lv_shape. RETURN. ENDIF.
    " Replay the spill tail before touching SAP: a graph would advance the
    " subscription past owed changes (FR-6). A clean state is a no-op.
    DATA(ls_rec) = plan_json( iv_action = 'APE_RECOVER' iv_target = is_state-target ).
    IF ls_rec-error IS NOT INITIAL. rs-error = ls_rec-error. RETURN. ENDIF.
    DATA lv_rows TYPE i VALUE 0.
    DATA(lv_r) = jstr( iv_json = ls_rec-json iv_key = 'rows' ).
    DATA(lv_u) = jstr( iv_json = ls_rec-json iv_key = 'upserted' ).
    DATA(lv_d) = jstr( iv_json = ls_rec-json iv_key = 'deleted' ).
    IF lv_r CO ' 0123456789'. lv_rows = CONV i( lv_r ). ENDIF.
    IF lv_u CO ' 0123456789'. rs-ins = CONV i( lv_u ). ENDIF.
    IF lv_d CO ' 0123456789'. rs-del = CONV i( lv_d ). ENDIF.
    " Resume the named subscription when it exists (no "already exists"
    " failure), else create it. The name travels unstated: DELTA resumes an
    " identity, FULL mints unique-per-scan names.
    DATA(lv_subid) = ape_find_subscription( iv_cds = is_state-source_from
                                            iv_sub = ape_sub_name( is_state-subscriber_process ) ).
    " A missing subscription means this cycle creates it: pre-data quiet is
    " then preparation (warn-bound), not an established drained stream (K).
    DATA(lv_created) = xsdbool( lv_subid IS INITIAL ).
    DATA(ls_g) = plan_json( iv_action = 'APE_GRAPH' iv_target = is_state-target
                            iv_params = |\{"subscription_name":"{ ape_sub_name( is_state-subscriber_process ) }",| &&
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
    lv_uuid = ape_harvest_uuid( it_msg = lt_cmsg iv_uuid = lv_uuid ).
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
    DATA(ls_fresh) = state( is_state-target ).
    IF ls_fresh-target IS INITIAL.
      rs-error = |APE DELTA { is_state-target }: state lost mid-cycle, cannot seed batch counter|.
      ape_stop( lv_uuid ).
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
        ape_run( EXPORTING iv_target = is_state-target iv_package = ls_ep-port_data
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
      ape_poll_state(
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
    ape_stop( lv_uuid ).
    IF rs-error IS NOT INITIAL. RETURN. ENDIF.
    " Clean end: the spill is garbage (every spilled batch merged). Best
    " effort -- a missed purge replays idempotently next cycle, it never loses.
    " (Received into a dummy: a functional call's return cannot be discarded.)
    DATA(ls_purge) = plan_json( iv_action = 'APE_PURGE' iv_target = is_state-target ).
    rs-rows = lv_rows.
    GET TIME STAMP FIELD DATA(lv_ts).
    rs-wm = condense( |{ lv_ts }| ).
  ENDMETHOD.

  METHOD ape_run.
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

  METHOD ape_stop.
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

  METHOD ape_poll_state.
    CLEAR: ev_done, ev_timeout, ev_warn.
    IF iv_got_data = abap_true.
      IF iv_empty >= iv_idle_max.
        IF iv_idle_ok = abap_true.
          ev_done = abap_true.
        ELSE.
          ev_timeout = abap_true.
        ENDIF.
      ENDIF.
      RETURN.
    ENDIF.
    " Pre-data. The hard error bound is FULL-only; DELTA never errors here.
    IF iv_prep_max > 0 AND iv_polls >= iv_prep_max.
      ev_timeout = abap_true.
      RETURN.
    ENDIF.
    IF iv_new_sub = abap_false AND iv_idle_ok = abap_true AND
       iv_empty >= iv_idle_max.
      " Resumed subscription, established position: quiet means drained, so
      " the same K rule ends it fast. Without this a drained stream polls
      " forever (nothing ever flips it post-data).
      ev_done = abap_true.
      RETURN.
    ENDIF.
    IF iv_new_sub = abap_true AND iv_warn_at > 0 AND iv_polls >= iv_warn_at.
      ev_warn = abap_true.
    ENDIF.
  ENDMETHOD.

  METHOD ape_check_seed_shape.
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

  METHOD ape_erase_for_graph.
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
        DATA(lv_erase_ok) = ape_erase( lv_id ).
      CATCH cx_root ##NO_HANDLER.
    ENDTRY.
  ENDMETHOD.

  METHOD ape_erase.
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
          rv_erased = xsdbool( ape_find_subscription( iv_cds = iv_cds
                                                      iv_sub = iv_sub ) IS INITIAL ).
        ENDIF.
      CATCH cx_root ##NO_HANDLER.
    ENDTRY.
  ENDMETHOD.

  METHOD snapshot_merge.
    DATA: lv_ins TYPE string, lv_upd TYPE string, lv_del TYPE string.
    DATA lv_msg TYPE c LENGTH 255.
    CALL FUNCTION 'Z_DUCKDB_SNAPSHOT_MERGE' DESTINATION zcl_erpl_rev_util=>gv_dest
      EXPORTING  iv_target  = CONV string( iv_target )
                 iv_staging = CONV string( iv_staging )
                 iv_keys    = iv_keys
      IMPORTING  ev_ins     = lv_ins
                 ev_upd     = lv_upd
                 ev_del     = lv_del
                 ev_error   = ev_error
      EXCEPTIONS system_failure = 1 MESSAGE lv_msg
                 communication_failure = 2 MESSAGE lv_msg
                 OTHERS = 3.
    IF sy-subrc <> 0.
      ev_error = |RFC subrc={ sy-subrc } { lv_msg }|.
      RETURN.
    ENDIF.
    IF lv_ins CO ' 0123456789'. ev_ins = CONV i( lv_ins ). ENDIF.
    IF lv_upd CO ' 0123456789'. ev_upd = CONV i( lv_upd ). ENDIF.
    IF lv_del CO ' 0123456789'. ev_del = CONV i( lv_del ). ENDIF.
  ENDMETHOD.

  METHOD due.
    " Due = cadence elapsed since last_run_ts (or never run) and lease free, and
    " neither blocked, parked nor in the pause after a failure.
    " micro:<sec> -> <sec>; hourly -> 3600; nightly -> 86400; manual -> never.
    DATA(ls) = zcl_erpl_rev_util=>query(
      |SELECT target, cadence, status, | &&
      |coalesce(epoch(now()) - epoch(last_run_ts), 9.0e18) AS age, | &&
      |coalesce(epoch(now()) - epoch(lease_ts), 9.0e18) AS lease_age, | &&
      |coalesce(fail_count,0) AS fail_count | &&
      |FROM _erpl_rev_delta_state WHERE cadence <> 'manual' | &&
      |AND coalesce(status,'') <> 'BLOCKED' | &&
      |AND (parked_until IS NULL OR parked_until <= now()) | &&
      " Triggers that are not set up, or broken: cdc status says which.
      |AND (method <> 'CDC' OR target IN (SELECT target FROM _erpl_rev_cdc | &&
      |WHERE status IN ('SEEDED','ACTIVE')))| ).
    IF ls-error IS NOT INITIAL OR ls-row_count = 0. RETURN. ENDIF.
    TYPES: BEGIN OF ty_d, target TYPE string, cadence TYPE string, status TYPE string,
                          age TYPE f, lease_age TYPE f, fail_count TYPE i, END OF ty_d.
    DATA lt TYPE STANDARD TABLE OF ty_d WITH EMPTY KEY.
    /ui2/cl_json=>deserialize( EXPORTING json = ls-rows CHANGING data = lt ).
    LOOP AT lt INTO DATA(ls_d).
      DATA(lv_int) = COND f( WHEN ls_d-cadence CP 'micro:*'
                               THEN CONV f( substring_after( val = ls_d-cadence sub = ':' ) )
                             WHEN ls_d-cadence = 'hourly'  THEN 3600
                             WHEN ls_d-cadence = 'nightly' THEN 86400
                             ELSE 86400 ).
      DATA(lv_busy) = xsdbool( ls_d-status = 'RUNNING' AND ls_d-lease_age < c_lease_ttl ).
      " The pause of a failing target, as the daemon's planner has it: it doubles
      " with each failure, up to an hour or one interval, from the last attempt.
      IF ls_d-fail_count > 0 AND ls_d-status <> 'RUNNING'.
        DATA(lv_pause) = lv_int * ipow( base = 2 exp = nmin( val1 = ls_d-fail_count val2 = 6 ) ).
        IF lv_pause > 3600. lv_pause = COND f( WHEN lv_int > 3600 THEN lv_int ELSE 3600 ). ENDIF.
        IF ls_d-lease_age < lv_pause. CONTINUE. ENDIF.
      ENDIF.
      IF lv_busy = abap_false AND ls_d-age >= lv_int.
        APPEND ls_d-target TO rt.
      ENDIF.
    ENDLOOP.
  ENDMETHOD.

  METHOD run_due.
    LOOP AT due( ) INTO DATA(lv_t).
      APPEND run( lv_t ) TO rt.
    ENDLOOP.
  ENDMETHOD.

  METHOD drop.
    DATA(ls_state) = state( iv_target ).
    IF ls_state-target IS INITIAL.
      rv_msg = |no registration for { iv_target } (nothing to drop)|.
      RETURN.
    ENDIF.
    " A cycle in flight owns the subscription this would erase: refuse rather
    " than abort it (same fresh-lease predicate due() uses; a stale lease is
    " an orphan and does not block).
    DATA(ls_l) = zcl_erpl_rev_util=>query(
      |SELECT status AS s, coalesce(epoch(now()) - epoch(lease_ts), 9.0e18) AS age | &&
      |FROM _erpl_rev_delta_state WHERE target='{ q( iv_target ) }'| ).
    TYPES: BEGIN OF ty_l, s TYPE string, age TYPE f, END OF ty_l.
    DATA lt_l TYPE STANDARD TABLE OF ty_l WITH EMPTY KEY.
    IF ls_l-error IS INITIAL AND ls_l-row_count > 0.
      /ui2/cl_json=>deserialize( EXPORTING json = ls_l-rows CHANGING data = lt_l ).
      READ TABLE lt_l INTO DATA(ls_ll) INDEX 1.
      IF sy-subrc = 0 AND ls_ll-s = 'RUNNING' AND ls_ll-age < c_lease_ttl.
        rv_msg = |ERROR: { iv_target } has a cycle in flight (fresh RUNNING lease); drop refused|.
        RETURN.
      ENDIF.
    ENDIF.
    " Erase the SAP-side subscription when the target has one (FR-9/BR-5).
    " Best-effort like every other cleanup: ape_erase never raises.
    DATA(lv_note) = |state dropped|.
    IF ( ls_state-method = 'APE_DELTA' OR ls_state-method = 'APE_FULL' ) AND
       ls_state-subscriber_process IS NOT INITIAL.
      DATA(lv_subid) = ape_find_subscription( iv_cds = ls_state-source_from
                                              iv_sub = ape_sub_name( ls_state-subscriber_process ) ).
      IF lv_subid IS NOT INITIAL.
        " Honest report, best-effort act: confirmed only when the engine
        " raised nothing and the subscription is gone on re-lookup.
        DATA(lv_ok) = ape_erase( iv_subid = lv_subid
                                 iv_cds = ls_state-source_from
                                 iv_sub = ape_sub_name( ls_state-subscriber_process ) ).
        lv_note = COND string( WHEN lv_ok = abap_true
                  THEN |subscription { lv_subid } erase confirmed; state dropped|
                  ELSE |subscription { lv_subid } erase unverified; state dropped| ).
      ELSE.
        lv_note = |no live subscription; state dropped|.
      ENDIF.
    ENDIF.
    " Fenced delete: the row vanishes only when no fresh RUNNING lease
    " exists AT DELETE TIME. This single statement is the fence -- a cycle
    " that takes the lease after the pre-check above cannot slip through:
    " the predicate sees it. The re-read below tells "cycle won" from
    " "drop won" without depending on affected-row counts.
    zcl_erpl_rev_util=>query(
      |DELETE FROM _erpl_rev_ape_spill WHERE target='{ q( iv_target ) }'| ).
    DATA(ls_d) = zcl_erpl_rev_util=>query(
      |DELETE FROM _erpl_rev_delta_state WHERE target='{ q( iv_target ) }' | &&
      |AND NOT (status = 'RUNNING' AND | &&
      |lease_ts >= now() - INTERVAL '{ c_lease_ttl }' SECOND)| ).
    IF ls_d-error IS NOT INITIAL.
      rv_msg = |ERROR: state delete failed for { iv_target }: { ls_d-error }|.
      RETURN.
    ENDIF.
    DATA(ls_left) = state( iv_target ).
    IF ls_left-target IS NOT INITIAL.
      IF ls_left-status = 'RUNNING'.
        rv_msg = |ERROR: { iv_target } started a cycle during drop; drop refused|.
      ELSE.
        rv_msg = |ERROR: state delete failed for { iv_target }: row survives|.
      ENDIF.
      RETURN.
    ENDIF.
    rv_msg = |dropped { iv_target }: { lv_note }|.
  ENDMETHOD.

  METHOD schedule.
    DATA(lv_job) = zcl_erpl_rev_util=>job_name( 'DELTA' ).
    DATA(lv_min) = COND i( WHEN iv_minutes > 0 THEN iv_minutes ELSE 1 ).
    IF iv_remove = abap_false AND lv_min >= 1440000.
      rv_msg = |ERROR: every { lv_min } min is too long, at most 999 days|.
      RETURN.
    ENDIF.
    " Remove any existing scheduled/released/ready periodic job of this name first
    " (status S=scheduled, R=released/ready, Y=ready, P=planned), so a re-schedule
    " just re-times it instead of stacking duplicates.
    SELECT jobname, jobcount FROM tbtco
      WHERE jobname = @lv_job AND status IN ( 'S', 'R', 'Y', 'P' )
      INTO TABLE @DATA(lt_old).
    LOOP AT lt_old INTO DATA(ls_old).
      CALL FUNCTION 'BP_JOB_DELETE'
        " commitmode, not commit_flag: BP_JOB_DELETE has no COMMIT_FLAG, and
        " passing one dumps with CALL_FUNCTION_PARM_UNKNOWN. This loop only runs
        " when a previous job exists, so the first-ever schedule worked and every
        " re-schedule and unschedule after it aborted.
        EXPORTING jobcount = ls_old-jobcount jobname = ls_old-jobname
                  forcedmode = abap_true commitmode = abap_true
        EXCEPTIONS OTHERS = 0.
    ENDLOOP.
    DATA(lv_removed) = lines( lt_old ).

    IF iv_remove = abap_true.
      rv_msg = |unscheduled: removed { lv_removed } '{ lv_job }' job(s).|.
      RETURN.
    ENDIF.

    DATA lv_jc TYPE btcjobcnt.
    CALL FUNCTION 'JOB_OPEN'
      EXPORTING jobname = lv_job IMPORTING jobcount = lv_jc EXCEPTIONS OTHERS = 1.
    IF sy-subrc <> 0. rv_msg = |ERROR: JOB_OPEN subrc { sy-subrc }|. RETURN. ENDIF.

    " The job step: report Z_ERPL_REV_DELTA with its defaults (p_once -> one tick over
    " every DUE target). JOB_SUBMIT (an FM) is used rather than `SUBMIT … VIA JOB` so
    " it also works when scheduled from a non-dialog context.
    CALL FUNCTION 'JOB_SUBMIT'
      EXPORTING authcknam = sy-uname jobcount = lv_jc jobname = lv_job report = 'Z_ERPL_REV_DELTA'
      EXCEPTIONS OTHERS = 1.
    IF sy-subrc <> 0. rv_msg = |ERROR: JOB_SUBMIT subrc { sy-subrc }|. RETURN. ENDIF.

    " Schedule it to start now and repeat every lv_min minutes (the cron). An
    " explicit start date/time + PRDMINS is the canonical way to create a PERIODIC
    " job (more reliable than STRTIMMED, which is geared to a one-off immediate run).
    " The interval goes in as digits of a fixed length: two for minutes, two for hours,
    " three for days. A number of type i raises CX_SY_DYN_CALL_ILLEGAL_TYPE.
    DATA: lv_pm TYPE tbtcjob-prdmins,
          lv_ph TYPE tbtcjob-prdhours,
          lv_pd TYPE tbtcjob-prddays.
    lv_pm = lv_min MOD 60.
    lv_ph = ( lv_min DIV 60 ) MOD 24.
    lv_pd = lv_min DIV 1440.
    CALL FUNCTION 'JOB_CLOSE'
      EXPORTING jobcount = lv_jc jobname = lv_job
                sdlstrtdt = sy-datum sdlstrttm = sy-uzeit
                prdmins = lv_pm prdhours = lv_ph prddays = lv_pd
      EXCEPTIONS OTHERS = 1.
    IF sy-subrc <> 0.
      rv_msg = |ERROR: JOB_CLOSE subrc { sy-subrc }|.
      " A job without a start would stay in SM37 for ever.
      CALL FUNCTION 'BP_JOB_DELETE'
        EXPORTING jobcount = lv_jc jobname = lv_job forcedmode = abap_true commitmode = abap_true
        EXCEPTIONS OTHERS = 0.
      RETURN.
    ENDIF.

    rv_msg = |scheduled '{ lv_job }' to run every { lv_min } min| &&
             COND string( WHEN lv_removed > 0 THEN | (replaced { lv_removed } old)| ELSE `` ) &&
             |; monitor/stop in SM37.|.
  ENDMETHOD.

  METHOD cadence_minutes.
    IF iv_cadence CP 'micro:*'.
      DATA(lv_sec) = CONV i( condense( substring_after( val = iv_cadence sub = ':' ) ) ).
      rv = COND #( WHEN lv_sec >= 60 THEN lv_sec / 60 ELSE 1 ).
    ELSEIF iv_cadence = 'hourly'.
      rv = 60.
    ELSEIF iv_cadence = 'nightly'.
      rv = 1440.
    ELSE.
      rv = 0.   " manual / unknown -> not scheduled
    ENDIF.
  ENDMETHOD.


  METHOD plan_json.
    DATA lv_msg TYPE c LENGTH 255.
    CALL FUNCTION 'Z_DUCKDB_PLAN' DESTINATION zcl_erpl_rev_util=>gv_dest
      EXPORTING iv_action = iv_action
                iv_target = iv_target
                iv_params = iv_params
      IMPORTING ev_plan   = rs-json
                ev_error  = rs-error
      EXCEPTIONS system_failure        = 1 MESSAGE lv_msg
                 communication_failure = 2 MESSAGE lv_msg
                 OTHERS                = 3.
    IF sy-subrc <> 0.
      CLEAR rs-json.
      rs-error = |{ iv_action } RFC subrc={ sy-subrc } { lv_msg }|.
      RETURN.
    ENDIF.
    " A server-side refusal carries its reason. It is kept, not discarded: the
    " reason is the whole value of the message, and an operator told only that
    " something "returned nothing" has to go and read a server log to learn that
    " their target was reclaimed, or blocked by drift, or has no registration.
    IF rs-error IS NOT INITIAL.
      CLEAR rs-json.
    ENDIF.
  ENDMETHOD.

  METHOD jstr.
    " Quoted string first, then a bare number: the server writes run_id and the
    " counts unquoted, and everything else quoted.
    DATA(lv_p1) = `"` && iv_key && `"\s*:\s*"([^"]*)"`.
    FIND REGEX lv_p1 IN iv_json SUBMATCHES rv.
    IF sy-subrc = 0. RETURN. ENDIF.
    DATA(lv_p2) = `"` && iv_key && `"\s*:\s*(-?[0-9.]+)`.
    FIND REGEX lv_p2 IN iv_json SUBMATCHES rv.
    IF sy-subrc <> 0. CLEAR rv. ENDIF.
  ENDMETHOD.

ENDCLASS.
