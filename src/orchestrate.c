/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * orchestrate.c — The command engine of /orchestrate.
 *
 * Commands (SPEC.md section 5): run a task descriptor (bare or
 * under "run"), ask for the status (trio type 2), ask for the
 * result (trio type 3).  Since phase 2 (PLAN.md section 5) a run
 * is asynchronous: the write returns immediately with
 * {"run_id": N, "state": "submitted"} and the worker thread
 * executes the run; status/result reflect the live state
 * ("running", then "done"/"failed").
 *
 * The state is one static block, pre-allocated once: the write
 * path never allocates (the discipline of the stack).  A mutex
 * serializes the command thread (trivfs loop, REPL) and the
 * worker thread of the current run.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
/*
 * ---------------------------------------------------------------------
 *  DEVELOPER NOTE (Delannoy style)
 * ---------------------------------------------------------------------
 *  Role of this file: the ENGINE of /orchestrate.  It receives the
 *  JSON commands (one per line), has them executed by a worker thread
 *  on the /llm1..N fleet via the scheduler, aggregates the outputs,
 *  persists everything in /db and publishes the response in a single
 *  slot.
 *
 *  Concurrency contract (to be respected imperatively):
 *    - eng.lock protects the engine state (current run, queue, slot) ;
 *    - io_lock protects eng.io (the fleet) — GLOBAL ORDER:
 *      always eng.lock -> io_lock, never the reverse ;
 *    - the worker does NOT take io_lock for the whole duration of a run
 *      (otherwise the status/read commands, which go through io_online(),
 *      would block until the end of the run): the online counter is
 *      atomic and cancel_check reads the cancellation fields with
 *      atomic loads (__atomic_load_n), which avoids any lock
 *      inversion ;
 *    - the worker receives a heap COPY of the descriptor (eng.pending
 *      is reused by the next command) ;
 *    - do_replay / do_canary write the response slot under eng.lock.
 * ---------------------------------------------------------------------
 */
#define _GNU_SOURCE 1        /* PTHREAD_MUTEX_RECURSIVE for eng.lock */
#endif

#include "orchestrate.h"
#include "spec_data.h"
#include "agents_data.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <string.h>
#include <unistd.h>

#include "aggregator.h"
#include "agent.h"
#include "contract_internal.h"
#include "scheduler.h"
#include "neuron.h"

#define ORC_MAX_QUEUE 16   /* pending descriptors while a run is live */
#include "sha256.h"
#include "tokenize.h"

/* The engine state: configuration handles, the last run, and
 * the response slot served by reads. */
static struct
  {
    struct orc_instio io;
    struct orc_storage *storage;
    bool valid;

    /* Last run */
    bool has_run;
    long long run_id;
    long long runs_rejected_busy;   /* E5: busy rejects, exposed in metrics */
    /* Bounded FIFO of queued descriptors (busy path): persisted as
     * run rows at submit time, started one by one as workers finish. */
    struct orc_descriptor queue[ORC_MAX_QUEUE];
    long long queue_ids[ORC_MAX_QUEUE];
    int queue_prio[ORC_MAX_QUEUE];   /* phase 4.2: priority per queued run */
    int queue_len;
    long long cancel_run_id;          /* phase 4.2: 0 = no cancel requested */
    /* phase 4.3: autoscaling */
    bool autoscale;
    int min_online;
    int max_online;
    long long idle_timeout;           /* seconds */
    time_t idle_since;                /* last time the engine was busy */
    long long canary_promoted;        /* phase 4.4 */
    long long canary_rolled_back;
    enum { RUN_IDLE = 0, RUN_RUNNING, RUN_DONE, RUN_FAILED,
           RUN_CANCELLED } run_state;
    struct orc_descriptor pending;  /* descriptor of the running run */
    pthread_mutex_t lock;
    /* Guards eng.io (instance table + online count) against the
     * run worker, which calls orc_scheduler_run without eng.lock.
     * Recursive because cancel_check re-enters it from inside
     * scheduler_run.  Lock order everywhere: eng.lock -> io_lock,
     * never the reverse (run_worker takes io_lock alone). */
    pthread_mutex_t io_lock;
    /* Serializes world-agent sessions (ORC_CMD_AGENT): orc_agent_run
     * uses static buffers and may busy-poll the dir: transport for up
     * to its 60 s deadline cap, so it must NOT run under eng.lock —
     * a dedicated mutex keeps status & co. answering meanwhile. */
    pthread_mutex_t agent_lock;
    /* Serializes run_worker invocations so the worker's static
     * desc/sched buffers can never overlap (recovery + spool replay
     * may spawn a second worker while one is live). */
    pthread_mutex_t worker_lock;
    int n_instances;
    struct
      {
        char topology[ORC_MAX_TOPOLOGY + 1];
        bool ok;
        int id;                  /* phase 4.1: global instance id */
        int node;                /* phase 4.1: owning node */
      } inst[ORC_MAX_INSTANCES];
    char strategy[16];
    struct orc_aggregate agg;       /* valid when run_state == RUN_DONE */
    int n_ok;

    /* Self-learning loop (autolearn): when enabled, every run whose
     * aggregate confidence reaches the threshold is archived into
     * training_data as an "autolearn://run-N" example (idempotent by
     * SHA-256), ready for /entrainement --from-feedback. */
    bool autolearn;
    double autolearn_threshold;
    long long autolearn_count;      /* examples archived so far */

    /* Response slot */
    char slot[ORC_MAX_RESPONSE];
    size_t slot_len;
  } eng;

/* Thread-local: on Hurd, libports can run several trivfs/netfs
 * callbacks (one per client request) on concurrent threads, so the
 * parse arena must not be shared between them. */
static _Thread_local char eng_scratch[ORC_SCRATCH];

/* Monotonic clock in ms — deadlines for the bounded I/O below. */
static long long
orch_now_ms (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* DoS caps on the synchronous command path.  Commands like shard /
 * conversation / fetch run under eng.lock across node I/O; a wedged
 * node, mount or /db must never pin every other command.  Each
 * command gets a hard wall-clock cap: on expiry it answers with a
 * clean "timeout" JSON line instead of holding the lock for the
 * unbounded I/O (a shard pass over wedged nodes is 30 s per shard
 * per read timeout, times the shard count). */
#define ORC_CMD_WALL_CAP_MS 60000      /* shard / conversation command */
/* Bounded I/O inside fetch_url: the settrans helpers and the
 * /page/status|content reads (httpfs) each get their own deadline. */
#define ORC_FETCH_CMD_TIMEOUT_MS 10000  /* one settrans helper */
#define ORC_FETCH_IO_TIMEOUT_MS 5000    /* one /page file read */

/* io field accessors — every touch of eng.io goes through io_lock so
 * the run worker (which holds io_lock across orc_scheduler_run) never
 * races a command thread.  Callers may already hold eng.lock; the
 * order eng.lock -> io_lock is global. */
static int
io_nodes (void)
{
  /* nodes/fleet/mode/base are immutable after orc_engine_init, so a
   * plain read is race-free; only online needs the atomic load. */
  return eng.io.nodes;
}

static int
io_online (void)
{
  return atomic_load (&eng.io.online);
}

static int
io_inst_begin (int id, struct orc_inst *inst)
{
  int rc;

  pthread_mutex_lock (&eng.io_lock);
  rc = orc_inst_begin (&eng.io, id, inst);
  pthread_mutex_unlock (&eng.io_lock);
  return rc;
}

/* utf8_sanitize_into — copy IN to OUT replacing every byte that does
 * not begin a valid UTF-8 sequence with the escaped U+FFFD, bounded by
 * CAP and NUL-terminated.  Used where an already-JSON fragment (a
 * /db row body) is embedded verbatim: the structure is kept, only
 * invalid UTF-8 is repaired, so the response line stays valid
 * UTF-8 JSON even when /db answers with hostile bytes. */
static void
utf8_sanitize_into (const char *in, char *out, size_t cap)
{
  size_t n = 0;

  for (const unsigned char *p = (const unsigned char *) in;
       *p != '\0' && n + 7 < cap; p++)
    {
      int sl = utf8_seq_len (p);

      if (sl > 0)
        {
          if (n + (size_t) sl + 1 >= cap)
            break;
          memcpy (out + n, p, (size_t) sl);
          n += (size_t) sl;
          p += sl - 1;
        }
      else
        n += (size_t) snprintf (out + n, cap - n, "\\uFFFD");
    }
  out[n] = '\0';
}

/* ---------------------------------------------------------------------
 *  Response slot
 * ------------------------------------------------------------------- */

static void
slot_set (size_t len)
{
  eng.slot_len = len;
}

/* ---------------------------------------------------------------------
 *  Status and result (the trio JSON, SPEC.md section 7)
 * ------------------------------------------------------------------- */

/* Build the status JSON (trio type 2) into BUF; returns the length,
 * 0 when it does not fit.  The caller holds eng.lock. */
static size_t
build_status_into (char *buf, size_t cap)
{
  size_t n = 0;
  int w;

  if (!eng.has_run)
    {
      w = snprintf (buf, cap, "{\"run_id\": 0, \"state\": \"idle\","
                   " \"nodes\": %d, \"queue_len\": %d, \"online\": %d,"
                   " \"instances\": []}",
                   io_nodes () > 0 ? io_nodes () : 1, eng.queue_len,
                   io_online ());
      return w > 0 && (size_t) w < cap ? (size_t) w : 0;
    }

  const char *state = eng.run_state == RUN_DONE ? "done"
                      : eng.run_state == RUN_RUNNING ? "running"
                      : eng.run_state == RUN_CANCELLED ? "cancelled" : "failed";

  w = snprintf (buf, cap, "{\"run_id\": %lld, \"state\": \"%s\", \"nodes\": %d,"
               " \"queue_len\": %d, \"online\": %d, \"instances\": [",
               __atomic_load_n (&eng.run_id, __ATOMIC_RELAXED), state,
               io_nodes () > 0 ? io_nodes () : 1,
               eng.queue_len, io_online ());
  if (w < 0 || (size_t) w >= cap)
    return 0;
  n = (size_t) w;

  for (int i = 0; i < eng.n_instances; i++)
    {
      char esc[ORC_MAX_TOPOLOGY * 6 + 1];

      json_escape (eng.inst[i].topology, esc, sizeof esc);
      if (i > 0 && n + 1 < cap)
        buf[n++] = ',';
      w = snprintf (buf + n, cap - n,
                    "{\"id\": %d, \"node\": %d, \"topology\": \"%s\","
                    " \"state\": \"%s\"}",
                    eng.inst[i].id ? eng.inst[i].id : i + 1,
                    eng.inst[i].node,
                    esc,
                    eng.inst[i].ok ? "done" : "failed");
      if (w < 0 || (size_t) w >= cap - n)
        return 0;
      n += (size_t) w;
    }
  w = snprintf (buf + n, cap - n, "]");
  if (w < 0 || (size_t) w >= cap - n)
    return 0;
  n += (size_t) w;
  /* phase 4.1: per-node placement counts of the last run */
  {
    int nodes = io_nodes () > 0 ? io_nodes () : 1;
    int counts[ORC_MAX_INSTANCES];

    memset (counts, 0, sizeof counts);
    for (int i = 0; i < eng.n_instances && i < ORC_MAX_INSTANCES; i++)
      if (eng.inst[i].ok && eng.inst[i].node < nodes)
        counts[eng.inst[i].node]++;
    w = snprintf (buf + n, cap - n, ", \"placement\": [");
    if (w < 0 || (size_t) w >= cap - n)
      return 0;
    n += (size_t) w;
    for (int k = 0; k < nodes; k++)
      {
        w = snprintf (buf + n, cap - n, "%s%d", k ? "," : "", counts[k]);
        if (w < 0 || (size_t) w >= cap - n)
          return 0;
        n += (size_t) w;
      }
    w = snprintf (buf + n, cap - n, "]}");
  }
  if (w < 0 || (size_t) w >= cap - n)
    return 0;
  return n + (size_t) w;
}

static void
build_status (void)
{
  eng.slot_len = build_status_into (eng.slot, sizeof eng.slot);
}

/* Build the result JSON (trio type 3) into BUF; returns the length,
 * 0 when it does not fit.  The caller holds eng.lock. */
static size_t
build_result_into (char *buf, size_t cap)
{
  /* The aggregated vector, serialized as a string (the trio type
   * 3 keeps "output" a string; the richer synthesis belongs to
   * the interface). */
  char outbuf[ORC_MAX_OUTPUT * 16 + 4];
  int w;

  if (!eng.has_run || eng.run_state != RUN_DONE)
    {
      if (eng.has_run)
        {
          /* A running or failed run has no aggregate yet: an
           * honest state, not an empty result. */
          w = snprintf (buf, cap,
                        "{\"run_id\": %lld, \"state\": \"%s\","
                        " \"aggregate_strategy\": \"%s\","
                        " \"output\": \"\", \"confidence\": 0}",
                        __atomic_load_n (&eng.run_id, __ATOMIC_RELAXED),
                        eng.run_state == RUN_RUNNING ? "running"
                        : eng.run_state == RUN_CANCELLED ? "cancelled"
                        : "failed",
                        eng.strategy);
        }
      else
        w = snprintf (buf, cap, "{\"empty\": true}");
      return w > 0 && (size_t) w < cap ? (size_t) w : 0;
    }

  if (orc_storage_json_vector (eng.agg.out, eng.agg.n, outbuf,
                               sizeof outbuf) == 0)
    return 0;
  w = snprintf (buf, cap,
                "{\"run_id\": %lld, \"state\": \"done\","
                " \"aggregate_strategy\": \"%s\","
                " \"output\": \"%s\", \"confidence\": %.3f}",
                __atomic_load_n (&eng.run_id, __ATOMIC_RELAXED),
                eng.strategy, outbuf, eng.agg.confidence);
  return w > 0 && (size_t) w < cap ? (size_t) w : 0;
}

static void
build_result (void)
{
  eng.slot_len = build_result_into (eng.slot, sizeof eng.slot);
}

/* ---------------------------------------------------------------------
 *  One run (asynchronous since phase 2)
 * ------------------------------------------------------------------- */

static void *run_worker (void *arg);
static void replay_pending_spool (void);   /* pending spool (chaos) */
static void resolve_auto_topologies (struct orc_descriptor *desc);
static int ensure_online (int n);          /* phase 4.3 */

/* Phase 4.2 cancellation predicate, polled by the scheduler between
 * instances: true when a cancel was requested for the live run. */
static bool
cancel_check (void *ctx)
{
  bool r;

  (void) ctx;
  /* Atomic loads only: this predicate runs while the worker holds
   * io_lock, and taking eng.lock here would invert the global lock
   * order eng.lock -> io_lock. */
  long long cancel = __atomic_load_n (&eng.cancel_run_id, __ATOMIC_RELAXED);
  long long live   = __atomic_load_n (&eng.run_id, __ATOMIC_RELAXED);

  r = cancel != 0 && cancel == live;
  return r;
}

/* Pop the head of the queue and start it as the live run (its run
 * row was persisted at submit time, so the id is reused).  Spawns
 * the worker thread, with an inline fallback.  Phase 4.2: shared by
 * the end-of-run drain and the crash recovery. */
static void
start_queued_head (void)
{
  static struct orc_descriptor next;   /* one worker at a time */
  pthread_t ntid;
  long long nid;

  pthread_mutex_lock (&eng.lock);
  if (eng.queue_len <= 0)
    {
      eng.idle_since = time (NULL);    /* phase 4.3: idle clock starts */
      pthread_mutex_unlock (&eng.lock);
      return;
    }
  nid = eng.queue_ids[0];
  next = eng.queue[0];
  memmove (eng.queue, eng.queue + 1,
           (size_t) (eng.queue_len - 1) * sizeof eng.queue[0]);
  memmove (eng.queue_ids, eng.queue_ids + 1,
           (size_t) (eng.queue_len - 1) * sizeof eng.queue_ids[0]);
  memmove (eng.queue_prio, eng.queue_prio + 1,
           (size_t) (eng.queue_len - 1) * sizeof eng.queue_prio[0]);
  eng.queue_len--;
  resolve_auto_topologies (&next);
  ensure_online (next.instances);      /* phase 4.3 */
  eng.pending = next;
  eng.has_run = true;
  __atomic_store_n (&eng.run_id, nid, __ATOMIC_RELAXED);
  eng.run_state = RUN_RUNNING;
  __atomic_store_n (&eng.cancel_run_id, 0, __ATOMIC_RELAXED);
  eng.n_instances = next.instances;
  eng.n_ok = 0;
  strcpy (eng.strategy, next.aggregate);
  for (int i = 0; i < next.instances && i < ORC_MAX_INSTANCES; i++)
    {
      strcpy (eng.inst[i].topology,
              next.topologies[i % next.n_topologies]);
      eng.inst[i].ok = false;
      eng.inst[i].id = 0;
      eng.inst[i].node = 0;
    }
  pthread_mutex_unlock (&eng.lock);
  /* Pass the worker its own copy: eng.pending is overwritten by the
   * next queued command while the worker is still copying it. */
  {
    struct orc_descriptor *pd = malloc (sizeof *pd);

    if (pd)
      *pd = eng.pending;
    if (pd && pthread_create (&ntid, NULL, run_worker, pd) == 0)
      pthread_detach (ntid);
    else
      {
        run_worker (pd);   /* run_worker frees the copy */

      }
  }
}

/* Worker thread of the current run: execute the descriptor over
 * the instances (the supervisor of the scheduler persists each
 * instance row and each incident), aggregate, then publish the
 * final state and the result slot. */
/* A3/A4 helpers, defined further down. */
static void persist_scored_instances (long long run_id,
                                      const struct orc_descriptor *desc,
                                      const struct orc_sched_result *sched,
                                      const struct orc_aggregate *agg);
static void update_aggregator_state (const struct orc_sched_result *sched,
                                     const struct orc_aggregate *agg);
static void autolearn_feedback (long long run_id,
                                const struct orc_descriptor *desc,
                                const struct orc_aggregate *agg);
static void resolve_auto_topologies (struct orc_descriptor *desc);

static void *
run_worker (void *arg)
{
  /* 64 KiB raw descriptor: keep it off the (small) thread stack.
   * One run at a time (busy reject), so a static is safe. */
  static struct orc_descriptor desc;
  struct orc_descriptor *heap_arg = arg;

  /* worker_lock serializes workers: crash recovery (start_queued_head
   * from orc_engine_recover) can spawn a worker while the spool-replay
   * worker is still draining — the static desc/sched below are
   * process-wide, so two live workers must never overlap them. */
  pthread_mutex_lock (&eng.worker_lock);

  if (heap_arg)
    {
      desc = *heap_arg;
      free (heap_arg);      /* the spawner heap-copied eng.pending */
    }
  else
    desc = eng.pending;     /* inline fallback, malloc failed */
  static struct orc_sched_result sched;   /* 135 KiB: off the worker stack */
  struct orc_aggregate agg;
  long long run_id;

  pthread_mutex_lock (&eng.lock);
  if (!eng.has_run)        /* stale worker spawned by recovery overlap */
    {
      pthread_mutex_unlock (&eng.lock);
      pthread_mutex_unlock (&eng.worker_lock);
      return NULL;
    }
  run_id = __atomic_load_n (&eng.run_id, __ATOMIC_RELAXED);
  pthread_mutex_unlock (&eng.lock);

  /* Deliberately NO io_lock across the whole scheduler pass: holding it
   * for the entire run would block every status/read command (they go
   * through io_online()/io_nodes()) until the run finishes.  eng.io's
   * online counter is atomic and scale_to is its only writer, and
   * cancel_check reads the cancel fields with atomic loads, so the
   * scheduler pass stays safe without the lock. */
  int sched_rc = orc_scheduler_run (&eng.io, eng.storage, &desc, run_id,
                                    &sched, cancel_check, NULL, 0);
  if (sched_rc < 0)
    {
      pthread_mutex_lock (&eng.lock);
      eng.run_state = RUN_FAILED;
      eng.idle_since = time (NULL);
      build_result ();
      pthread_mutex_unlock (&eng.lock);
      start_queued_head ();
      pthread_mutex_unlock (&eng.worker_lock);
      return NULL;
    }

  if (sched.cancelled)
    {
      /* Phase 4.2: cooperative cancel won mid-run — journal it (the
       * incidents table is the durable mark, /db has no update) and
       * publish the cancelled state. */
      struct orc_incident_row inc;

      inc.run_id = run_id;
      inc.instance_id = 0;
      inc.kind = "cancelled";
      orc_storage_write_incident (eng.storage, &inc, NULL);
      pthread_mutex_lock (&eng.lock);
      eng.run_state = RUN_CANCELLED;
      __atomic_store_n (&eng.cancel_run_id, 0, __ATOMIC_RELAXED);
      eng.idle_since = time (NULL);
      build_result ();
      pthread_mutex_unlock (&eng.lock);
      start_queued_head ();
      pthread_mutex_unlock (&eng.worker_lock);
      return NULL;
    }

  {
    int agg_ok = orc_aggregate (desc.aggregate, &sched, &agg) == 0;

    pthread_mutex_lock (&eng.lock);
    eng.n_instances = sched.n;
    eng.n_ok = sched.n_ok;
    for (int i = 0; i < sched.n && i < ORC_MAX_INSTANCES; i++)
      {
        strcpy (eng.inst[i].topology, sched.inst[i].topology);
        eng.inst[i].ok = sched.inst[i].ok;
        eng.inst[i].id = sched.inst[i].id;
        eng.inst[i].node = sched.inst[i].node;
      }
    if (!agg_ok)
      eng.run_state = RUN_FAILED;           /* no instance answered */
    else
      {
        eng.run_state = RUN_DONE;
        eng.agg = agg;
      }
    build_result ();
    pthread_mutex_unlock (&eng.lock);

    /* Phase A4: persist the instance rows with their scores, then
     * update the learned aggregation weights. */
    persist_scored_instances (run_id, &desc, &sched, agg_ok ? &agg : NULL);
    if (agg_ok)
      {
        update_aggregator_state (&sched, &agg);
        /* Self-learning loop: archive confident runs as training
         * examples (no-op unless autolearn is enabled). */
        autolearn_feedback (run_id, &desc, &agg);
      }
  }

  /* Busy-queue drain: when this run finishes, start the next queued
   * descriptor (it was already persisted as a run row at submit
   * time, so a crash between queue and start loses nothing). */
  pthread_mutex_lock (&eng.lock);
  eng.idle_since = time (NULL);
  pthread_mutex_unlock (&eng.lock);
  start_queued_head ();
  pthread_mutex_unlock (&eng.worker_lock);
  return NULL;
}

/* Submit one descriptor: persist the run first (durability from
 * the first execution), then hand it to a worker thread and
 * answer immediately.  Returns 0, or -1 with errno == EIO
 * (transport only). */
static int
submit_run (const struct orc_descriptor *desc)
{
  struct orc_run_row run_row;
  long long run_id = 0;
  pthread_t tid;
  int w;

  pthread_mutex_lock (&eng.lock);
  if (eng.has_run && eng.run_state == RUN_RUNNING)
    {
      /* One run executes at a time; the descriptor is PERSISTED as a
       * run row and queued (bounded FIFO), then started when the live
       * run finishes.  Only a full queue is rejected as busy. */
      if (eng.queue_len < ORC_MAX_QUEUE)
        {
          struct orc_run_row qrow;
          long long qid = 0;

          qrow.descriptor = desc->raw;
          qrow.aggregate_strategy = desc->aggregate;
          if (orc_storage_write_run (eng.storage, &qrow, &qid) == ORC_ST_OK)
            {
              /* Phase 4.2: priorities — higher priority first,
               * FIFO within a priority (stable insert after every
               * entry with prio >= the new one). */
              int pos = eng.queue_len;

              while (pos > 0 && eng.queue_prio[pos - 1] < desc->priority)
                pos--;
              memmove (eng.queue + pos + 1, eng.queue + pos,
                       (size_t) (eng.queue_len - pos)
                         * sizeof eng.queue[0]);
              memmove (eng.queue_ids + pos + 1, eng.queue_ids + pos,
                       (size_t) (eng.queue_len - pos)
                         * sizeof eng.queue_ids[0]);
              memmove (eng.queue_prio + pos + 1, eng.queue_prio + pos,
                       (size_t) (eng.queue_len - pos)
                         * sizeof eng.queue_prio[0]);
              eng.queue[pos] = *desc;
              eng.queue_ids[pos] = qid;
              eng.queue_prio[pos] = desc->priority;
              eng.queue_len++;
              w = snprintf (eng.slot, sizeof eng.slot,
                            "{\"run_id\": %lld, \"state\": \"queued\", "
                            "\"position\": %d, \"priority\": %d}",
                            qid, pos + 1, desc->priority);
              eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                               ? (size_t) w : 0;
              pthread_mutex_unlock (&eng.lock);
              return 0;
            }
        }
      eng.runs_rejected_busy++;
      w = snprintf (eng.slot, sizeof eng.slot,
                    "{\"busy\": true, \"run_id\": %lld, \"state\": \"running\"}",
                    __atomic_load_n (&eng.run_id, __ATOMIC_RELAXED));
      eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                       ? (size_t) w : 0;
      pthread_mutex_unlock (&eng.lock);
      return 0;
    }

  /* Phase A4: "topologies": "auto" resolves against the learned
   * history before the run is persisted and executed. */
  {
    static struct orc_descriptor rdesc;

    rdesc = *desc;
    resolve_auto_topologies (&rdesc);
    desc = &rdesc;
  }

  run_row.descriptor = desc->raw;
  run_row.aggregate_strategy = desc->aggregate;
  {
    enum orc_storage_status st =
      orc_storage_write_run (eng.storage, &run_row, &run_id);

    if (st == ORC_ST_TRANSPORT)
      {
        pthread_mutex_unlock (&eng.lock);
        errno = EIO;                        /* transport only */
        return -1;
      }
    if (st != ORC_ST_OK)
      {
        /* The base refused the row (a constraint is a status):
         * the run is not started, the caller learns why in the
         * response line — no EIO, no partial state. */
        slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                        ORC_INVALID_VALUE, "run"));
        pthread_mutex_unlock (&eng.lock);
        return 0;
      }
  }

  /* phase 4.3: the fleet scales up to the run's instance count */
  ensure_online (desc->instances);
  eng.has_run = true;
  __atomic_store_n (&eng.run_id, run_id, __ATOMIC_RELAXED);
  eng.run_state = RUN_RUNNING;
  eng.n_instances = desc->instances;
  eng.n_ok = 0;
  strcpy (eng.strategy, desc->aggregate);
  for (int i = 0; i < desc->instances && i < ORC_MAX_INSTANCES; i++)
    {
      strcpy (eng.inst[i].topology,
              desc->topologies[i % desc->n_topologies]);
      eng.inst[i].ok = false;
    }
  eng.pending = *desc;

  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"run_id\": %lld, \"state\": \"submitted\"}", run_id);
  eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;

  {
    /* Heap-copy the descriptor for the worker (see start_queued_head). */
    struct orc_descriptor *pd = malloc (sizeof *pd);

    if (pd)
      *pd = eng.pending;
    if (pd && pthread_create (&tid, NULL, run_worker, pd) == 0)
      pthread_detach (tid);
    else
      {
        /* No thread available: run inline so the contract still
         * holds (the response becomes the final result). */
        pthread_mutex_unlock (&eng.lock);
        run_worker (pd);   /* NULL ok: falls back to eng.pending;
                              run_worker frees the copy */
        return 0;
      }
  }
  pthread_mutex_unlock (&eng.lock);
  return 0;
}

