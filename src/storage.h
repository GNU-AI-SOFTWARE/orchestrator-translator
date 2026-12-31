/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * storage.h — The unique storage layer of the orchestrator
 * (PLAN.md section 4): storage_write / storage_read.
 *
 * The default backend is data-base-translator — the orchestrator
 * knows /db and the JSON line contract, never a SQL client.  The
 * in-memory backend exists for the unit tests only, never in
 * production (PLAN.md section 4).  The expected constraints of
 * the base are statuses; only the transport layer fails.
 */

#ifndef ORC_STORAGE_H
#define ORC_STORAGE_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

enum orc_storage_status
  {
    ORC_ST_OK = 0,
    ORC_ST_DUPLICATE,
    ORC_ST_INVALID,
    ORC_ST_EMPTY,
    ORC_ST_TRANSPORT,
  };

/* Rows of the frozen schema (data-base-translator PLAN section 6).
 * JSON fields are passed as JSON text: the orchestrator carries
 * them, the base owns them. */
struct orc_run_row
  {
    const char *descriptor;          /* JSON object text */
    const char *aggregate_strategy;
  };

struct orc_inst_row
  {
    long long run_id;
    const char *topology;
    const char *input;              /* JSON array text */
    const char *output;             /* JSON array text or NULL */
    const char *status;             /* "ok" | "failed" */
    bool        has_score;          /* phase A4: inter-instance agreement */
    double      score;
  };

/* aggregator_state row (phase A4): learned per-topology weight. */
struct orc_aggregator_row
  {
    const char *topology;
    double      weight;
    long long   version;
  };

/* Supervisor failure history (PLAN.md phase 2): one row per
 * detected instance failure.  INSTANCE_ID references the
 * run_instances row when one was persisted, NULL otherwise. */
struct orc_incident_row
  {
    long long run_id;
    long long instance_id;          /* run_instances id, or 0 = none */
    const char *kind;               /* "crash" | "timeout" | "restart" */
  };

/* One archived fetched page (phase 3: every content is archived in
 * training_data BEFORE being used, with its SHA-256 anti-dup). */
struct orc_training_row
  {
    const char *source_url;
    long http_status;
    const char *content;
    const char *checksum;           /* 64 hex chars */
  };

struct orc_storage;

/* Open a backend from a spec (SPEC.md section 4):
 *   "db:/db"       default — the /db translator node;
 *   "dbexec:<bin>" integration — the db-translator verification
 *                  binary spawned as a child process, same line
 *                  protocol (CONNINFO, when not NULL, is passed to
 *                  it as --conninfo);
 *   "mem"          unit tests only.
 * Returns 0 or -1 with errno. */
int orc_storage_open (struct orc_storage **out, const char *spec,
                      const char *conninfo);
void orc_storage_close (struct orc_storage *st);

enum orc_storage_status orc_storage_write_run (struct orc_storage *st,
                                               const struct orc_run_row *row,
                                               long long *id);
enum orc_storage_status orc_storage_write_instance (
                                    struct orc_storage *st,
                                    const struct orc_inst_row *row,
                                    long long *id);
enum orc_storage_status orc_storage_write_incident (
                                    struct orc_storage *st,
                                    const struct orc_incident_row *row,
                                    long long *id);
enum orc_storage_status orc_storage_write_aggregator (
                                    struct orc_storage *st,
                                    const struct orc_aggregator_row *row,
                                    long long *id);
enum orc_storage_status orc_storage_write_training (
                                    struct orc_storage *st,
                                    const struct orc_training_row *row,
                                    long long *id);

/* Read half (phase A3: replay/history): one table, one optional
 * single-column equality filter, one row cap.  The rows come back as
 * a JSON array body (no surrounding brackets) in OUT; *COUNT receives
 * the row count.  WHERE_COL is a whitelisted column name; the value
 * is passed as text (numbers included).  Returns ORC_ST_EMPTY when no
 * row matches. */
enum orc_storage_status orc_storage_select (struct orc_storage *st,
                                            const char *table,
                                            const char *where_col,
                                            const char *where_val,
                                            long limit,
                                            char *out, size_t cap,
                                            long *count);

/* Same select, but rows come back most-recent-first ("order": "id
 * DESC" on the /db wire): crash recovery scans the newest runs first,
 * so a pending run is never hidden behind thousands of old ones. */
enum orc_storage_status orc_storage_select_desc (struct orc_storage *st,
                                                 const char *table,
                                                 const char *where_col,
                                                 const char *where_val,
                                                 long limit,
                                                 char *out, size_t cap,
                                                 long *count);

/* --- In-memory backend introspection (unit tests only) ------------- */
struct orc_mem_state
  {
    /* Atomic counters: the scheduler journals incidents from the worker
     * thread while the command thread reads the state — plain ints
     * were a C11 data race (TSan).  The row writes that precede a
     * counter increment are ordered by the seq_cst increment, so
     * readers that take the counter first are safe. */
    _Atomic int n_runs;
    _Atomic int n_instances;
    _Atomic int n_incidents;
    _Atomic int n_training;
    _Atomic long long last_run_id;
    struct
      {
        char descriptor[512];
        char aggregate_strategy[16];
      } runs[128];
    struct
      {
        long long run_id;
        char topology[64];
        char input[512];
        char output[512];
        char status[16];
        bool has_score;
        double score;
      } instances[512];
    struct
      {
        char topology[64];
        double weight;
        long long version;
      } aggregator[64];
    _Atomic int n_aggregator;
    struct
      {
        long long run_id;
        long long instance_id;
        char kind[16];
      } incidents[128];
    struct
      {
        char source_url[512];
        long http_status;
        char checksum[65];
      } training[256];
  };

const struct orc_mem_state *orc_storage_mem_state (struct orc_storage *st);

/* Render "[1.5,0.25]" JSON array text from a double vector —
 * the wire format of input/output in run_instances rows.
 * Returns the length, or 0 when it does not fit. */
size_t orc_storage_json_vector (const double *v, int n,
                               char *buf, size_t cap);

#endif /* ORC_STORAGE_H */
