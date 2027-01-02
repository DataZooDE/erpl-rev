// The ABAP the CLI generates, and the machinery that deploys and runs it.
//
// These live as C++ raw strings rather than in abap/ because they are
// scaffolding, not product: `setup` deploys abap::ProductionAssets() to a
// customer's system, and a throwaway class must never end up in that list.
//
// The cost of that choice is that nothing here is syntax-checked at build
// time. The e2e suite activates each skeleton against a real system, which is
// the only thing standing between a typo and a customer's first `replicate`.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "adt.hpp"

namespace erpl_rev::abapgen {

// Parameters for a full load; mirrors Z_ERPL_REV_REPLICATE's selection screen
// and zcl_erpl_rev_util=>replicate.
struct ReplicateParams {
    std::string table, target, columns, where, cds_params, init;
    std::string mode = "UPSERT";     // UPSERT | INSERT
    long long batch = 50000;
    long long maxrows = 0;
    bool truncate = true;
    bool verify = true;
    bool parallel = false;
    bool allow_empty = false;        // the target may lose most of its rows
    std::string part_col;
    long long jobs = 0;
    std::string target_kind = "duckdb";   // duckdb | parquet | table
    std::string dest, partition_by;
    // The server the load goes to; empty = ERPL_REV.
    std::string destination;
};

// One delta target, as zcl_erpl_rev_delta=>register takes it.
struct SyncState {
    std::string target, method, source_from, keys, chg_col, wm_kind, wm_value;
    // APE registration (BRD FR-1): the named SAP-side subscription plus the
    // graph knobs. chunk_size 0 = engine default.
    std::string subscriber_process, wireformat;
    long long chunk_size = 0;
    // The TIMS half of a DATETIME pair. Absent from the skeleton path for its
    // whole life, which is how a DATETIME target could register cleanly,
    // replicate one batch and then silently stop.
    std::string time_col;
    long long safety_secs = 120;
    long long safety_units = 0;   // counter kinds; a duration means nothing there
    std::string cadence = "nightly";
    std::string extra;
    // Tri-state, deliberately not bool: empty means "the operator did not say",
    // which must reach the server as NULL so a re-registration leaves the
    // stored value alone. A bool cannot express that, and silently meant "off".
    std::string log_enabled;              // "true" | "false" | ""
    std::string load_type_default;        // D | F | I | L; F and L are one-shot
    std::string allow_empty_reload;       // "true" | "false" | ""
    // FR-2 release-gate override: "true" | "". No "false": absence IS false,
    // and a re-registration that does not restate it re-enforces the gate.
    std::string allow_unreleased;
    // APE column subset (BR-8): CSV of stream field names, "" = all columns.
    // Travels like every other knob (queue + generated ABAP); the server
    // validates names against the source and seeds a subset-shaped target.
    std::string columns;
};

// One field of the register call, in both the forms its two writers need:
// `raw` for the command queue, `abap` for generated ABAP source. Returning both
// is what stops each writer parsing the other's encoding -- the queue path used
// to strip backticks off rendered ABAP to recover the value it had started
// with, which works only while every rendering is trivially reversible.
struct RegisterField {
    std::string name;    // the ty_state component, lower case
    std::string raw;     // the value as text; empty means "the caller did not say"
    std::string abap;    // the same value as an ABAP literal
};

// The register call's fields, in one ordered list. Every writer of the register
// surface renders from this.
//
// One list because there were three, and all three drifted: the generated
// skeleton omitted time_col and safety_units, and the queue driver omitted
// those plus all three flags. Each time the symptom was identical -- no compile
// error, no runtime error, the field arrives empty and the feature that needed
// it simply does not happen.
//
// Nothing here substitutes a default for an unset field. It did, and that made
// the coalescing upsert on the ABAP side a no-op: every registration asserted
// every flag whether the caller had mentioned it or not.
std::vector<RegisterField> RegisterFields(const SyncState &s);

// Each renderer returns complete, deployable ABAP with `nonce` woven into its
// result lines. They throw UnsafeValue if any parameter cannot be embedded.
std::string RenderReplicate(const ReplicateParams &p, const std::string &nonce);
// `destination` is the server; for ERPL_REV (or empty) the text is the one a
// single server always got. For another one the class first calls
// use_destination, which ABAP older than this does not have.
std::string RenderSyncRegister(const SyncState &s, const std::string &nonce,
                               const std::string &destination = "");
std::string RenderSyncRun(const std::string &target, const std::string &nonce,
                          const std::string &destination = "");
std::string RenderSchedule(long long minutes, bool remove, const std::string &nonce,
                           const std::string &destination = "");
// ZCL_ERPL_REV_CLIDRV for another server: it cannot be told which by itself.
std::string RenderQueueDriver(const std::string &destination, const std::string &nonce);

// Creates the type-T destination of one server and reads it back, like
// ZCL_ERPL_REV_SETUP, which does this for ERPL_REV.
std::string RenderDestination(const std::string &destination, const std::string &program_id,
                              const std::string &gwservice, const std::string &nonce);

// Counts the periodic ERPL_REV_DELTA jobs actually present in TBTCO. Scheduling
// happens in a background job, so "submitted" is not evidence that anything was
// scheduled -- this is what turns it into evidence.
std::string RenderJobCheck(const std::string &nonce, const std::string &destination = "");

// ---------------------------------------------------------------------------
// Deploying one of them
// ---------------------------------------------------------------------------

// Said when a generated class does not activate: only a program for another
// server calls use_destination, which older ABAP does not have.
std::string ActivationHint(const std::string &source);

// Creates a uniquely-named class in $TMP, activates it, and deletes it again
// when it goes out of scope -- on every path, including an exception.
//
// $TMP is hardcoded and not configurable: a throwaway object in a real package
// would need a transport request and would pollute it.
class TempClassrun {
public:
    // `nonce` must be the same one the source was rendered with: the class
    // name is baked into that source, so a second nonce here would deploy a
    // class under a name the source does not declare.
    TempClassrun(const adt::Conn &conn, const std::string &kind_letter,
                 const std::string &nonce, bool keep);
    ~TempClassrun();
    TempClassrun(const TempClassrun &) = delete;
    TempClassrun &operator=(const TempClassrun &) = delete;

    // Writes and activates `source`. Returns an empty string on success, or a
    // human-readable reason.
    std::string Deploy(const std::string &source);

    // Runs it. `out` receives the console output whatever happens.
    std::string Run(std::string &out);

    const std::string &name() const { return name_; }
    // The exact command to remove it by hand, for when cleanup fails.
    std::string DeleteHint() const;

private:
    adt::Conn conn_;
    std::string name_;
    bool keep_;
    bool created_ = false;
};

} // namespace erpl_rev::abapgen