/* ---------------------------------------------------------------------
 *  Phase 3: fetch — acquire a URL through httpfs, archive the content
 *  in training_data (before any use), tokenize it into an input
 *  vector.
 * ------------------------------------------------------------------- */

static struct orc_config eng_cfg;

#define FETCH_MOUNT   "/page"
#define FETCH_MAX_BODY (200u * 1024u)

/* shell_quote — S into DST as a single-quoted /bin/sh word. */
static void
shell_quote (char *dst, size_t dstsz, const char *s)
{
  size_t n = 0;

  if (dstsz == 0)
    return;
  dst[n++] = '\'';
  /* SECURITY: reserve room for the worst case of one iteration (a
   * quote expands to 4 bytes) PLUS the closing quote and the NUL
   * written after the loop — the old bound (n + 3 < dstsz) let the
   * closing '\''/NUL land one or two bytes past dstsz when a long
   * run of quotes ended exactly at the limit (ASAN: stack-buffer-
   * overflow, fetch url of ~550 quotes). */
  for (const char *p = s; *p != '\0' && n + 5 < dstsz; p++)
    {
      if (*p == '\'')
        {
          dst[n++] = '\'';
          dst[n++] = '\\';
          dst[n++] = '\'';
          dst[n++] = '\'';
        }
      else
        dst[n++] = *p;
    }
  dst[n++] = '\'';
  dst[n] = '\0';
}

/* find_httpfs — the httpfs translator binary for the fetch mount. */
static const char *
find_httpfs (void)
{
  const char *env;

  if (eng_cfg.httpfs != NULL && eng_cfg.httpfs[0] != '\0')
    return eng_cfg.httpfs;
  /* Env overrides are honored only for non-root: a root translator
     must not execute an attacker-controlled binary path from its
     environment. */
  env = getenv ("HTTPFS_BIN");
  if (env != NULL && env[0] != '\0' && geteuid () != 0
      && access (env, X_OK) == 0)
    return env;
  if (access ("/root/src/httpfs-translator/src/httpfs", X_OK) == 0)
    return "/root/src/httpfs-translator/src/httpfs";
  if (access ("/root/GNU-AI/httpfs-translator/src/httpfs", X_OK) == 0)
    return "/root/GNU-AI/httpfs-translator/src/httpfs";
  if (access ("/usr/local/bin/httpfs", X_OK) == 0)
    return "/usr/local/bin/httpfs";
  return "httpfs";
}

/* read_small_file — whole content of PATH into BUF; returns the
 * length, or -1.  O_NONBLOCK + poll with a wall-clock deadline: a
 * wedged httpfs (e.g. /page/status left as a writer-less FIFO, so
 * the blocking open/read never returns) must fail as a transport
 * error, not pin the engine — do_fetch runs under eng.lock. */
static long
read_small_file (const char *path, char *buf, size_t cap)
{
  long long deadline = orch_now_ms () + ORC_FETCH_IO_TIMEOUT_MS;
  int fd = open (path, O_RDONLY | O_NONBLOCK);
  size_t total = 0;

  if (fd < 0)
    return -1;
  for (;;)
    {
      struct pollfd pfd = { fd, POLLIN, 0 };
      long long rem = deadline - orch_now_ms ();
      int pr = poll (&pfd, 1, rem < 0 ? 0 : (int) rem);
      ssize_t r;

      if (pr < 0)
        {
          if (errno == EINTR)
            continue;
          close (fd);
          return -1;
        }
      if (pr == 0)
        {
          close (fd);
          errno = ETIMEDOUT;
          return -1;
        }
      if (total >= cap - 1)
        break;
      r = read (fd, buf + total, cap - 1 - total);
      if (r < 0)
        {
          if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            continue;
          close (fd);
          return -1;
        }
      if (r == 0)
        break;
      total += (size_t) r;
    }
  close (fd);
  buf[total] = '\0';
  return (long) total;
}

/* system_bounded — like system(3) but with a wall-clock deadline:
 * fork + sh -c, waitpid(WNOHANG) polling, SIGKILL on expiry.  A
 * hung helper (settrans waiting on a wedged translator) must not
 * block the command thread forever.  Returns the exit status, or
 * -1 with errno == ETIMEDOUT when the deadline fired. */
static int
system_bounded (const char *cmd, int timeout_ms)
{
  long long deadline = orch_now_ms () + timeout_ms;
  pid_t pid = fork ();

  if (pid < 0)
    return -1;
  if (pid == 0)
    {
      execlp ("sh", "sh", "-c", cmd, (char *) NULL);
      _exit (127);
    }
  for (;;)
    {
      int status;
      pid_t r = waitpid (pid, &status, WNOHANG);

      if (r == pid)
        return WIFEXITED (status) ? WEXITSTATUS (status) : 128;
      if (r < 0)
        {
          if (errno == EINTR)
            continue;
          return -1;
        }
      if (orch_now_ms () >= deadline)
        {
          kill (pid, SIGKILL);
          while (waitpid (pid, &status, 0) < 0 && errno == EINTR)
            ;
          errno = ETIMEDOUT;
          return -1;
        }
      usleep (20000);
    }
}

/* fetch_url — mount httpfs on FETCH_MOUNT for URL, read the HTTP
 * status and the body (bounded), archive the content in
 * training_data, and tokenize it into VEC.  Returns 0 and fills
 * STATUS/ID/BLEN/VEC/NVEC, or -1 (transport/mount). */
static int
fetch_url (const char *url, long *status, long long *id, size_t *blen,
           double *vec, int *nvec)
{
  char q[2200], b[2200], cmd[4800];
  static char body[FETCH_MAX_BODY + 1];
  char stbuf[64];
  long slen;
  char sum[65];
  struct orc_training_row row;
  char *nl;

  shell_quote (q, sizeof q, url);
  shell_quote (b, sizeof b, find_httpfs ());
  snprintf (cmd, sizeof cmd,
            "settrans -g " FETCH_MOUNT " 2>/dev/null; "
            "rm -rf " FETCH_MOUNT " 2>/dev/null; "
            "touch " FETCH_MOUNT "; "
            "settrans -a " FETCH_MOUNT " %s %s 2>/dev/null", b, q);
  /* SECURITY/DoS: every helper and every /page read below is
   * deadline-bounded — a blackholed URL (httpfs never answers, or
   * /page/status is left as a writer-less FIFO) must fail as a
   * transport error, not hold eng.lock forever (do_fetch runs under
   * it). */
  if (system_bounded (cmd, ORC_FETCH_CMD_TIMEOUT_MS) != 0)
    return -1;

  slen = read_small_file (FETCH_MOUNT "/status", stbuf, sizeof stbuf);
  if (slen <= 0)
    {
      system_bounded ("settrans -g " FETCH_MOUNT " 2>/dev/null",
                      ORC_FETCH_CMD_TIMEOUT_MS);
      errno = EIO;
      return -1;
    }
  *status = strtol (stbuf, &nl, 10);

  *blen = 0;
  if (*status >= 200 && *status < 300)
    {
      long r = read_small_file (FETCH_MOUNT "/content", body,
                                sizeof body);

      if (r > 0)
        *blen = (size_t) r;
    }

  /* Archive BEFORE any use (PLAN phase 3), even a non-200 (the 404
   * trace belongs to training_data too). */
  orc_sha256_hex (body, *blen, sum);
  row.source_url = url;
  row.http_status = *status;
  row.content = body;
  row.checksum = sum;
  {
    enum orc_storage_status st = orc_storage_write_training (eng.storage,
                                                            &row, id);

    if (st == ORC_ST_TRANSPORT)
      {
        system_bounded ("settrans -g " FETCH_MOUNT " 2>/dev/null",
                        ORC_FETCH_CMD_TIMEOUT_MS);
        errno = EIO;
        return -1;
      }
  }

  *nvec = orc_tokenize (body, *blen, vec, ORC_MAX_INPUT);
  system_bounded ("settrans -g " FETCH_MOUNT " 2>/dev/null",
                  ORC_FETCH_CMD_TIMEOUT_MS);
  return 0;
}

/* do_fetch — {"command":"fetch","url":...}: archive + tokenize, and
 * answer with the vector so the caller can run on it. */
static void
do_fetch (const char *url)
{
  long status = 0;
  long long id = 0;
  size_t blen = 0;
  double vec[ORC_MAX_INPUT];
  int nvec = 0;
  char esc[2048 * 2];
  char vecbuf[ORC_MAX_INPUT * 16 + 4];
  int w;

  if (fetch_url (url, &status, &id, &blen, vec, &nvec) < 0)
    {
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                      ORC_INVALID_VALUE, "fetch"));
      return;
    }
  json_escape (url, esc, sizeof esc);
  if (orc_storage_json_vector (vec, nvec, vecbuf, sizeof vecbuf) == 0)
    strcpy (vecbuf, "[]");
  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"url\": \"%s\", \"http_status\": %ld, \"id\": %lld,"
                " \"bytes\": %zu, \"vector\": %s}",
                esc, status, id, blen, vecbuf);
  eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
}

/* do_fetch_run — fetch_run: archive the URL, then submit a run whose
 * input vector is the tokenized content. */
static int
do_fetch_run (const struct orc_request *req)
{
  long status = 0;
  long long id = 0;
  size_t blen = 0;
  double vec[ORC_MAX_INPUT];
  int nvec = 0;
  static struct orc_descriptor desc;   /* 64 KiB raw: off the stack */
  desc = req->desc;
  int rc;

  if (fetch_url (req->url, &status, &id, &blen, vec, &nvec) < 0)
    return -1;                              /* EIO: transport */
  desc.n_input = nvec;
  memcpy (desc.input, vec, (size_t) nvec * sizeof *vec);
  /* The persisted descriptor keeps the fetched input: rebuild the
   * raw line cheaply is not possible, so persist the original run
   * object — the vector is reproducible from the archived content. */
  rc = submit_run (&desc);
  return rc;
}

/* do_agents — {"command":"agents"} / (agents): the embedded list of the
 * GNU AI agents (.opencode/agents + agents-registry.json of the
 * GNU-AI-SOFTWARE repo, generated into src/agents_data.c). */
static void
do_agents (void)
{
  const char *r = orc_agents_json ();
  size_t n = strlen (r);

  if (n >= sizeof eng.slot)
    {
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                      ORC_INVALID_TOOLONG, "agents"));
      return;
    }
  memcpy (eng.slot, r, n);
  eng.slot_len = n;
}

/* do_spec — {"command":"spec","name":"common-lisp"}: answer with the embedded
 * reference standard (ANSI X3.226-1994) that documents ALL the
 * features of the language, e.g. ANSI Common Lisp with CLOS, the condition
 * system and the CLHS chapters of https://www.lispworks.com/documentation/HyperSpec/.
 * The response body is the generated table of src/spec_data.c (from
 * docs/standards/common-lisp/ in the GNU AI repo): identity of the document
 * (url, version) and its full scope (packages, CLHS chapters, language
 * features, books), so a script can rely on it without fetching anything. */
static void
do_spec (const char *name)
{
  size_t n = 0;
  const char *r = orc_spec_response (name, &n);

  if (r == NULL || n >= sizeof eng.slot)
    {
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                      ORC_INVALID_VALUE, "spec"));
      return;
    }
  memcpy (eng.slot, r, n);
  eng.slot_len = n;
}

/* ---------------------------------------------------------------------
 *  Shared A3/A4 read buffers: select rows and the replayed descriptor
 *  are large — static, never on the (small) demuxer stack.  The
 *  scanner arena reserves len-pos+1 per string, so parsing a whole
 *  select body needs its own arena, bigger than eng_scratch.
 * ------------------------------------------------------------------- */
static char a3_rows[256u * 1024u];
static char a3_desc[ORC_MAX_LINE];
static char a3_scratch[256u * 1024u];

/* ---------------------------------------------------------------------
 *  Phase A4: scores, learned aggregation weights, auto topologies
 * ------------------------------------------------------------------- */

/* cosine — cosine similarity of two vectors; the A4 instance score
 * is the agreement of one instance with the aggregate. */
static double
orc_cosine (const double *a, int na, const double *b, int nb)
{
  int n = na < nb ? na : nb;
  double dot = 0, aa = 0, bb = 0;

  for (int i = 0; i < n; i++)
    {
      dot += a[i] * b[i];
      aa += a[i] * a[i];
      bb += b[i] * b[i];
    }
  if (aa <= 0 || bb <= 0)
    return 0;
  return dot / (sqrt (aa) * sqrt (bb));
}

/* persist_scored_instances — write the run_instances rows of a run
 * with their A4 score (cosine with the aggregate). */
static void
persist_scored_instances (long long run_id,
                          const struct orc_descriptor *desc,
                          const struct orc_sched_result *sched,
                          const struct orc_aggregate *agg)
{
  /* a3_rows/a3_scratch are shared with the command thread
     (history/replay/metrics): serialize on eng.lock.  Lock order is
     always eng.lock -> storage, never the reverse. */
  pthread_mutex_lock (&eng.lock);
    for (int i = 0; i < sched->n; i++)
      {
        struct orc_inst_row row;
        char input_json[1024];
        char output_json[ORC_MAX_OUTPUT * 16 + 4];
        long long id = 0;

        row.run_id = run_id;
        row.topology = sched->inst[i].topology;
        if (orc_storage_json_vector (desc->input, desc->n_input, input_json,
                                     sizeof input_json) == 0)
          strcpy (input_json, "null");
        row.input = input_json;
        if (sched->inst[i].ok)
          {
            if (orc_storage_json_vector (sched->inst[i].out,
                                         sched->inst[i].n_out, output_json,
                                         sizeof output_json) == 0)
              strcpy (output_json, "null");
            row.output = output_json;
          }
        else
          row.output = NULL;
        row.status = sched->inst[i].ok ? "ok" : "failed";
        row.has_score = sched->inst[i].ok && agg != NULL;
        row.score = row.has_score
                    ? orc_cosine (sched->inst[i].out, sched->inst[i].n_out,
                                  agg->out, agg->n)
                    : 0;
        (void) orc_storage_write_instance (eng.storage, &row, &id);
      }
  pthread_mutex_unlock (&eng.lock);
}

/* autolearn_feedback — the self-learning loop: when autolearn is on
 * and the aggregate confidence reaches the threshold, archive the
 * (input, output) pair of the run into training_data as an
 * "autolearn://run-N" example.  The SHA-256 checksum makes the write
 * idempotent: replaying the same run never duplicates the example.
 * The archived examples are re-ingested by /entrainement
 * --from-feedback (phase B4), closing the loop run → score →
 * training data → model. */
static void
autolearn_feedback (long long run_id, const struct orc_descriptor *desc,
                    const struct orc_aggregate *agg)
{
  /* a3_rows/a3_scratch are shared with the command thread
     (history/replay/metrics): serialize on eng.lock.  Lock order is
     always eng.lock -> storage, never the reverse. */
  pthread_mutex_lock (&eng.lock);
    bool enabled;
    double threshold;
    char content[8192];
    char url[64];
    char sum[65];
    struct orc_training_row row;
    long long id = 0;
    size_t off = 0;

    /* already under eng.lock (wrapper above) */
    enabled = eng.autolearn;
    threshold = eng.autolearn_threshold;

    if (!enabled || agg->confidence < threshold)
      goto unlock;

    off += (size_t) snprintf (content + off, sizeof content - off,
                              "{\"input\": [");
    for (int i = 0; i < desc->n_input && off < sizeof content - 32; i++)
      off += (size_t) snprintf (content + off, sizeof content - off, "%s%.6g",
                                i > 0 ? ", " : "", desc->input[i]);
    off += (size_t) snprintf (content + off, sizeof content - off,
                              "], \"output\": [");
    for (int i = 0; i < agg->n && off < sizeof content - 32; i++)
      off += (size_t) snprintf (content + off, sizeof content - off, "%s%.6g",
                                i > 0 ? ", " : "", agg->out[i]);
    /* The checksum covers ONLY the (input, output) pair: run_id and
     * confidence are metadata, so re-running the same task dedups. */
    {
      size_t klen = off + (size_t) snprintf (content + off,
                                             sizeof content - off, "]");
      orc_sha256_hex (content, klen, sum);
      snprintf (content + off, sizeof content - off,
                "], \"run_id\": %lld, \"confidence\": %.3f}",
                run_id, agg->confidence);
    }
    snprintf (url, sizeof url, "autolearn://run-%lld", run_id);
    row.source_url = url;
    row.http_status = 0;
    row.content = content;
    row.checksum = sum;
    if (orc_storage_write_training (eng.storage, &row, &id) == ORC_ST_OK)
      {
        eng.autolearn_count++;   /* already under eng.lock (wrapper) */
      }
    /* DUPLICATE: the same run was already archived — nothing to do. */
    goto out;
unlock:
out:
  pthread_mutex_unlock (&eng.lock);
}

/* update_aggregator_state — after each run, EMA of the mean score per
 * topology, versioned (append-only: latest version wins). */
static void
update_aggregator_state (const struct orc_sched_result *sched,
                         const struct orc_aggregate *agg)
{
  /* a3_rows/a3_scratch are shared with the command thread
     (history/replay/metrics): serialize on eng.lock.  Lock order is
     always eng.lock -> storage, never the reverse. */
  pthread_mutex_lock (&eng.lock);
    for (int i = 0; i < sched->n; i++)
      {
        const char *topo;
        double sum = 0;
        int cnt = 0;
        long count = 0;
        long long version = 1;
        double old_weight = -1;
        struct orc_aggregator_row row;
        long long id = 0;

        if (!sched->inst[i].ok)
          continue;
        topo = sched->inst[i].topology;
        for (int j = 0; j < sched->n; j++)
          if (sched->inst[j].ok && strcmp (sched->inst[j].topology, topo) == 0)
            {
              sum += orc_cosine (sched->inst[j].out, sched->inst[j].n_out,
                                 agg->out, agg->n);
              cnt++;
            }
        if (cnt == 0)
          continue;

        /* current version/weight of this topology (latest row) */
        if (orc_storage_select (eng.storage, "aggregator_state", "topology",
                                topo, 64, a3_rows, sizeof a3_rows,
                                &count) == ORC_ST_OK)
          {
            struct scanner sc;

            scan_init (&sc, a3_rows, strlen (a3_rows), a3_scratch,
                       sizeof a3_scratch);
            while (sc.pos < sc.len)
              {
                char tbuf[ORC_MAX_TOPOLOGY + 1] = "";
                char vbuf[24] = "";
                char wbuf[32] = "";

                skip_ws (&sc);
                if (peek (&sc) != '{')
                  break;
                next (&sc);
                skip_ws (&sc);
                if (peek (&sc) != '}')
                  for (;;)
                    {
                      size_t kl = 0;
                      const char *k = parse_string (&sc, &kl);
                      size_t v0, v1;

                      if (k == NULL)
                        break;
                      skip_ws (&sc);
                      if (next (&sc) != ':')
                        break;
                      skip_ws (&sc);
                      if (skip_value (&sc, &v0, &v1) < 0)
                        break;
                      if (kl == 8 && memcmp (k, "topology", 8) == 0)
                        {
                          size_t n = v1 - v0;

                          if (n >= 2 && n - 2 < sizeof tbuf)
                            {
                              memcpy (tbuf, sc.s + v0 + 1, n - 2);
                              tbuf[n - 2] = '\0';
                            }
                        }
                      else if (kl == 7 && memcmp (k, "version", 7) == 0)
                        {
                          size_t n = v1 - v0;

                          if (n < sizeof vbuf)
                            {
                              memcpy (vbuf, sc.s + v0, n);
                              vbuf[n] = '\0';
                            }
                        }
                      else if (kl == 6 && memcmp (k, "weight", 6) == 0)
                        {
                          size_t n = v1 - v0;

                          if (n < sizeof wbuf)
                            {
                              memcpy (wbuf, sc.s + v0, n);
                              wbuf[n] = '\0';
                            }
                        }
                      skip_ws (&sc);
                      {
                        int c = next (&sc);

                        if (c == ',')
                          {
                            skip_ws (&sc);
                            continue;
                          }
                        break;
                      }
                    }
                if (tbuf[0] != '\0')
                  {
                    long long cv = atoll (vbuf);

                    if (cv >= version)
                      {
                        version = cv + 1;
                        old_weight = atof (wbuf);
                      }
                  }
                skip_ws (&sc);
                if (peek (&sc) == ',')
                  next (&sc);
              }
          }

        row.topology = topo;
        row.version = version;
        row.weight = old_weight >= 0
                     ? 0.7 * old_weight + 0.3 * (sum / cnt)
                     : sum / cnt;
        (void) orc_storage_write_aggregator (eng.storage, &row, &id);
      }
  pthread_mutex_unlock (&eng.lock);
}

/* resolve_auto_topologies — "topologies": "auto" picks the K best
 * topologies of the learned history (K = instances, capped); with an
 * empty history it falls back to the default topology. */
static void
resolve_auto_topologies (struct orc_descriptor *desc)
{
  long count = 0;
  struct
    {
      char topology[ORC_MAX_TOPOLOGY + 1];
      double weight;
    } best[ORC_MAX_TOPOLOGIES];
  int nbest = 0;

  if (!desc->auto_topologies)
    return;
  desc->n_topologies = 0;

  if (orc_storage_select (eng.storage, "aggregator_state", NULL, NULL,
                          64, a3_rows, sizeof a3_rows,
                          &count) == ORC_ST_OK && count > 0)
    {
      struct scanner sc;

      scan_init (&sc, a3_rows, strlen (a3_rows), a3_scratch,
                 sizeof a3_scratch);
      while (sc.pos < sc.len && nbest < ORC_MAX_TOPOLOGIES)
        {
          char tbuf[ORC_MAX_TOPOLOGY + 1] = "";
          char wbuf[32] = "";
          double w = 0;
          int slot = -1;

          skip_ws (&sc);
          if (peek (&sc) != '{')
            break;
          next (&sc);
          skip_ws (&sc);
          if (peek (&sc) != '}')
            for (;;)
              {
                size_t kl = 0;
                const char *k = parse_string (&sc, &kl);
                size_t v0, v1;

                if (k == NULL)
                  break;
                skip_ws (&sc);
                if (next (&sc) != ':')
                  break;
                skip_ws (&sc);
                if (skip_value (&sc, &v0, &v1) < 0)
                  break;
                if (kl == 8 && memcmp (k, "topology", 8) == 0)
                  {
                    size_t n = v1 - v0;

                    if (n >= 2 && n - 2 < sizeof tbuf)
                      {
                        memcpy (tbuf, sc.s + v0 + 1, n - 2);
                        tbuf[n - 2] = '\0';
                      }
                  }
                else if (kl == 6 && memcmp (k, "weight", 6) == 0)
                  {
                    size_t n = v1 - v0;

                    if (n < sizeof wbuf)
                      {
                        memcpy (wbuf, sc.s + v0, n);
                        wbuf[n] = '\0';
                      }
                  }
                skip_ws (&sc);
                {
                  int c = next (&sc);

                  if (c == ',')
                    {
                      skip_ws (&sc);
                      continue;
                    }
                  break;
                }
              }
          w = atof (wbuf);
          if (tbuf[0] != '\0')
            {
              /* keep the best distinct topologies by weight */
              for (int b = 0; b < nbest; b++)
                if (strcmp (best[b].topology, tbuf) == 0)
                  {
                    if (w > best[b].weight)
                      best[b].weight = w;
                    slot = -2;
                    break;
                  }
              if (slot == -1 && nbest < ORC_MAX_TOPOLOGIES)
                {
                  strcpy (best[nbest].topology, tbuf);
                  best[nbest].weight = w;
                  nbest++;
                }
            }
          skip_ws (&sc);
          if (peek (&sc) == ',')
            next (&sc);
        }
      /* sort by weight desc (insertion, small n) */
      for (int a = 0; a < nbest; a++)
        for (int b = a + 1; b < nbest; b++)
          if (best[b].weight > best[a].weight)
            {
              double tw = best[a].weight;
              char tt[ORC_MAX_TOPOLOGY + 1];

              strcpy (tt, best[a].topology);
              best[a].weight = best[b].weight;
              strcpy (best[a].topology, best[b].topology);
              best[b].weight = tw;
              strcpy (best[b].topology, tt);
            }
      {
        int k = desc->instances < nbest ? desc->instances : nbest;

        for (int a = 0; a < k; a++)
          {
            strcpy (desc->topologies[desc->n_topologies++],
                    best[a].topology);
          }
      }
    }

  if (desc->n_topologies == 0)
    {
      strcpy (desc->topologies[0], "8,16,4");
      desc->n_topologies = 1;
    }
  desc->auto_topologies = false;
}

/* ---------------------------------------------------------------------
 *  Phase A3: replay and history (the read half of the storage layer)
 * ------------------------------------------------------------------- */

/* do_history — per-topology counters from run_instances. */
static void
do_history (void)
{
  static struct
    {
      char topology[ORC_MAX_TOPOLOGY + 1];
      long total;
      long ok;
    } tops[64];
  long count = 0;
  enum orc_storage_status st;
  struct scanner sc;
  int ntops = 0;
  size_t len = 0;
  int w;

  pthread_mutex_lock (&eng.lock);

  st = orc_storage_select (eng.storage, "run_instances", NULL, NULL,
                           4096, a3_rows, sizeof a3_rows, &count);
  if (st == ORC_ST_TRANSPORT)
    {
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       ORC_INVALID_VALUE, "transport"));
      pthread_mutex_unlock (&eng.lock);
      return;
    }

  /* Scan the whole body object by object. */
  ntops = 0;
  scan_init (&sc, a3_rows, strlen (a3_rows), a3_scratch,
             sizeof a3_scratch);
  while (sc.pos < sc.len && ntops < 64)
    {
      char topo[ORC_MAX_TOPOLOGY + 1] = "";
      char status[16] = "";
      int t = -1;

      skip_ws (&sc);
      if (peek (&sc) != '{')
        break;
      next (&sc);
      /* walk the object keys */
      skip_ws (&sc);
      if (peek (&sc) != '}')
        for (;;)
          {
            size_t kl = 0;
            const char *k = parse_string (&sc, &kl);
            size_t v0, v1;

            if (k == NULL)
              break;
            skip_ws (&sc);
            if (next (&sc) != ':')
              break;
            skip_ws (&sc);
            if (skip_value (&sc, &v0, &v1) < 0)
              break;
            if (kl == 8 && memcmp (k, "topology", 8) == 0)
              {
                size_t n = v1 - v0;

                if (n >= 2 && n - 2 < sizeof topo)
                  {
                    memcpy (topo, sc.s + v0 + 1, n - 2);
                    topo[n - 2] = '\0';
                  }
              }
            else if (kl == 6 && memcmp (k, "status", 6) == 0)
              {
                size_t n = v1 - v0;

                if (n >= 2 && n - 2 < sizeof status)
                  {
                    memcpy (status, sc.s + v0 + 1, n - 2);
                    status[n - 2] = '\0';
                  }
              }
            skip_ws (&sc);
            {
              int c = next (&sc);

              if (c == ',')
                {
                  skip_ws (&sc);
                  continue;
                }
              break;
            }
          }
      if (topo[0] != '\0')
        {
          for (t = 0; t < ntops; t++)
            if (strcmp (tops[t].topology, topo) == 0)
              break;
          if (t == ntops && ntops < 64)
            {
              strcpy (tops[ntops].topology, topo);
              ntops++;
            }
          if (t < ntops)
            {
              tops[t].total++;
              if (strcmp (status, "ok") == 0)
                tops[t].ok++;
            }
        }
      skip_ws (&sc);
      if (peek (&sc) == ',')
        next (&sc);
    }

  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"command\": \"history\", \"run_id\": %lld, "
                "\"topologies\": [",
                __atomic_load_n (&eng.run_id, __ATOMIC_RELAXED));
  if (w < 0 || (size_t) w >= sizeof eng.slot)
    {
      eng.slot_len = 0;
      pthread_mutex_unlock (&eng.lock);
      return;
    }
  len = (size_t) w;
  for (int t = 0; t < ntops; t++)
    {
      /* SECURITY: the topology comes from a /db row (hostile bytes
       * possible) — escape + UTF-8-sanitize it or the line breaks /
       * becomes invalid UTF-8. */
      char esc[(ORC_MAX_TOPOLOGY + 1) * 6 + 1];

      json_escape (tops[t].topology, esc, sizeof esc);
      w = snprintf (eng.slot + len, sizeof eng.slot - len,
                    "%s{\"topology\": \"%s\", \"total\": %ld, "
                    "\"ok\": %ld, \"failed\": %ld}",
                    t > 0 ? "," : "", esc, tops[t].total,
                    tops[t].ok, tops[t].total - tops[t].ok);
      if (w < 0 || (size_t) w >= sizeof eng.slot - len)
        break;
      len += (size_t) w;
    }
  w = snprintf (eng.slot + len, sizeof eng.slot - len, "]}");
  if (w < 0 || (size_t) w >= sizeof eng.slot - len)
    {
      eng.slot_len = 0;
      pthread_mutex_unlock (&eng.lock);
      return;
    }
  eng.slot_len = len + (size_t) w;
  pthread_mutex_unlock (&eng.lock);
}

/* do_replay — re-execute a persisted run from the archive (no fetch,
 * instances mounted locally) and compare with the stored output. */
static void
do_replay (long long run_id)
{
  /* Private buffers: a3_rows/a3_scratch are shared with the worker
   * thread (persist_scored_instances & co. run WITHOUT eng.lock), so
   * the unlocked replay section below must not touch them.  replay_lock
   * serializes concurrent replay commands against each other. */
  static pthread_mutex_t replay_lock = PTHREAD_MUTEX_INITIALIZER;
  static char r_rows[256u * 1024u];
  static char r_scratch[256u * 1024u];

  pthread_mutex_lock (&replay_lock);
  /* the select+scan head runs under eng.lock (order eng.lock -> storage) */
  pthread_mutex_lock (&eng.lock);
    char idbuf[24];
    long count = 0;
    enum orc_storage_status st;
    static struct orc_request req2;       /* 72 KiB: off the stack */
    struct scanner sc;
    static struct orc_sched_result sched;   /* 135 KiB: off the demuxer stack */
    struct orc_aggregate agg;
    struct orc_run_row run_row;
    long long new_id = 0;
    double sv[ORC_MAX_OUTPUT];
    int sn = 0;
    bool match = false;
    int w;

    snprintf (idbuf, sizeof idbuf, "%lld", run_id);
    st = orc_storage_select (eng.storage, "runs", "id", idbuf, 1,
                             r_rows, sizeof r_rows, &count);
    if (st != ORC_ST_OK)
      {
        w = snprintf (eng.slot, sizeof eng.slot,
                      "{\"command\": \"replay\", \"run_id\": %lld, "
                      "\"error\": \"not_found\"}", run_id);
        eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                         ? (size_t) w : 0;
        goto r_unlock;
      }

    /* First row: extract the descriptor (and the strategy). */
    scan_init (&sc, r_rows, strlen (r_rows), r_scratch,
               sizeof r_scratch);
    skip_ws (&sc);
    if (peek (&sc) == '{')
      next (&sc);
    a3_desc[0] = '\0';
    {
      /* walk keys of the first row object */
      skip_ws (&sc);
      if (peek (&sc) != '}')
        for (;;)
          {
            size_t kl = 0;
            const char *k = parse_string (&sc, &kl);
            size_t v0, v1;

            if (k == NULL)
              break;
            skip_ws (&sc);
            if (next (&sc) != ':')
              break;
            skip_ws (&sc);
            if (skip_value (&sc, &v0, &v1) < 0)
              break;
            if (kl == 10 && memcmp (k, "descriptor", 10) == 0)
              {
                size_t n = v1 - v0;

                if (n >= sizeof a3_desc)
                  n = sizeof a3_desc - 1;
                memcpy (a3_desc, sc.s + v0, n);
                a3_desc[n] = '\0';
              }
            skip_ws (&sc);
            {
              int c = next (&sc);

              if (c == ',')
                {
                  skip_ws (&sc);
                  continue;
                }
              break;
            }
          }
    }
    if (a3_desc[0] == '\0')
      {
        slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                         ORC_INVALID_FIELD, "descriptor"));
        goto r_unlock;
      }

    /* Parse the stored descriptor. */
    scan_init (&sc, a3_desc, strlen (a3_desc), r_scratch,
               sizeof r_scratch);
    memset (&req2, 0, sizeof req2);
    if (parse_descriptor (&sc, &req2) < 0)
      {
        slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                         ORC_INVALID_JSON, NULL));
        goto r_unlock;
      }
    /* A stored "topologies": "auto" descriptor must be resolved again
     * against the learned weights before the replay runs. */
    if (req2.desc.auto_topologies)
      resolve_auto_topologies (&req2.desc);
    if (req2.desc.n_topologies == 0)
      {
        slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                         ORC_INVALID_VALUE, "topologies"));
        goto r_unlock;
      }

  /* One run at a time: replay while a run is live would fight over
   * the instances.  The lock is still held from the top of the
   * function; the busy path leaves through r_unlock like the other
   * early exits. */
  if (eng.has_run && eng.run_state == RUN_RUNNING)
    {
      eng.runs_rejected_busy++;
      w = snprintf (eng.slot, sizeof eng.slot,
                    "{\"busy\": true, \"run_id\": %lld, "
                    "\"state\": \"running\"}",
                    __atomic_load_n (&eng.run_id, __ATOMIC_RELAXED));
      eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                       ? (size_t) w : 0;
      goto r_unlock;
    }

  /* Release eng.lock for the long replay execution (lock order stays
   * eng.lock -> io_lock / eng.lock -> storage; no one takes them in
   * the reverse order). */
  pthread_mutex_unlock (&eng.lock);

  /* Persist the replay as its own run, then execute it. */
  run_row.descriptor = a3_desc;
  run_row.aggregate_strategy = req2.desc.aggregate;
  if (orc_storage_write_run (eng.storage, &run_row, &new_id) ==
      ORC_ST_TRANSPORT)
    {
      pthread_mutex_lock (&eng.lock);
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       ORC_INVALID_VALUE, "transport"));
      pthread_mutex_unlock (&eng.lock);
      pthread_mutex_unlock (&replay_lock);
      return;
    }

  memset (&sched, 0, sizeof sched);
  pthread_mutex_lock (&eng.io_lock);
  int replay_rc = orc_scheduler_run (&eng.io, eng.storage, &req2.desc, new_id,
                                     &sched, NULL, NULL, 0);
  pthread_mutex_unlock (&eng.io_lock);
  if (replay_rc < 0
      || orc_aggregate (req2.desc.aggregate, &sched, &agg) < 0)
    {
      pthread_mutex_lock (&eng.lock);
      w = snprintf (eng.slot, sizeof eng.slot,
                    "{\"command\": \"replay\", \"run_id\": %lld, "
                    "\"replay_run_id\": %lld, \"error\": \"replay_failed\"}",
                    run_id, new_id);
      eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                       ? (size_t) w : 0;
      pthread_mutex_unlock (&eng.lock);
      pthread_mutex_unlock (&replay_lock);
      return;
    }

  /* Phase A4: the replayed instances are persisted with their
   * scores, like any run (the weights are NOT updated: a replay
   * must not learn from itself). */
  persist_scored_instances (new_id, &req2.desc, &sched, &agg);

  /* Compare with the HISTORY: re-aggregate the stored run_instances
   * outputs of that run and compare the two aggregates. */
  {
    static struct orc_sched_result hist;  /* 135 KiB */
    struct orc_aggregate hist_agg;

    memset (&hist, 0, sizeof hist);
    st = orc_storage_select (eng.storage, "run_instances", "run_id",
                             idbuf, 4096, r_rows, sizeof r_rows,
                             &count);
    if (st == ORC_ST_OK)
      {
        scan_init (&sc, r_rows, strlen (r_rows), eng_scratch,
                   sizeof eng_scratch);
        while (sc.pos < sc.len && hist.n < ORC_MAX_INSTANCES)
          {
            char status[16] = "";
            char outraw[1024] = "";

            skip_ws (&sc);
            if (peek (&sc) != '{')
              break;
            next (&sc);
            skip_ws (&sc);
            if (peek (&sc) != '}')
              for (;;)
                {
                  size_t kl = 0;
                  const char *k = parse_string (&sc, &kl);
                  size_t v0, v1;

                  if (k == NULL)
                    break;
                  skip_ws (&sc);
                  if (next (&sc) != ':')
                    break;
                  skip_ws (&sc);
                  if (skip_value (&sc, &v0, &v1) < 0)
                    break;
                  if (kl == 6 && memcmp (k, "status", 6) == 0)
                    {
                      size_t n = v1 - v0;

                      if (n >= 2 && n - 2 < sizeof status)
                        {
                          memcpy (status, sc.s + v0 + 1, n - 2);
                          status[n - 2] = '\0';
                        }
                    }
                  else if (kl == 6 && memcmp (k, "output", 6) == 0)
                    {
                      size_t n = v1 - v0;

                      if (n < sizeof outraw)
                        {
                          memcpy (outraw, sc.s + v0, n);
                          outraw[n] = '\0';
                        }
                    }
                  skip_ws (&sc);
                  {
                    int c = next (&sc);

                    if (c == ',')
                      {
                        skip_ws (&sc);
                        continue;
                      }
                    break;
                  }
                }
            if (strcmp (status, "ok") == 0 && outraw[0] == '[')
              {
                struct scanner sc2;
                int nn = 0;

                scan_init (&sc2, outraw, strlen (outraw), r_scratch,
                           sizeof r_scratch);
                next (&sc2);            /* '[' */
                while (nn < ORC_MAX_OUTPUT)
                  {
                    size_t v0, v1;

                    skip_ws (&sc2);
                    if (peek (&sc2) == ']')
                      break;
                    if (skip_value (&sc2, &v0, &v1) < 0)
                      break;
                    hist.inst[hist.n].out[nn] = atof (sc2.s + v0);
                    nn++;
                    skip_ws (&sc2);
                    if (peek (&sc2) == ',')
                      next (&sc2);
                  }
                if (nn > 0)
                  {
                    hist.inst[hist.n].n_out = nn;
                    hist.inst[hist.n].ok = true;
                    hist.n++;
                    hist.n_ok++;
                  }
              }
            skip_ws (&sc);
            if (peek (&sc) == ',')
              next (&sc);
          }
      }

    if (hist.n_ok > 0
        && orc_aggregate (req2.desc.aggregate, &hist, &hist_agg) == 0)
      {
        match = hist_agg.n == agg.n;
        for (int i = 0; match && i < agg.n; i++)
          {
            double d = hist_agg.out[i] - agg.out[i];

            if (d < -1e-6 || d > 1e-6)
              match = false;
          }
        sn = hist_agg.n;
        memcpy (sv, hist_agg.out, sizeof sv);
      }
  }

  {
    char vecbuf[ORC_MAX_OUTPUT * 16 + 4];
    char histbuf[ORC_MAX_OUTPUT * 16 + 4];

    if (orc_storage_json_vector (agg.out, agg.n, vecbuf,
                                 sizeof vecbuf) == 0)
      strcpy (vecbuf, "[]");
    if (orc_storage_json_vector (sv, sn, histbuf, sizeof histbuf) == 0)
      strcpy (histbuf, "[]");
    pthread_mutex_lock (&eng.lock);
    w = snprintf (eng.slot, sizeof eng.slot,
                  "{\"command\": \"replay\", \"run_id\": %lld, "
                  "\"replay_run_id\": %lld, \"match\": %s, "
                  "\"replayed\": %s, \"historical\": %s, "
                  "\"confidence\": %.3f}",
                  run_id, new_id, match ? "true" : "false",
                  vecbuf, histbuf, agg.confidence);
    eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                     ? (size_t) w : 0;
    pthread_mutex_unlock (&eng.lock);
  }
  pthread_mutex_unlock (&replay_lock);
  return;

 r_unlock:
  pthread_mutex_unlock (&eng.lock);
  pthread_mutex_unlock (&replay_lock);

}

/* Truncate a JSON array body (without the brackets) to at most max
 * bytes, cutting at the last complete element so the result stays
 * valid JSON once the caller closes the array. */
static void
truncate_json_elems (char *s, size_t max)
{
  size_t len = strlen (s);

  if (len <= max)
    return;
  /* walk back to the last '}' within the budget, then drop the
   * trailing comma/space after it */
  size_t i = max;

  while (i > 0 && s[i] != '}')
    i--;
  if (i == 0)
    {
      s[0] = '\0';
      return;
    }
  s[i + 1] = '\0';
}

/* do_watch (phase A4) — pure-POSIX state view: current run, recent
 * incidents and recent runs from the storage read half.  The response
 * slot is bounded (ORC_MAX_RESPONSE): the two arrays share whatever
 * budget is left after the fixed parts, so watch never overflows to
 * an empty response on a busy /db. */
static void
do_watch (void)
{
  char cur[ORC_MAX_RESPONSE];
  char inc[8192];
  char runs[8192];
  long ninc = 0, nruns = 0;
  int w;

  /* caller holds eng.lock */
  (void) build_status_into (cur, sizeof cur);

  inc[0] = '\0';
  if (orc_storage_select (eng.storage, "incidents", NULL, NULL, 5,
                          inc, sizeof inc, &ninc) != ORC_ST_OK)
    inc[0] = '\0';
  runs[0] = '\0';
  if (orc_storage_select (eng.storage, "runs", NULL, NULL, 5,
                          runs, sizeof runs, &nruns) != ORC_ST_OK)
    runs[0] = '\0';

  {
    size_t fixed = (size_t) snprintf (NULL, 0,
                                      "{\"command\": \"watch\", \"run\": %s, "
                                      "\"autolearn\": {\"enabled\": %s, "
                                      "\"threshold\": %.3f, \"archived\": %lld}, "
                                      "\"incidents\": [], \"runs\": []}",
                                      cur, eng.autolearn ? "true" : "false",
                                      eng.autolearn_threshold,
                                      eng.autolearn_count);
    size_t budget = sizeof eng.slot > fixed + 2
                  ? sizeof eng.slot - fixed - 2 : 0;

    truncate_json_elems (inc, budget / 2);
    truncate_json_elems (runs, budget / 2);
  }

  /* SECURITY: the incident/run row bodies come from /db and are
   * embedded as raw JSON — repair invalid UTF-8 bytes (U+FFFD) so the
   * response line stays valid UTF-8 even when /db answers with
   * hostile bytes.  Static: do_watch runs under eng.lock. */
  {
    static char inc_s[8192 * 6], runs_s[8192 * 6];

    utf8_sanitize_into (inc, inc_s, sizeof inc_s);
    utf8_sanitize_into (runs, runs_s, sizeof runs_s);
    w = snprintf (eng.slot, sizeof eng.slot,
                  "{\"command\": \"watch\", \"run\": %s, "
                  "\"autolearn\": {\"enabled\": %s, \"threshold\": %.3f, "
                  "\"archived\": %lld}, "
                  "\"incidents\": [%s], \"runs\": [%s]}",
                  cur, eng.autolearn ? "true" : "false",
                  eng.autolearn_threshold, eng.autolearn_count, inc_s, runs_s);
    eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
  }
}

/* do_metrics — phase E5: Prometheus-style counters built from the
 * storage layer (works for both the mem and the /db backends). */
static long
metrics_count (const char *table)
{
  static char scratch[64 * 1024];
  long count = 0;

  {
    enum orc_storage_status st =
      orc_storage_select (eng.storage, table, NULL, NULL, 4096,
                          scratch, sizeof scratch, &count);

    if (st == ORC_ST_OK || st == ORC_ST_EMPTY)
      return count;
    /* "models" exists only in the /db backend (phase B4/E2): the mem
     * twin reports 0 rather than an error. */
    if (strcmp (table, "models") == 0)
      return 0;
    return -1;
  }
}

static void
do_metrics (void)
{
  long runs = metrics_count ("runs");
  long inst = metrics_count ("run_instances");
  long inc = metrics_count ("incidents");
  long agg = metrics_count ("aggregator_state");
  long train = metrics_count ("training_data");
  long models = metrics_count ("models");
  int w;
  size_t off = 0;

#define M(...) do { \
    w = snprintf (eng.slot + off, sizeof eng.slot - off, __VA_ARGS__); \
    if (w < 0 || (size_t) w >= sizeof eng.slot - off) \
      { eng.slot_len = off; return; } \
    off += (size_t) w; } while (0)
  /* World-agent metrics FIRST: the slot is capped, so anything appended
   * at the tail would be truncated (the agent block used to be last and
   * its counters were unreachable on the VM). */
  {
    long long aruns = 0, aturns = 0, abudget = 0;

    orc_agent_stats (&aruns, &aturns, &abudget);
    M ("# HELP gnuai_agent_runs_total World-agent sessions started\n"
       "# TYPE gnuai_agent_runs_total counter\n");
    M ("gnuai_agent_runs_total %lld\n", aruns);
    M ("# HELP gnuai_agent_turns_total World-agent LLM turns executed\n"
       "# TYPE gnuai_agent_turns_total counter\n");
    M ("gnuai_agent_turns_total %lld\n", aturns);
    M ("# HELP gnuai_agent_budget_exceeded_total Agent sessions stopped "
       "on the compute budget (phase 4.5)\n"
       "# TYPE gnuai_agent_budget_exceeded_total counter\n");
    M ("gnuai_agent_budget_exceeded_total %lld\n", abudget);
  }
  M ("# HELP gnuai_fleet_online Instances of the fleet currently online (phase 4.3)\n"
     "# TYPE gnuai_fleet_online gauge\n");
  M ("gnuai_fleet_online %d\n", io_online ());
  M ("# HELP gnuai_fleet_min Autoscaling floor\n"
     "# TYPE gnuai_fleet_min gauge\n");
  M ("gnuai_fleet_min %d\n", eng.min_online);
  M ("# HELP gnuai_fleet_max Autoscaling ceiling\n"
     "# TYPE gnuai_fleet_max gauge\n");
  M ("gnuai_fleet_max %d\n", eng.max_online);
  M ("# HELP gnuai_canary_promoted_total Model canaries promoted (phase 4.4)\n"
     "# TYPE gnuai_canary_promoted_total counter\n");
  M ("gnuai_canary_promoted_total %lld\n", eng.canary_promoted);
  M ("# HELP gnuai_canary_rolled_back_total Model canaries rolled back (phase 4.4)\n"
     "# TYPE gnuai_canary_rolled_back_total counter\n");
  M ("gnuai_canary_rolled_back_total %lld\n", eng.canary_rolled_back);
  M ("# HELP gnuai_queue_len Runs waiting in the FIFO queue (phase 4.2)\n"
     "# TYPE gnuai_queue_len gauge\n");
  M ("gnuai_queue_len %d\n", eng.queue_len);
  M ("# HELP gnuai_runs_total Total runs submitted to the scheduler\n"
     "# TYPE gnuai_runs_total counter\n");
  M ("gnuai_runs_total %ld\n", runs);
  M ("# HELP gnuai_runs_rejected_busy_total Runs rejected while another was live\n"
     "# TYPE gnuai_runs_rejected_busy_total counter\n");
  M ("gnuai_runs_rejected_busy_total %lld\n", eng.runs_rejected_busy);
  M ("# HELP gnuai_run_instances_total Instance results recorded\n"
     "# TYPE gnuai_run_instances_total counter\n");
  M ("gnuai_run_instances_total %ld\n", inst);
  M ("# HELP gnuai_incidents_total Incidents recorded\n"
     "# TYPE gnuai_incidents_total counter\n");
  M ("gnuai_incidents_total %ld\n", inc);
  M ("# HELP gnuai_learned_weights_total Learned weight versions (A4)\n"
     "# TYPE gnuai_learned_weights_total counter\n");
  M ("gnuai_learned_weights_total %ld\n", agg);
  M ("# HELP gnuai_training_records_total Training records in /db\n"
     "# TYPE gnuai_training_records_total counter\n");
  M ("gnuai_training_records_total %ld\n", train);
  M ("# HELP gnuai_models_total Versioned models in /db\n"
     "# TYPE gnuai_models_total counter\n");
  M ("gnuai_models_total %ld\n", models);
  M ("# HELP gnuai_current_run_id Current run id\n"
     "# TYPE gnuai_current_run_id gauge\n");
  M ("gnuai_current_run_id %lld\n",
     __atomic_load_n (&eng.run_id, __ATOMIC_RELAXED));
  M ("# HELP gnuai_instances_online Instances of the last run\n"
     "# TYPE gnuai_instances_online gauge\n");
  M ("gnuai_instances_online %d\n", eng.n_instances);
  /* Phase 6.2: heartbeat gauge — unix time of the last engine activity.
   * Prometheus alert: time() - gnuai_heartbeat_timestamp > 10 means the
   * node is considered dead (the guest watchdog polls every 2 s). */
  M ("# HELP gnuai_heartbeat_timestamp Unix time of the last engine activity (phase 6.2)\n"
     "# TYPE gnuai_heartbeat_timestamp gauge\n");
  M ("gnuai_heartbeat_timestamp %lld\n", (long long) time (NULL));
  /* Phase 9.4: per-node hardware metrics (Vsora: tokens/s, power W,
   * temperature °C).  Read from /dev/vsora when available, else 0.
   * These are gauges exported for each node in the cluster. */
  {
    static long long tokens_s = 0;
    static double watts = 0.0;
    static double temp_c = 0.0;
    /* Read from /dev/vsora/stats if present (phase 0.5) */
    FILE *f = fopen ("/dev/vsora/stats", "r");
    if (f != NULL)
      {
        char line[256];
        while (fgets (line, sizeof line, f) != NULL)
          {
            long long v;
            double d;
            if (sscanf (line, "tokens_per_second %lld", &v) == 1)
              tokens_s = v;
            else if (sscanf (line, "power_watts %lf", &d) == 1)
              watts = d;
            else if (sscanf (line, "temperature_celsius %lf", &d) == 1)
              temp_c = d;
          }
        fclose (f);
      }
    M ("# HELP gnuai_node_tokens_per_second Tokens generated per second (Vsora)\n"
       "# TYPE gnuai_node_tokens_per_second gauge\n");
    M ("gnuai_node_tokens_per_second %lld\n", tokens_s);
    M ("# HELP gnuai_node_power_watts Power consumption in watts (Vsora)\n"
       "# TYPE gnuai_node_power_watts gauge\n");
    M ("gnuai_node_power_watts %.1f\n", watts);
    M ("# HELP gnuai_node_temperature_celsius Temperature in Celsius (Vsora)\n"
       "# TYPE gnuai_node_temperature_celsius gauge\n");
    M ("gnuai_node_temperature_celsius %.1f\n", temp_c);
    /* Phase 9.4: per-tenant counters for multi-tenant observability */
    M ("# HELP gnuai_tenant_runs_total Runs per tenant (label: tenant_uid)\n"
       "# TYPE gnuai_tenant_runs_total counter\n");
    M ("gnuai_tenant_runs_total{tenant_uid=\"0\"} %ld\n", runs);
  }
#undef M
  eng.slot_len = off;
}

/* do_shard_llm — phase 1.5: pipeline-parallel decode of a .llm model
 * over the /llm fleet.  Each shard loads the same model but runs only
 * its block range ("llm slice A:B"); the D=32 hidden vector is passed
 * shard to shard through the text RPC at %.9g (float32-exact), each
 * shard keeps its own KV-cache, and the last shard applies the head
 * and samples the next token ("llm sample").  With argmax (temp 0)
 * the sharded decode is bit-identical to a local full decode. */
#define ORC_LLM_BLOCKS 2u
#define ORC_LLM_D      32u
#define ORC_LLM_VOCAB  8192u
#define ORC_LLM_BOS    256u
#define ORC_LLM_EOS    257u
#define ORC_LLM_MAX_NEW 64u

static void
do_shard_llm (const struct orc_request *req)
{
  /* phase 4.3: the shards need their /llm nodes online */
  ensure_online (req->shards > 0 ? (int) req->shards : 1);
  static char text[ORC_INST_TEXT_MAX];
  long long nshards;
  int ids[ORC_LLM_MAX_NEW + ORC_MAX_INPUT];
  int n_ids = 0;
  double hidden[ORC_LLM_D];
  int n_hidden = 0;
  char cmd[ORC_LLM_D * 14 + 128];
  char line[ORC_LLM_D * 14 + 8];
  long len;
  int w;
  size_t off;
  /* DoS cap: same as do_shard — the sharded decode runs under
   * eng.lock; expire to a clean timeout JSON on wedged nodes. */
  long long cmd_deadline = orch_now_ms () + ORC_CMD_WALL_CAP_MS;

  if (!req->has_model)
    {
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       ORC_INVALID_FIELD, "shard"));
      return;
    }

  nshards = req->shards;
  if (nshards < 1)
    nshards = 1;
  if (nshards > (long long) ORC_LLM_BLOCKS)
    nshards = ORC_LLM_BLOCKS;
  if (nshards > ORC_MAX_INSTANCES)
    nshards = ORC_MAX_INSTANCES;

  /* prompt: the run descriptor's input vector holds token ids */
  if (req->desc.n_input > 0)
    {
      for (int i = 0; i < req->desc.n_input && n_ids < ORC_MAX_INPUT; i++)
        {
          long t = (long) req->desc.input[i];

          if (t < 0)
            t = 0;
          if (t >= (long) ORC_LLM_VOCAB)
            t = ORC_LLM_VOCAB - 1;
          ids[n_ids++] = (int) t;
        }
    }
  if (n_ids == 0)
    ids[n_ids++] = ORC_LLM_BOS;

  /* mount the shards: same model, disjoint block ranges, fresh KV */
  for (long long i = 0; i < nshards; i++)
    {
      unsigned lo = (unsigned) ((i * ORC_LLM_BLOCKS) / nshards);
      unsigned hi = (unsigned) (((i + 1) * ORC_LLM_BLOCKS) / nshards) - 1;
      struct orc_inst inst;

      if (orch_now_ms () >= cmd_deadline)
        goto timed_out;
      if (io_inst_begin ((int) i + 1, &inst) < 0)
        goto bad_instances;
      snprintf (cmd, sizeof cmd, "llm load %s", req->model);
      if (orc_inst_write (&inst, cmd) < 0)
        {
          orc_inst_end (&inst);
          goto bad_instances;
        }
      if (orc_inst_write (&inst, "llm kvreset") < 0)
        {
          orc_inst_end (&inst);
          goto bad_instances;
        }
      snprintf (cmd, sizeof cmd, "llm slice %u:%u", lo, hi);
      if (orc_inst_write (&inst, cmd) < 0)
        {
          orc_inst_end (&inst);
          goto bad_instances;
        }
      len = orc_inst_read (&inst, text, sizeof text);
      orc_inst_end (&inst);
      if (len < 0)
        goto bad_instances;
    }

  /* pipeline decode: feed the prompt, then sample + feed until EOS */
  {
    int pos = 0;
    int generated = 0;

    while (pos < n_ids + (int) ORC_LLM_MAX_NEW)
      {
        if (orch_now_ms () >= cmd_deadline)
          goto timed_out;
        for (long long i = 0; i < nshards; i++)
          {
            struct orc_inst inst;

            if (io_inst_begin ((int) i + 1, &inst) < 0)
              goto bad_instances;
            if (i == 0)
              snprintf (cmd, sizeof cmd, "llm step %d token %d",
                        pos, ids[pos]);
            else
              {
                if (orc_neuron_input_line9 (hidden, n_hidden, line,
                                            sizeof line) == 0)
                  {
                    orc_inst_end (&inst);
                    slot_set (orc_response_invalid (eng.slot,
                              sizeof eng.slot, ORC_INVALID_VALUE, "input"));
                    return;
                  }
                snprintf (cmd, sizeof cmd, "llm step %d vec %s", pos, line);
              }
            if (orc_inst_write (&inst, cmd) < 0)
              {
                orc_inst_end (&inst);
                goto bad_instances;
              }
            len = orc_inst_read (&inst, text, sizeof text);
            orc_inst_end (&inst);
            if (len < 0)
              goto bad_instances;
            text[len < (long) sizeof text ? len : (long) sizeof text - 1] = '\0';
            n_hidden = orc_llm_parse_hidden (text, (size_t) len,
                                             hidden, ORC_LLM_D);
            if (n_hidden <= 0)
              {
                slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                              ORC_INVALID_VALUE, "output"));
                return;
              }
          }
        if (pos >= n_ids - 1)
          {
            /* last shard holds the head: sample the next token */
            struct orc_inst inst;
            long next;

            if (io_inst_begin ((int) nshards, &inst) < 0)
              goto bad_instances;
            if (orc_inst_write (&inst, "llm sample 0 0 1.0 1") < 0)
              {
                orc_inst_end (&inst);
                goto bad_instances;
              }
            len = orc_inst_read (&inst, text, sizeof text);
            orc_inst_end (&inst);
            if (len < 0)
              goto bad_instances;
            text[len < (long) sizeof text ? len : (long) sizeof text - 1] = '\0';
            next = orc_llm_parse_next (text, (size_t) len);
            if (next < 0)
              {
                slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                              ORC_INVALID_VALUE, "output"));
                return;
              }
            if (next == (long) ORC_LLM_EOS || generated >= (int) ORC_LLM_MAX_NEW)
              break;
            if (n_ids < (int) (ORC_LLM_MAX_NEW + ORC_MAX_INPUT))
              ids[n_ids++] = (int) next;
            generated++;
          }
        pos++;
      }
    /* decode the generated ids through the first shard */
    {
      /* SECURITY: the buffer must hold every id (prompt + generated),
      * and the loop must stop before tlen reaches sizeof tcmd — the
      * old code let snprintf()'s return value run past the buffer,
      * making "sizeof tcmd - tlen" wrap and smash the stack (ASAN:
      * stack-buffer-overflow with 64 four-digit prompt tokens). */
      char tcmd[(ORC_LLM_MAX_NEW + ORC_MAX_INPUT) * 6 + 32];
      int tlen = snprintf (tcmd, sizeof tcmd, "llm tok2text ");

      for (int i = 0; i < n_ids && tlen > 0; i++)
        {
          int w2 = snprintf (tcmd + tlen, sizeof tcmd - (size_t) tlen,
                             i ? ",%d" : "%d", ids[i]);

          if (w2 < 0 || tlen + w2 >= (int) sizeof tcmd)
            break;                    /* never write past tcmd */
          tlen += w2;
        }
      if (tlen > 0)
        {
          struct orc_inst inst;

          if (io_inst_begin (1, &inst) == 0)
            {
              if (orc_inst_write (&inst, tcmd) == 0)
                len = orc_inst_read (&inst, text, sizeof text);
              orc_inst_end (&inst);
            }
        }
    }
  }

  {
    /* SECURITY: the model path is free-form user input; escape it or
     * a quote/newline in it would break the one-line JSON response. */
    char mesc[sizeof req->model * 6 + 1];

    json_escape (req->model, mesc, sizeof mesc);
    w = snprintf (eng.slot, sizeof eng.slot,
                  "{\"command\": \"shard\", \"format\": \"llm\", "
                  "\"model\": \"%s\", \"shards\": %lld, \"tokens\": [",
                  mesc, nshards);
  }
  if (w < 0 || (size_t) w >= sizeof eng.slot)
    goto too_long;
  off = (size_t) w;
  for (int i = 0; i < n_ids; i++)
    {
      w = snprintf (eng.slot + off, sizeof eng.slot - off, "%s%d",
                    i ? "," : "", ids[i]);
      if (w < 0 || (size_t) w >= sizeof eng.slot - off)
        goto too_long;
      off += (size_t) w;
    }
  w = snprintf (eng.slot + off, sizeof eng.slot - off, "]}");
  if (w < 0 || (size_t) w >= sizeof eng.slot - off)
    goto too_long;
  eng.slot_len = off + (size_t) w;
  return;

bad_instances:
  slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                   ORC_INVALID_VALUE, "instances"));
  return;
timed_out:
  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"command\": \"shard\", \"format\": \"llm\", "
                "\"state\": \"timeout\", \"shards\": %lld}",
                nshards);
  eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
  return;
too_long:
  slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                   ORC_INVALID_TOOLONG, "shard"));
}

/* do_shard — phase E3: shard one .nn model over the /llm fleet.  The
 * model's computed layers 1..L-1 are split into N contiguous slices;
 * slice i runs on instance i+1 ("load <model>", "slice A:B", "input …"),
 * and each slice's output vector is the next slice's input.  The final
 * slice's output is the sharded forward pass — identical to a local
 * full forward on the same model (verified by neuron test_slice). */
static void
do_shard (const struct orc_request *req)
{
  /* phase 4.3: the shards need their /llm nodes online */
  ensure_online (req->shards > 0 ? (int) req->shards : 1);
  static char text[ORC_INST_TEXT_MAX];
  double cur[ORC_MAX_INPUT];
  double out[ORC_MAX_OUTPUT];
  uint8_t header[64];   /* v3 NetworkTopologyV3 is 52 bytes */
  uint8_t lc;
  uint32_t sizes[8];
  bool sparse = false;

  int n_cur, n_out = 0;
  long long nshards;
  int fd, w, layer_lo;
  size_t off;
  /* DoS cap: sharded forward runs under eng.lock; each shard's node
   * read is bounded (30 s timeout) but nshards of them under the lock
   * is unbounded in aggregate.  Expire to a clean timeout JSON. */
  long long cmd_deadline = orch_now_ms () + ORC_CMD_WALL_CAP_MS;

  if (!req->has_model || !req->has_shards || req->desc.n_input <= 0)
    {
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       ORC_INVALID_FIELD, "shard"));
      return;
    }

  /* .nn header: magic u32, version u16, layer_count u8 at offset 6.
   * v2/v4/v5: layer_sizes u16[8] at offset 7; v3: u32[8] at offset 10.
   * 64 bytes cover the whole v3 NetworkTopologyV3 (52 bytes). */
  fd = open (req->model, O_RDONLY);
  if (fd < 0 || read (fd, header, sizeof header) < 6)
    {
      if (fd >= 0)
        close (fd);
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       ORC_INVALID_VALUE, "model"));
      return;
    }
  close (fd);
  {
    uint32_t magic;
    uint16_t version;

    memcpy (&magic, header, 4);
    memcpy (&version, header + 4, 2);
    if (magic == 0x4C4C4D31u)          /* 'LLM1': generative model */
      {
        do_shard_llm (req);
        return;
      }
    if (magic != 0x4E455552u || (version != 2u && version != 3u
                                 && version != 4u && version != 5u))
      {
        slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                         ORC_INVALID_VALUE, "model"));
        return;
      }
    sparse = version == 3u;
  }
  lc = header[6];
  if (lc < 2 || lc > 8)
    {
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       ORC_INVALID_VALUE, "model"));
      return;
    }
  if (sparse)
    /* v3: NetworkTopologyV3 — layer_count u8, pad[3], layer_sizes u32[8] */
    for (int i = 0; i < 8; i++)
      memcpy (&sizes[i], header + 10 + 4 * i, 4);
  else
    for (int i = 0; i < 8; i++)
      memcpy (&sizes[i], header + 7 + 2 * i, 2);

  nshards = req->shards;
  if (nshards < 1)
    nshards = 1;
  if (nshards > lc - 1)
    nshards = lc - 1;
  if (nshards > ORC_MAX_INSTANCES)
    nshards = ORC_MAX_INSTANCES;

  /* Slice boundaries may only fall after a layer whose width fits the
   * next slice's input vector (ORC_MAX_INPUT values per "input" line):
   * a slice ending on a wide layer cannot be chained.  Pick up to
   * nshards-1 evenly spread boundaries among the admissible ones. */
  int bounds[8];
  int nb = 0;

  for (int j = 1; j <= lc - 2 && nb < 8; j++)
    if (sizes[j] <= ORC_MAX_INPUT)
      bounds[nb++] = j;
  if (nshards - 1 > nb)
    nshards = nb + 1;
  {
    int picked[8];
    int np = 0;

    for (long long k = 0; k < nshards - 1; k++)
      {
        int idx = (int) ((k * nb) / (nshards - 1));

        while (idx < nb && np > 0 && bounds[idx] <= picked[np - 1])
          idx++;
        if (idx >= nb)
          break;
        picked[np++] = bounds[idx];
      }
    nshards = np + 1;
    for (int k = 0; k < np; k++)
      bounds[k] = picked[k];
    nb = np;
  }

  n_cur = req->desc.n_input > ORC_MAX_INPUT ? ORC_MAX_INPUT
                                             : req->desc.n_input;
  memcpy (cur, req->desc.input, (size_t) n_cur * sizeof cur[0]);

  layer_lo = 1;
  for (long long i = 0; i < nshards; i++)
    {
      int layer_hi = (i < nb) ? bounds[i] : lc - 1;
      struct orc_inst inst;
      char cmd[600];
      char input_line[ORC_MAX_INPUT * 16 + 2];
      long len;

      if (orch_now_ms () >= cmd_deadline)
        {
          w = snprintf (eng.slot, sizeof eng.slot,
                        "{\"command\": \"shard\", \"state\": \"timeout\", "
                        "\"shards_done\": %lld, \"shards\": %lld}",
                        i, nshards);
          eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                         ? (size_t) w : 0;
          return;
        }
      if (io_inst_begin ((int) i + 1, &inst) < 0)
        {
          slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                           ORC_INVALID_VALUE,
                                           "instances"));
          return;
        }
      snprintf (cmd, sizeof cmd, "load %s", req->model);
      if (orc_inst_write (&inst, cmd) < 0)
        {
          orc_inst_end (&inst);
          slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                           ORC_INVALID_VALUE,
                                           "instances"));
          return;
        }
      snprintf (cmd, sizeof cmd, "slice %d:%d", layer_lo, layer_hi);
      if (orc_inst_write (&inst, cmd) < 0)
        {
          orc_inst_end (&inst);
          slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                           ORC_INVALID_VALUE,
                                           "instances"));
          return;
        }
      if (orc_neuron_input_line (cur, n_cur, input_line,
                                 sizeof input_line) == 0)
        {
          orc_inst_end (&inst);
          slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                           ORC_INVALID_VALUE, "input"));
          return;
        }
      {
        char full[ORC_MAX_INPUT * 16 + 8];

        snprintf (full, sizeof full, "input %s", input_line);
        if (orc_inst_write (&inst, full) < 0)
          {
            orc_inst_end (&inst);
            slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                             ORC_INVALID_VALUE,
                                             "instances"));
            return;
          }
      }
      len = orc_inst_read (&inst, text, sizeof text);
      orc_inst_end (&inst);
      if (len < 0)
        {
          slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                           ORC_INVALID_VALUE,
                                           "instances"));
          return;
        }
      text[len < (long) sizeof text ? len : (long) sizeof text - 1] = '\0';
      n_out = orc_neuron_parse_outputs (text, (size_t) len, out,
                                        ORC_MAX_OUTPUT);
      if (n_out <= 0)
        {
          slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                           ORC_INVALID_VALUE,
                                           "output"));
          return;
        }
      if (i + 1 < nshards)
        {
          n_cur = n_out > ORC_MAX_INPUT ? ORC_MAX_INPUT : n_out;
          memcpy (cur, out, (size_t) n_cur * sizeof cur[0]);
        }
      layer_lo = layer_hi + 1;
    }

  {
    /* SECURITY: escape the model path (free-form user input) before
     * embedding it in the response JSON. */
    char mesc[sizeof req->model * 6 + 1];

    json_escape (req->model, mesc, sizeof mesc);
    w = snprintf (eng.slot, sizeof eng.slot,
                  "{\"command\": \"shard\", \"model\": \"%s\", "
                  "\"shards\": %lld, \"layers\": %d, \"output\": [",
                  mesc, nshards, lc);
  }
  if (w < 0 || (size_t) w >= sizeof eng.slot)
    {
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       ORC_INVALID_TOOLONG, "shard"));
      return;
    }
  off = (size_t) w;
  for (int i = 0; i < n_out; i++)
    {
      w = snprintf (eng.slot + off, sizeof eng.slot - off, "%s%.6f",
                    i ? ", " : "", out[i]);
      if (w < 0 || (size_t) w >= sizeof eng.slot - off)
        {
          slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                           ORC_INVALID_TOOLONG, "output"));
          return;
        }
      off += (size_t) w;
    }
  w = snprintf (eng.slot + off, sizeof eng.slot - off, "]}");
  if (w < 0 || (size_t) w >= sizeof eng.slot - off)
    {
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       ORC_INVALID_TOOLONG, "output"));
      return;
    }
  eng.slot_len = off + (size_t) w;
}

/* do_conversation — the 32 instances talk to each other: each round
 * feeds the previous round's aggregate output back as the input of
 * every instance, so the fleet converses.  Every round is a full run
 * (persisted run + scored instances + learned weights + autolearn),
 * and the whole transcript is archived in /db training_data as a
 * "conversation://run-N" example (SHA-256 idempotent), ready for
 * /entrainement --from-feedback. */
static void
do_conversation (const struct orc_request *req)
{
  static struct orc_sched_result sched;   /* 135 KiB: off the stack */
  static char transcript[64 * 1024];
  /* 64 KiB raw descriptor: NEVER on the stack — the netfs demuxer
   * thread runs on a small stack and this copy segfaulted there on
   * Hurd (conversation killed the translator).  Static is safe: the
   * whole handler runs under eng.lock. */
  static struct orc_descriptor desc;
  desc = req->desc;
  struct orc_aggregate agg;
  struct orc_run_row run_row;
  long long rounds = req->rounds > 0 ? req->rounds : 1;
  long long first_run = 0;
  double cur[ORC_MAX_INPUT];
  int n_cur;
  size_t off = 0;
  int w;
  /* DoS cap: the whole command runs under eng.lock across node I/O;
   * a wedged fleet must not pin it for the unbounded per-instance
   * read timeouts (30 s x instances x rounds).  On expiry the
   * command answers a clean "timeout" JSON line. */
  long long cmd_deadline = orch_now_ms () + ORC_CMD_WALL_CAP_MS;

  if (desc.auto_topologies)
    resolve_auto_topologies (&desc);
  if (desc.n_topologies == 0 || desc.n_input == 0)
    {
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       ORC_INVALID_VALUE, "run"));
      return;
    }

  memcpy (cur, desc.input, sizeof cur);
  n_cur = desc.n_input;
  const int n_in0 = desc.n_input > ORC_MAX_INPUT ? ORC_MAX_INPUT
                                                : desc.n_input;
  transcript[0] = '\0';

  for (long long r = 0; r < rounds; r++)
    {
      long long run_id = 0;

      if (orch_now_ms () >= cmd_deadline)
        {
          w = snprintf (eng.slot, sizeof eng.slot,
                        "{\"command\": \"conversation\", \"state\": \"timeout\","
                        " \"rounds_done\": %lld, \"rounds\": %lld, "
                        "\"run_id\": %lld}",
                        r, rounds, first_run);
          eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                         ? (size_t) w : 0;
          return;
        }
      desc.n_input = n_cur;
      memcpy (desc.input, cur, sizeof cur);
      run_row.descriptor = desc.raw;
      run_row.aggregate_strategy = desc.aggregate;
      if (orc_storage_write_run (eng.storage, &run_row, &run_id) !=
          ORC_ST_OK)
        {
          slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                           ORC_INVALID_LINE, "run"));
          return;
        }
      if (r == 0)
        first_run = run_id;

      pthread_mutex_lock (&eng.io_lock);
      int conv_rc = orc_scheduler_run (&eng.io, eng.storage, &desc, run_id,
                                       &sched, NULL, NULL, cmd_deadline);
      pthread_mutex_unlock (&eng.io_lock);
      if (sched.timed_out || orch_now_ms () >= cmd_deadline)
        {
          w = snprintf (eng.slot, sizeof eng.slot,
                        "{\"command\": \"conversation\", \"state\": \"timeout\","
                        " \"rounds_done\": %lld, \"rounds\": %lld, "
                        "\"run_id\": %lld}",
                        r, rounds, run_id);
          eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                         ? (size_t) w : 0;
          return;
        }
      if (conv_rc < 0
          || orc_aggregate (desc.aggregate, &sched, &agg) < 0)
        {
          w = snprintf (eng.slot, sizeof eng.slot,
                        "{\"command\": \"conversation\", \"rounds\": %lld, "
                        "\"failed_round\": %lld, \"run_id\": %lld}",
                        rounds, r + 1, run_id);
          eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                         ? (size_t) w : 0;
          return;
        }

      persist_scored_instances (run_id, &desc, &sched, &agg);
      update_aggregator_state (&sched, &agg);
      autolearn_feedback (run_id, &desc, &agg);

      /* append this round to the transcript */
      {
        size_t r0 = off;

        off += (size_t) snprintf (transcript + off,
                                  sizeof transcript - off,
                                  "%s{\"round\": %lld, \"input\": [",
                                  r > 0 ? ", " : "", r + 1);
        for (int i = 0; i < n_cur && off < sizeof transcript - 48; i++)
          off += (size_t) snprintf (transcript + off,
                                    sizeof transcript - off, "%s%.6g",
                                    i > 0 ? ", " : "", cur[i]);
        off += (size_t) snprintf (transcript + off,
                                  sizeof transcript - off, "], \"output\": [");
        for (int i = 0; i < agg.n && off < sizeof transcript - 48; i++)
          off += (size_t) snprintf (transcript + off,
                                    sizeof transcript - off, "%s%.6g",
                                    i > 0 ? ", " : "", agg.out[i]);
        snprintf (transcript + off, sizeof transcript - off,
                  "], \"confidence\": %.3f}", agg.confidence);
        if (off >= sizeof transcript - 64)
          off = r0;   /* transcript full: keep what fits, stop growing */
      }

      /* next round: the aggregate output becomes the input, padded
       * or truncated to the declared input width so every instance
       * accepts it */
      for (int i = 0; i < n_in0; i++)
        cur[i] = i < agg.n ? agg.out[i] : 0.0;
      n_cur = n_in0;
    }

  /* Archive the whole conversation in /db (training_data), checksum
   * over the transcript only: re-running the same conversation dedups.
   * 64 KiB: static, never on the stack — this handler runs on the netfs
   * demuxer thread (small stack on Hurd) and holds eng.lock throughout,
   * so a static is serialized. */
  {
    static char content[64 * 1024 + 128];
    char url[64];
    char sum[65];
    struct orc_training_row row;
    long long id = 0;

    snprintf (content, sizeof content,
              "{\"conversation\": [%s], \"rounds\": %lld, "
              "\"run_id\": %lld}", transcript, rounds, first_run);
    orc_sha256_hex (content, strlen (content), sum);
    snprintf (url, sizeof url, "conversation://run-%lld", first_run);
    row.source_url = url;
    row.http_status = 0;
    row.content = content;
    row.checksum = sum;
    (void) orc_storage_write_training (eng.storage, &row, &id);
  }

  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"command\": \"conversation\", \"rounds\": %lld, "
                "\"run_id\": %lld, \"instances\": %d, "
                "\"final_output\": [", rounds, first_run, desc.instances);
  eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
  {
    size_t l = eng.slot_len;

    for (int i = 0; i < n_cur && l < sizeof eng.slot - 32; i++)
      l += (size_t) snprintf (eng.slot + l, sizeof eng.slot - l, "%s%.6g",
                              i > 0 ? ", " : "", cur[i]);
    l += (size_t) snprintf (eng.slot + l, sizeof eng.slot - l,
                            "], \"archived\": true}");
    eng.slot_len = l < sizeof eng.slot ? l : 0;
  }
}

/* do_autolearn — configure the self-learning loop:
 * {"command": "autolearn"}            → report current settings
 * {"command": "autolearn", "enabled": true, "threshold": 0.9} */
static void
do_autolearn (const struct orc_request *req)
{
  int w;

  /* caller holds eng.lock */
  if (req->autolearn_set)
    eng.autolearn = req->autolearn_enabled;
  if (req->has_threshold)
    eng.autolearn_threshold = req->threshold;
  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"autolearn\": {\"enabled\": %s, \"threshold\": %.3f, "
                "\"archived\": %lld}}",
                eng.autolearn ? "true" : "false",
                eng.autolearn_threshold, eng.autolearn_count);
  eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
}

/* ---------------------------------------------------------------------
 *  Init and command processing
 * ------------------------------------------------------------------- */

/* ---------------------------------------------------------------------
 *  Phase 4.2 — FIFO queue with priorities, cancellation, crash
 *  recovery.  The queue itself is bounded and in-memory; its
 *  DURABLE form is the run row persisted at submit time (the
 *  descriptor keeps the priority verbatim) plus the incidents
 *  journal for cancellations (/db has insert/select only, never
 *  update or delete).
 * ------------------------------------------------------------------- */

/* ---------------------------------------------------------------------
 *  Phase 4.4 — model canary: deploy a candidate model on 1/N of the
 *  fleet, score it against the current fleet (cosine similarity of
 *  the outputs, the A4-style agreement score), promote it everywhere
 *  when the regression is within the threshold, roll back otherwise.
 *  The decision is journaled as an incident ("canary-promote" /
 *  "canary-rollback") and both probe runs are persisted as run rows.
 * ------------------------------------------------------------------- */

/* Load MODEL on instance ID and probe it with the input vector of
 * DESC in ONE session (begin / write load / write input / read /
 * end) — the same shape as the scheduler's try_instance. */
static int
canary_probe_model (int id, const char *model,
                    const struct orc_descriptor *desc,
                    double *out, int *n_out)
{
  struct orc_inst inst;
  char input_line[ORC_MAX_INPUT * 16 + 2];
  char load_line[600];
  char text[ORC_INST_TEXT_MAX];
  long len;

  if (orc_neuron_input_line (desc->input, desc->n_input, input_line,
                             sizeof input_line) == 0)
    return -1;
  snprintf (load_line, sizeof load_line, "load %s", model);
  if (io_inst_begin (id, &inst) < 0)
    return -1;
  /* initialize with the probe topology first: on a fresh instance the
   * network is uninitialized and the bare load/input would be rejected
   * (previous-failed); load then replaces the weights transactionally */
  if (orc_inst_write (&inst, desc->topologies[0]) < 0
      || orc_inst_write (&inst, load_line) < 0
      || orc_inst_write (&inst, input_line) < 0)
    {
      orc_inst_end (&inst);
      return -1;
    }
  len = orc_inst_read (&inst, text, sizeof text);
  orc_inst_end (&inst);
  if (len < 0)
    return -1;
  text[len < (long) sizeof text ? len : (long) sizeof text - 1] = '\0';
  *n_out = orc_neuron_parse_outputs (text, (size_t) len, out,
                                     ORC_MAX_OUTPUT);
  return *n_out > 0 ? 0 : -1;
}

/* Load MODEL on instance ID only (promote/rollback deployment). */
static int
canary_load (int id, const char *model)
{
  struct orc_inst inst;
  char text[ORC_INST_TEXT_MAX];
  char line[600];
  long len;

  if (io_inst_begin (id, &inst) < 0)
    return -1;
  snprintf (line, sizeof line, "load %s", model);
  if (orc_inst_write (&inst, line) < 0)
    {
      orc_inst_end (&inst);
      return -1;
    }
  len = orc_inst_read (&inst, text, sizeof text);
  orc_inst_end (&inst);
  return len >= 0 ? 0 : -1;
}

/* {"command": "canary", "model": "/path/candidate.nn", "previous":
 *  "/path/current.nn", "threshold": 0.05, "run": {...probe...}} —
 *  synchronous, runs under eng.lock. */
static void
do_canary (const struct orc_request *req)
{
  static struct orc_sched_result sched;   /* 135 KiB: off the stack */
  struct orc_aggregate agg;
  struct orc_run_row row;
  struct orc_inst_row irow;
  struct orc_incident_row inc;
  long long base_id = 0, can_id = 0, iid = 0;
  double cout[ORC_MAX_OUTPUT];
  int cn = 0;
  double score;
  double threshold = req->has_threshold ? req->threshold : 0.05;
  bool promote;
  int canary_id;
  int w;

  /* 1. baseline: the probe descriptor as a normal run on the fleet
   *    (current production configuration). */
  row.descriptor = req->desc.raw;
  row.aggregate_strategy = req->desc.aggregate;
  pthread_mutex_lock (&eng.io_lock);
  int canary_rc = orc_scheduler_run (&eng.io, eng.storage, &req->desc, base_id,
                                     &sched, NULL, NULL, 0);
  pthread_mutex_unlock (&eng.io_lock);
  if (orc_storage_write_run (eng.storage, &row, &base_id) != ORC_ST_OK
      || canary_rc < 0
      || orc_aggregate (req->desc.aggregate, &sched, &agg) < 0)
    {
      pthread_mutex_lock (&eng.lock);
      w = snprintf (eng.slot, sizeof eng.slot,
                    "{\"command\": \"canary\", \"error\": \"baseline-failed\"}");
      eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
      pthread_mutex_unlock (&eng.lock);
      return;
    }
  persist_scored_instances (base_id, &req->desc, &sched, &agg);

  /* 2. reference output: when "previous" is given, probe the PREVIOUS
   *    model on the canary instance itself (deterministic comparison
   *    of the two models on the same input); otherwise the baseline
   *    fleet aggregate is the reference. */
  canary_id = io_online () > 0 ? io_online () : 1;
  {
    double ref[ORC_MAX_OUTPUT];
    int rn = 0;

    if (req->has_previous)
      {
        if (canary_probe_model (canary_id, req->previous, &req->desc,
                                ref, &rn) < 0)
          {
            pthread_mutex_lock (&eng.lock);
            w = snprintf (eng.slot, sizeof eng.slot,
                          "{\"command\": \"canary\", \"error\": \"previous-failed\", \"canary_instance\": %d}",
                          canary_id);
            eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                             ? (size_t) w : 0;
            pthread_mutex_unlock (&eng.lock);
            return;
          }
        memcpy (agg.out, ref, (size_t) rn * sizeof *ref);
        agg.n = rn;
      }
  }

  /* 3. canary: the candidate model on ONE instance (1/N of the
   *    online fleet), probed with the same input. */
  if (canary_probe_model (canary_id, req->model, &req->desc,
                          cout, &cn) < 0)
    {
      pthread_mutex_lock (&eng.lock);
      w = snprintf (eng.slot, sizeof eng.slot,
                    "{\"command\": \"canary\", \"error\": \"canary-failed\"}");
      eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
      pthread_mutex_unlock (&eng.lock);
      return;
    }
  /* persist the canary probe as its own 1-instance run row */
  {
    /* 64 KiB: static, never on the stack (small Hurd demuxer stack);
     * do_canary runs under eng.lock (see the dispatch), so the static
     * is serialized. */
    static char craw[ORC_MAX_LINE];
    char mesc[sizeof req->model * 6 + 1];
    int cw;

    /* SECURITY: escape the model path — it is free-form user input
     * and lands verbatim in the persisted descriptor JSON. */
    json_escape (req->model, mesc, sizeof mesc);
    cw = snprintf (craw, sizeof craw,
                   "{\"instances\": 1, \"topologies\": [\"canary:%s\"],"
                   " \"input\": [", mesc);
    /* keep it simple: the raw probe descriptor is not reused, the
     * canary row carries the model name as topology */
    if (cw > 0 && (size_t) cw < sizeof craw)
      {
        char inbuf[ORC_MAX_INPUT * 16 + 2];
        size_t off = (size_t) cw;

        if (orc_storage_json_vector (req->desc.input, req->desc.n_input,
                                     inbuf, sizeof inbuf) > 0)
          off += (size_t) snprintf (craw + off, sizeof craw - off,
                                    "%s], \"aggregate\": \"%s\"}",
                                    inbuf, req->desc.aggregate);
        row.descriptor = craw;
        row.aggregate_strategy = req->desc.aggregate;
        if (orc_storage_write_run (eng.storage, &row, &can_id) == ORC_ST_OK)
          {
            char outbuf[ORC_MAX_OUTPUT * 16 + 4];
            char topo[600];

            irow.run_id = can_id;
            snprintf (topo, sizeof topo, "canary:%s", req->model);
            irow.topology = topo;
            orc_storage_json_vector (req->desc.input, req->desc.n_input,
                                     inbuf, sizeof inbuf);
            irow.input = inbuf;
            orc_storage_json_vector (cout, cn, outbuf, sizeof outbuf);
            irow.output = outbuf;
            irow.status = "ok";
            irow.has_score = true;
            irow.score = 1.0;
            orc_storage_write_instance (eng.storage, &irow, &iid);
          }
      }
  }

  /* 4. score and decision.  The A4-style agreement score here is
   *    1 - max|candidate - reference|  over the common output dims
   *    (0 when the output sizes differ): 1.0 = identical behaviour,
   *    a regression of more than THRESHOLD rolls back. */
  {
    int n = cn < agg.n ? cn : agg.n;
    double maxd = 0;

    score = 0;
    if (cn == agg.n && n > 0)
      {
        for (int i = 0; i < n; i++)
          {
            double d = cout[i] - agg.out[i];

            if (d < 0)
              d = -d;
            if (d > maxd)
              maxd = d;
          }
        score = 1.0 - maxd;
        if (score < 0)
          score = 0;
      }
  }
  promote = score >= 1.0 - threshold;

  /* 5. promote: candidate on every online instance; rollback:
   *    previous model back on the canary instance */
  if (promote)
    {
      int n = io_online () > 0 ? io_online () : 1;

      for (int id = 1; id <= n; id++)
        canary_load (id, req->model);
      pthread_mutex_lock (&eng.lock);
      eng.canary_promoted++;
      pthread_mutex_unlock (&eng.lock);
    }
  else
    {
      if (req->has_previous)
        canary_load (canary_id, req->previous);
      pthread_mutex_lock (&eng.lock);
      eng.canary_rolled_back++;
      pthread_mutex_unlock (&eng.lock);
    }

  /* 6. journal the decision */
  inc.run_id = can_id;
  inc.instance_id = 0;
  inc.kind = promote ? "canary-promote" : "canary-rollback";
  orc_storage_write_incident (eng.storage, &inc, NULL);

  pthread_mutex_lock (&eng.lock);
  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"command\": \"canary\", \"decision\": \"%s\", "
                "\"score\": %.6f, \"threshold\": %.3f, "
                "\"baseline_run\": %lld, \"canary_run\": %lld, "
                "\"baseline_confidence\": %.3f, \"canary_instance\": %d}",
                promote ? "promote" : "rollback", score, threshold,
                base_id, can_id, agg.confidence, canary_id);
  eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
  pthread_mutex_unlock (&eng.lock);
}

/* ---------------------------------------------------------------------
 *  Phase 4.3 — autoscaling: the online fleet follows the load.
 *  Scale up happens at submit time (a run never starts with fewer
 *  instances online than it asks for, ceiling = max_online); scale
 *  down happens lazily on read commands when the engine has been
 *  idle for idle_timeout seconds (floor = min_online).
 * ------------------------------------------------------------------- */

/* Make sure at least N instances are online (bounded by max_online).
 * The caller holds eng.lock.  Returns the online count. */
static int
ensure_online (int n)
{
  int target = n;

  if (target > eng.max_online)
    target = eng.max_online;
  if (target < 1)
    target = 1;
  pthread_mutex_lock (&eng.io_lock);
  if (atomic_load (&eng.io.online) < target)
    orc_instio_scale_to (&eng.io, target);
  int online_now = atomic_load (&eng.io.online);
  pthread_mutex_unlock (&eng.io_lock);
  return online_now;
}

/* Lazy scale-down, called on read commands (status/queue/metrics).
 * The caller holds eng.lock. */
static void
maybe_scale_down (void)
{
  if (!eng.autoscale)
    return;
  if (eng.has_run && eng.run_state == RUN_RUNNING)
    return;
  if (eng.queue_len > 0)
    return;
  if (io_online () <= eng.min_online)
    return;
  if (difftime (time (NULL), eng.idle_since) < (double) eng.idle_timeout)
    return;
  pthread_mutex_lock (&eng.io_lock);
  orc_instio_scale_to (&eng.io, eng.min_online);
  pthread_mutex_unlock (&eng.io_lock);
}

/* {"command": "scale", "target": N} — manual scale of the fleet. */
static void
do_scale (const struct orc_request *req)
{
  /* The caller holds eng.lock. */
  int target = (int) req->scale_target;
  int online;
  int w;

  if (target > eng.max_online)
    target = eng.max_online;
  if (target < eng.min_online)
    target = eng.min_online;
  pthread_mutex_lock (&eng.io_lock);
  online = orc_instio_scale_to (&eng.io, target);
  pthread_mutex_unlock (&eng.io_lock);
  eng.idle_since = time (NULL);
  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"command\": \"scale\", \"online\": %d, "
                "\"min\": %d, \"max\": %d}",
                online, eng.min_online, eng.max_online);
  eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
}

/* {"command": "autoscale", "enabled": b, "min": m, "max": M,
 *  "idle_timeout": s} — tune the autoscaler. */
static void
do_autoscale (const struct orc_request *req)
{
  /* The caller holds eng.lock. */
  int w;

  if (req->has_min)
    eng.min_online = (int) req->min_online;
  if (req->has_max)
    eng.max_online = (int) req->max_online;
  if (req->has_idle)
    eng.idle_timeout = req->idle_timeout;
  if (req->autoscale_set)
    {
      /* enabled flag: the parser shares it with autolearn; a bare
       * "enabled" key toggles autoscale too */
      eng.autoscale = req->autoscale_enabled;
    }
  if (eng.min_online < 1)
    eng.min_online = 1;
  if (eng.max_online > eng.io.fleet)
    eng.max_online = eng.io.fleet;
  if (eng.max_online < eng.min_online)
    eng.max_online = eng.min_online;
  pthread_mutex_lock (&eng.io_lock);
  if (atomic_load (&eng.io.online) > eng.max_online)
    orc_instio_scale_to (&eng.io, eng.max_online);
  int autoscale_online = atomic_load (&eng.io.online);
  pthread_mutex_unlock (&eng.io_lock);
  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"command\": \"autoscale\", \"enabled\": %s, "
                "\"min\": %d, \"max\": %d, \"idle_timeout\": %lld, "
                "\"online\": %d}",
                eng.autoscale ? "true" : "false",
                eng.min_online, eng.max_online, eng.idle_timeout,
                autoscale_online);
  eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
}

/* {"command": "queue"} — list the queued runs, head first. */
static void
do_queue (void)
{
  /* The caller holds eng.lock. */
  size_t n = 0;
  int w;

  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"command\": \"queue\", \"len\": %d, \"entries\": [",
                eng.queue_len);
  if (w < 0 || (size_t) w >= sizeof eng.slot)
    {
      eng.slot_len = 0;
      return;
    }
  n = (size_t) w;
  for (int i = 0; i < eng.queue_len; i++)
    {
      w = snprintf (eng.slot + n, sizeof eng.slot - n,
                    "%s{\"run_id\": %lld, \"position\": %d, "
                    "\"priority\": %d, \"state\": \"queued\"}",
                    i ? "," : "", eng.queue_ids[i], i + 1,
                    eng.queue_prio[i]);
      if (w < 0 || (size_t) w >= sizeof eng.slot - n)
        {
          eng.slot_len = 0;
          return;
        }
      n += (size_t) w;
    }
  w = snprintf (eng.slot + n, sizeof eng.slot - n, "]}");
  eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot - n
                   ? n + (size_t) w : 0;
}

/* {"command": "cancel", "run_id": N} — cancel a queued run (removed
 * from the queue, journaled as a "cancelled" incident) or request
 * the cooperative cancellation of the live run (the scheduler polls
 * cancel_check between instances). */
static void
do_cancel (long long run_id)
{
  int w;

  pthread_mutex_lock (&eng.lock);
  for (int i = 0; i < eng.queue_len; i++)
    if (eng.queue_ids[i] == run_id)
      {
        struct orc_incident_row inc;

        memmove (eng.queue + i, eng.queue + i + 1,
                 (size_t) (eng.queue_len - i - 1) * sizeof eng.queue[0]);
        memmove (eng.queue_ids + i, eng.queue_ids + i + 1,
                 (size_t) (eng.queue_len - i - 1)
                   * sizeof eng.queue_ids[0]);
        memmove (eng.queue_prio + i, eng.queue_prio + i + 1,
                 (size_t) (eng.queue_len - i - 1)
                   * sizeof eng.queue_prio[0]);
        eng.queue_len--;
        /* Durable mark: the incidents journal (/db has no delete). */
        inc.run_id = run_id;
        inc.instance_id = 0;
        inc.kind = "cancelled";
        orc_storage_write_incident (eng.storage, &inc, NULL);
        w = snprintf (eng.slot, sizeof eng.slot,
                      "{\"command\": \"cancel\", \"run_id\": %lld, "
                      "\"state\": \"cancelled\"}", run_id);
        eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                         ? (size_t) w : 0;
        pthread_mutex_unlock (&eng.lock);
        return;
      }
  if (eng.has_run && eng.run_state == RUN_RUNNING
      && __atomic_load_n (&eng.run_id, __ATOMIC_RELAXED) == run_id)
    {
      __atomic_store_n (&eng.cancel_run_id, run_id, __ATOMIC_RELAXED);
      w = snprintf (eng.slot, sizeof eng.slot,
                    "{\"command\": \"cancel\", \"run_id\": %lld, "
                    "\"state\": \"cancel-requested\"}", run_id);
      eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot
                       ? (size_t) w : 0;
      pthread_mutex_unlock (&eng.lock);
      return;
    }
  w = snprintf (eng.slot, sizeof eng.slot,
                "{\"command\": \"cancel\", \"run_id\": %lld, "
                "\"error\": \"%s\"}",
                run_id, eng.has_run ? "not-cancellable" : "not_found");
  eng.slot_len = w > 0 && (size_t) w < sizeof eng.slot ? (size_t) w : 0;
  pthread_mutex_unlock (&eng.lock);
}

/* Extract a numeric field KEY from the row object the scanner stands
 * on ('{'); advances the scanner past the object. */
static bool
row_num_field (struct scanner *sc, const char *key, long long *out)
{
  char keybuf[32];

  if (next (sc) != '{')
    return false;
  skip_ws (sc);
  if (peek (sc) == '}')
    {
      sc->pos++;
      return false;
    }
  for (;;)
    {
      const char *k;
      size_t klen = 0;
      size_t v0, v1;

      skip_ws (sc);
      k = parse_string (sc, &klen);
      if (k == NULL || klen >= sizeof keybuf)
        return false;
      memcpy (keybuf, k, klen);
      keybuf[klen] = '\0';
      skip_ws (sc);
      if (next (sc) != ':')
        return false;
      skip_ws (sc);
      if (skip_value (sc, &v0, &v1) < 0)
        return false;
      if (strcmp (keybuf, key) == 0)
        {
          char numbuf[24];

          if (v1 - v0 >= sizeof numbuf)
            return false;
          memcpy (numbuf, sc->s + v0, v1 - v0);
          numbuf[v1 - v0] = '\0';
          *out = atoll (numbuf);
        }
      skip_ws (sc);
      {
        int c = next (sc);

        if (c == ',')
          continue;
        if (c == '}')
          return true;
        return false;
      }
    }
}

/* Extract the raw JSON value of KEY from the row object the scanner
 * stands on; advances past the object. */
static bool
row_raw_field (struct scanner *sc, const char *key, char *out, size_t cap)
{
  char keybuf[32];

  if (next (sc) != '{')
    return false;
  skip_ws (sc);
  if (peek (sc) == '}')
    {
      sc->pos++;
      return false;
    }
  for (;;)
    {
      const char *k;
      size_t klen = 0;
      size_t v0, v1;

      skip_ws (sc);
      k = parse_string (sc, &klen);
      if (k == NULL || klen >= sizeof keybuf)
        return false;
      memcpy (keybuf, k, klen);
      keybuf[klen] = '\0';
      skip_ws (sc);
      if (next (sc) != ':')
        return false;
      skip_ws (sc);
      if (skip_value (sc, &v0, &v1) < 0)
        return false;
      if (strcmp (keybuf, key) == 0)
        {
          const char *raw = copy_raw (sc, v0, v1);

          if (raw == NULL)
            return false;
          if (strlen (raw) >= cap)
            return false;
          strcpy (out, raw);
        }
      skip_ws (sc);
      {
        int c = next (sc);

        if (c == ',')
          continue;
        if (c == '}')
          return true;
        return false;
      }
    }
}

/* Extract the string value of KEY from the row object the scanner
 * stands on; advances past the object. */
static bool
row_str_field (struct scanner *sc, const char *key, char *out, size_t cap)
{
  char keybuf[32];

  if (next (sc) != '{')
    return false;
  skip_ws (sc);
  if (peek (sc) == '}')
    {
      sc->pos++;
      return false;
    }
  for (;;)
    {
      const char *k;
      size_t klen = 0;
      size_t v0, v1;

      skip_ws (sc);
      k = parse_string (sc, &klen);
      if (k == NULL || klen >= sizeof keybuf)
        return false;
      memcpy (keybuf, k, klen);
      keybuf[klen] = '\0';
      skip_ws (sc);
      if (next (sc) != ':')
        return false;
      skip_ws (sc);
      if (skip_value (sc, &v0, &v1) < 0)
        return false;
      if (strcmp (keybuf, key) == 0)
        {
          /* the value span [v0,v1) is the quoted string: strip the
           * quotes from the raw copy */
          const char *raw = copy_raw (sc, v0, v1);
          size_t rl;

          if (raw == NULL || raw[0] != '"')
            return false;
          rl = strlen (raw);
          if (rl < 2 || raw[rl - 1] != '"')
            return false;
          rl -= 2;
          if (rl >= cap)
            return false;
          memcpy (out, raw + 1, rl);
          out[rl] = '\0';
        }
      skip_ws (sc);
      {
        int c = next (sc);

        if (c == ',')
          continue;
        if (c == '}')
          return true;
        return false;
      }
    }
}

/* Phase 4.2 — crash recovery, run once at engine init: rebuild the
 * queue from /db.  A run row WITHOUT any run_instances row was
 * submitted but never completed (instance rows are persisted only
 * when the run finishes), so it is re-enqueued under its persisted
 * id — with the priority kept verbatim in the descriptor — and
 * started when nothing is live.  Runs cancelled before the crash
 * (incidents kind "cancelled") are skipped.  Returns the number of
 * runs re-enqueued. */
int
orc_engine_recover (void)
{
  static char rows[192 * 1024];
  static char inst_rows[8 * 1024];
  static char canc_rows[8 * 1024];
  static char scratch[ORC_SCRATCH];
  static struct orc_request req;      /* 72 KiB: off the stack */
  long count = 0;
  enum orc_storage_status st;
  int recovered = 0;

  if (!eng.valid || eng.storage == NULL)
    return 0;

  /* The queue is shared with a draining worker (its start_queued_head
   * takes eng.lock): recovery must hold eng.lock too, or the re-enqueue
   * below races the worker's pop.  Recursive, so the start_queued_head
   * call at the end is fine. */
  pthread_mutex_lock (&eng.lock);

  /* Most recent runs first: a run interrupted by the crash is always
   * among the newest rows, never hidden behind old history (the /db
   * select supports "order": "id DESC" since the 4.5 robustness pass). */
  st = orc_storage_select_desc (eng.storage, "runs", NULL, NULL, 128,
                                rows, sizeof rows, &count);
  if (st != ORC_ST_OK)
    {
      pthread_mutex_unlock (&eng.lock);
      return 0;                       /* empty or transport: nothing */
    }

  {
    struct scanner sc;

    scan_init (&sc, rows, strlen (rows), scratch, sizeof scratch);
    while (sc.pos < sc.len)
      {
        long long rid = 0;
        char raw[ORC_MAX_LINE];

        skip_ws (&sc);
        if (peek (&sc) == ',')
          {
            sc.pos++;
            continue;
          }
        char idbuf[24];
        long c2 = 0;
        bool is_cancelled = false;
        int pos;

        skip_ws (&sc);
        if (peek (&sc) != '{')
          break;
        /* one pass: id + descriptor of the same row */
        {
          struct scanner sc2 = sc;

          if (!row_num_field (&sc2, "id", &rid))
            break;
          sc2 = sc;
          if (!row_raw_field (&sc2, "descriptor", raw, sizeof raw))
            break;
          sc = sc2;
        }
        /* Durable cancellation mark: an incidents row of this run
         * with kind "cancelled" (the /db where-whitelist has no
         * "kind" column, so the kind is filtered client-side). */
        snprintf (idbuf, sizeof idbuf, "%lld", rid);
        st = orc_storage_select (eng.storage, "incidents", "run_id",
                                 idbuf, 16, canc_rows, sizeof canc_rows,
                                 &c2);
        if (st == ORC_ST_OK)
          {
            struct scanner sc2;

            scan_init (&sc2, canc_rows, strlen (canc_rows), scratch,
                       sizeof scratch);
            while (sc2.pos < sc2.len)
              {
                char kind[16] = "";

                skip_ws (&sc2);
                if (peek (&sc2) == ',')
                  {
                    sc2.pos++;
                    continue;
                  }
                if (peek (&sc2) != '{')
                  break;
                if (!row_str_field (&sc2, "kind", kind, sizeof kind))
                  break;
                if (strcmp (kind, "cancelled") == 0)
                  is_cancelled = true;
              }
          }
        if (is_cancelled)
          continue;
        /* Completed runs own run_instances rows; a run without any
         * was interrupted (crash mid-run or still queued). */
        st = orc_storage_select (eng.storage, "run_instances", "run_id",
                                 idbuf, 1, inst_rows, sizeof inst_rows,
                                 &c2);
        if (st == ORC_ST_OK && c2 > 0)
          continue;                   /* done before the crash */
        orc_parse (raw, strlen (raw), scratch, sizeof scratch, &req);
        if (req.command == ORC_CMD_RUN
            && eng.queue_len < ORC_MAX_QUEUE)
          {
            pos = eng.queue_len;
            while (pos > 0 && eng.queue_prio[pos - 1] < req.desc.priority)
              pos--;
            memmove (eng.queue + pos + 1, eng.queue + pos,
                     (size_t) (eng.queue_len - pos)
                       * sizeof eng.queue[0]);
            memmove (eng.queue_ids + pos + 1, eng.queue_ids + pos,
                     (size_t) (eng.queue_len - pos)
                       * sizeof eng.queue_ids[0]);
            memmove (eng.queue_prio + pos + 1, eng.queue_prio + pos,
                     (size_t) (eng.queue_len - pos)
                       * sizeof eng.queue_prio[0]);
            eng.queue[pos] = req.desc;
            eng.queue_ids[pos] = rid;
            eng.queue_prio[pos] = req.desc.priority;
            eng.queue_len++;
            recovered++;
          }
      }
  }

  if (recovered > 0
      && !(eng.has_run && eng.run_state == RUN_RUNNING))
    start_queued_head ();
  pthread_mutex_unlock (&eng.lock);
  return recovered;
}

int
orc_engine_init (const struct orc_config *cfg)
{
  struct orc_config defaults = { 0 };

  if (cfg == NULL)
    cfg = &defaults;
  eng_cfg = *cfg;

  if (orc_instio_open (&eng.io, cfg->instio, cfg->neuron_bin,
                       cfg->mount) < 0)
    return -1;
  orc_instio_set_nodes (&eng.io, cfg->nodes > 0 ? cfg->nodes : 1);
  orc_instio_set_fleet (&eng.io, cfg->fleet > 0 ? cfg->fleet : ORC_MAX_INSTANCES);
  if (orc_storage_open (&eng.storage, cfg->storage, cfg->conninfo) < 0)
    return -1;
  /* The locks MUST exist before the spool replay: replay_pending_spool
   * feeds command lines through orc_engine_process_line, which takes
   * eng.lock (a run can spawn a worker thread that locks it too).
   * Recursive: synchronous command handlers (conversation, shard) hold
   * eng.lock around their whole multi-round loop while their helpers
   * (persist_scored_instances, autolearn_feedback, update_aggregator_state)
   * take it again — a plain mutex deadlocked there.  Lock order stays
   * eng.lock -> storage, never the reverse. */
  {
    pthread_mutexattr_t attr;

    pthread_mutexattr_init (&attr);
    pthread_mutexattr_settype (&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init (&eng.lock, &attr);
    pthread_mutex_init (&eng.io_lock, &attr);
    pthread_mutexattr_destroy (&attr);
    pthread_mutex_init (&eng.agent_lock, NULL);
    pthread_mutex_init (&eng.worker_lock, NULL);
  }
  replay_pending_spool ();   /* chaos: runs spooled while /db was down */
  eng.valid = true;
  eng.has_run = false;
  eng.run_state = RUN_IDLE;
  eng.queue_len = 0;
  __atomic_store_n (&eng.cancel_run_id, 0, __ATOMIC_RELAXED);
  /* phase 4.3: autoscaling defaults */
  eng.autoscale = cfg->autoscale;
  eng.min_online = cfg->min_online > 0 ? cfg->min_online : 1;
  eng.max_online = cfg->max_online > 0 ? cfg->max_online : eng.io.fleet;
  if (eng.max_online > eng.io.fleet)
    eng.max_online = eng.io.fleet;
  if (eng.min_online > eng.max_online)
    eng.min_online = eng.max_online;
  eng.idle_timeout = cfg->idle_timeout > 0 ? cfg->idle_timeout : 30;
  eng.idle_since = time (NULL);
  /* Mount the minimum fleet at startup so /llm1..min are served
   * immediately (scalable: scale up on demand via ensure_online). */
  {
    pthread_mutex_lock (&eng.io_lock);
    orc_instio_scale_to (&eng.io, eng.min_online);
    pthread_mutex_unlock (&eng.io_lock);
  }
  eng.canary_promoted = 0;
  eng.canary_rolled_back = 0;
  eng.autolearn = false;
  eng.autolearn_threshold = 0.8;
  eng.autolearn_count = 0;
  /* Phase 4.2: resume after a crash — re-enqueue the runs /db says
   * were submitted but never completed, then start the head. */
  orc_engine_recover ();

  build_status ();                           /* the idle slot */
  return 0;
}

void
orc_engine_shutdown (void)
{
  if (!eng.valid)
    return;
  orc_storage_close (eng.storage);
  eng.storage = NULL;
  eng.valid = false;
}

/* ---------------------------------------------------------------------
 *  Pending spool (rapport chaos 2026-12-08): a run whose persistence
 *  fails because /db is down (ORC_ST_TRANSPORT -> EIO) used to be
 *  lost.  The raw command line is appended to a local spool and
 *  replayed at the next engine init, once /db answers again.  Only
 *  lines whose storage write FAILED are spooled, so a replay can
 *  never duplicate a persisted run.
 * ------------------------------------------------------------------- */
static bool replaying_spool = false;

static const char *
spool_path (void)
{
  const char *env = getenv ("ORC_PENDING_SPOOL");

  if (env != NULL && env[0] != '\0')
    return env;
  /* /root survives reboots on the Hurd VM; /tmp is a tmpfs there */
  return access ("/root", W_OK) == 0 ? "/root/orchestrate-pending.spool"
                                     : "/tmp/orchestrate-pending.spool";
}

/* Hard cap on the spool file: while /db stays down, one raw line (up
 * to ORC_MAX_LINE) is appended per failed run — without a bound a long
 * outage would grow the spool without limit (disk exhaustion), and a
 * huge spool would make the boot replay equally unbounded.  Past the
 * cap new lines are dropped: their persistence already failed, so
 * nothing that /db accepted is ever lost. */
#define ORC_SPOOL_MAX (1024u * 1024u)   /* 1 MiB */

static void
spool_pending_line (const char *line, size_t len)
{
  FILE *f;
  struct stat sb;

  if (replaying_spool || len == 0)
    return;
  if (stat (spool_path (), &sb) == 0
      && (unsigned long long) sb.st_size >= ORC_SPOOL_MAX)
    return;                     /* spool full: drop, never grow past the cap */
  /* 0600: the spool holds raw command lines (runs, training rows) and
     may sit in a shared location (/tmp fallback) — other users must
     not read it.  O_EXCL-safe creation is not needed: O_CREAT with
     mode 0600 still honors an existing file's mode, so also chmod. */
  {
    int fd = open (spool_path (), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0)
      return;
    fchmod (fd, 0600);
    f = fdopen (fd, "a");
    if (f == NULL)
      {
        close (fd);
        return;
      }
  }
  fwrite (line, 1, len, f);
  fputc ('\n', f);
  fclose (f);
}

static void
replay_pending_spool (void)
{
  char line[ORC_MAX_LINE + 1];
  bool all_ok = true;
  FILE *f = fopen (spool_path (), "r");

  if (f == NULL)
    return;
  replaying_spool = true;
  while (fgets (line, sizeof line, f) != NULL)
    {
      size_t n = strlen (line);

      while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
        line[--n] = '\0';
      if (n > 0 && orc_engine_process_line (line, n) != 0)
        all_ok = false;     /* still transport-failing: keep the line */
    }
  replaying_spool = false;
  fclose (f);
  /* Truncate the spool ONLY when every replayed line was persisted —
   * a line whose write still failed must survive for the next boot,
   * otherwise the run is lost. */
  if (all_ok)
    {
      f = fopen (spool_path (), "w");
      if (f != NULL)
        fclose (f);
    }
}

int
orc_engine_process_line (const char *line, size_t len)
{
  /* struct orc_request carries the 64 KiB raw descriptor: never on
   * the stack — the netfs demuxer thread runs on a small stack and a
   * 72 KiB memset there segfaults.  Thread-local for the same reason
   * as eng_scratch: libports may run concurrent callbacks. */
  static _Thread_local struct orc_request req;
  int rc;

  while (len > 0 && line[len - 1] == '\r')
    len--;
  if (len >= ORC_MAX_LINE)
    {
      pthread_mutex_lock (&eng.lock);
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       ORC_INVALID_TOOLONG, NULL));
      pthread_mutex_unlock (&eng.lock);
      return 0;
    }

  orc_parse (line, len, eng_scratch, sizeof eng_scratch, &req);

  switch (req.command)
    {
    case ORC_CMD_INVALID:
      pthread_mutex_lock (&eng.lock);
      slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                       req.invalid,
                                       req.invalid_detail));
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_STATUS:
      pthread_mutex_lock (&eng.lock);
      maybe_scale_down ();          /* phase 4.3: lazy scale-down */
      build_status ();
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_RESULT:
      pthread_mutex_lock (&eng.lock);
      if (!eng.has_run)
        slot_set (orc_response_empty (eng.slot, sizeof eng.slot));
      else
        build_result ();
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_RUN:
      /* submit_run takes the lock itself (it spawns the worker). */
      rc = submit_run (&req.desc);
      if (rc < 0)
        spool_pending_line (line, len);   /* /db down: replay at boot */
      return rc;

    case ORC_CMD_FETCH:
      pthread_mutex_lock (&eng.lock);
      do_fetch (req.url);
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_FETCH_RUN:
      /* fetch once, then submit with the tokenized vector. */
      rc = do_fetch_run (&req);
      if (rc < 0)
        spool_pending_line (line, len);
      return rc;

    case ORC_CMD_HISTORY:
      /* do_history builds the slot under the lock itself; the
       * command path must NOT arrive here with the lock held. */
      do_history ();
      return 0;

    case ORC_CMD_REPLAY:
      do_replay (req.run_id);
      return 0;

    case ORC_CMD_WATCH:
      pthread_mutex_lock (&eng.lock);
      do_watch ();
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_AUTOLEARN:
      pthread_mutex_lock (&eng.lock);
      do_autolearn (&req);
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_METRICS:
      pthread_mutex_lock (&eng.lock);
      maybe_scale_down ();
      do_metrics ();
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_SHARD:
      /* Sharded forward over the fleet; synchronous like replay.
       * Under eng.lock: the queue worker thread runs concurrently. */
      pthread_mutex_lock (&eng.lock);
      do_shard (&req);
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_CONVERSATION:
      /* Runs synchronously like replay; the per-round runs are
       * persisted as they happen.  Under eng.lock: without it the
       * multi-round loop raced the queue worker on eng.io and crashed
       * the translator intermittently on the VM (ESTALE afterwards). */
      pthread_mutex_lock (&eng.lock);
      do_conversation (&req);
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_QUEUE:
      pthread_mutex_lock (&eng.lock);
      maybe_scale_down ();
      do_queue ();
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_SCALE:
      pthread_mutex_lock (&eng.lock);
      do_scale (&req);
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_AUTOSCALE:
      pthread_mutex_lock (&eng.lock);
      do_autoscale (&req);
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_CANCEL:
      /* do_cancel takes the lock itself. */
      do_cancel (req.run_id);
      return 0;

    case ORC_CMD_CANARY:
      /* Synchronous meta-operation, like conversation: under eng.lock
       * (recursive — the helpers take it again) so the static craw[]
       * buffer is serialized against concurrent commands. */
      pthread_mutex_lock (&eng.lock);
      do_canary (&req);
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_SPEC:
      /* Reference standard (version dev), e.g. R7RS for Scheme:
       * read-only, synchronous, answered from the embedded table. */
      pthread_mutex_lock (&eng.lock);
      do_spec (req.spec_name);
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_AGENTS:
      /* Embedded agent registry (.opencode/agents): read-only. */
      pthread_mutex_lock (&eng.lock);
      do_agents ();
      pthread_mutex_unlock (&eng.lock);
      return 0;

    case ORC_CMD_AGENT:
      /* World-agent session (docs/PROMPT-world-agent.md): one
       * synchronous loop over /llm<instance>, run persisted and
       * archived.  NOT under eng.lock: in dir: mode each state read
       * busy-polls up to the agent session deadline (hard-capped at
       * 60 s), and holding the global lock for that long would DoS
       * every other command (status included) engine-wide.  The
       * dedicated agent_lock serializes agent sessions and guards the
       * static buffers inside orc_agent_run plus the private result
       * slot; eng.lock is taken only for the final copy into
       * eng.slot. */
      {
        static char agent_slot[ORC_MAX_RESPONSE];
        int w;

        pthread_mutex_lock (&eng.agent_lock);
        w = orc_agent_run (&eng.io, eng.storage, &req,
                           agent_slot, sizeof agent_slot);
        pthread_mutex_unlock (&eng.agent_lock);
        pthread_mutex_lock (&eng.lock);
        if (w < 0)
          slot_set (orc_response_invalid (eng.slot, sizeof eng.slot,
                                         ORC_INVALID_VALUE, "agent"));
        else
          {
            size_t n = (size_t) w < sizeof eng.slot - 1
                       ? (size_t) w : sizeof eng.slot - 1;

            memcpy (eng.slot, agent_slot, n);
            eng.slot[n] = '\0';
            slot_set (n);
          }
        pthread_mutex_unlock (&eng.lock);
      }
      return 0;

    default:
      errno = EINVAL;
      return -1;
    }
}

/* The run worker rewrites eng.slot under eng.lock while REPL and
 * trivfs/netfs readers used to dereference it lock-free (TSan data
 * race, and the intermittent translator crash on the VM).  Readers
 * now get a per-thread snapshot taken under the lock. */
static _Thread_local char resp_snap[ORC_MAX_RESPONSE];

const char *
orc_engine_response (void)
{
  size_t n;

  pthread_mutex_lock (&eng.lock);
  n = eng.slot_len < sizeof resp_snap - 1 ? eng.slot_len : sizeof resp_snap - 1;
  memcpy (resp_snap, eng.slot, n);
  resp_snap[n] = '\0';
  pthread_mutex_unlock (&eng.lock);
  return resp_snap;
}

size_t
orc_engine_response_len (void)
{
  size_t n;

  pthread_mutex_lock (&eng.lock);
  n = eng.slot_len;
  pthread_mutex_unlock (&eng.lock);
  /* Clamp to the snapshot bound so a fwrite(resp, 1, len) never reads
   * past resp_snap even if the slot changed between the two calls. */
  return n < sizeof resp_snap ? n : sizeof resp_snap - 1;
}

struct orc_storage *
orc_engine_storage (void)
{
  return eng.storage;
}

/* Public builders for the netfs file views (A1b): the netfs hooks
 * serve /orchestrate/status and /orchestrate/result straight from
 * the engine, one build per read, no shared cursor. */
size_t
orc_engine_build_status (char *buf, size_t cap)
{
  size_t n;

  pthread_mutex_lock (&eng.lock);
  n = build_status_into (buf, cap);
  pthread_mutex_unlock (&eng.lock);
  return n;
}

size_t
orc_engine_build_result (char *buf, size_t cap)
{
  size_t n;

  pthread_mutex_lock (&eng.lock);
  n = build_result_into (buf, cap);
  pthread_mutex_unlock (&eng.lock);
  return n;
}
