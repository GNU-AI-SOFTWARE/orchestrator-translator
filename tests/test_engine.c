/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * test_engine.c — End-to-end unit test of the engine: the real
 * scheduler and aggregator, the dir: instance transport (a file
 * that behaves like /llm<N> is enough, PLAN.md section 7) and
 * the mem storage backend (tests only).  The assertions read the
 * in-memory twin of /db: same rows, same ids, as the production
 * backend writes them.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "contract.h"
#include "orchestrate.h"
#include "storage.h"

static int checks_run = 0;
static int checks_failed = 0;

#define CHECK(cond)                                                     \
  do                                                                    \
    {                                                                   \
      checks_run++;                                                     \
      if (!(cond))                                                      \
        {                                                               \
          checks_failed++;                                              \
          printf ("test_engine: FAIL: %s (%s:%d)\n", #cond,            \
                  __FILE__, __LINE__);                                  \
        }                                                               \
    }                                                                   \
  while (0)

#define CHECK_STR(a, b)                                                 \
  do                                                                    \
    {                                                                   \
      checks_run++;                                                     \
      if ((a) == NULL || strstr ((a), (b)) == NULL)                     \
        {                                                               \
          checks_failed++;                                              \
          printf ("test_engine: FAIL: %s contains \"%s\""               \
                  " (got \"%s\", %s:%d)\n",                             \
                  #a, (b), (a) ? (a) : "(null)",                        \
                  __FILE__, __LINE__);                                  \
        }                                                               \
    }                                                                   \
  while (0)

/* The instance simulator: three instances that answer, one that
 * stays silent (a "failed" instance, exactly what the phase 2
 * supervisor will detect in production). */
static void
seed_instance (const char *dir, int id, const char *outputs)
{
  char path[512];
  FILE *f;

  snprintf (path, sizeof path, "%s/llm%d.out", dir, id);
  f = fopen (path, "w");
  if (f == NULL)
    exit (2);
  fprintf (f, "Output:\n%s\n", outputs);
  fclose (f);
}

static void
process (const char *line)
{
  if (orc_engine_process_line (line, strlen (line)) < 0)
    {
      printf ("test_engine: FAIL: transport failure on %s\n", line);
      checks_failed++;
    }
}

/* Submit a run descriptor and wait for the asynchronous run to
 * finish (phase 2: the write answers "submitted", the worker
 * thread publishes the final state).  Leaves the RESULT slot in
 * the engine, like a reader of /orchestrate would see. */
static void
process_run (const char *line)
{
  int tries;

  process (line);
  CHECK_STR (orc_engine_response (), "\"state\": \"submitted\"");
  for (tries = 0; tries < 500; tries++)
    {
      process ("{\"command\": \"result\"}");
      if (strstr (orc_engine_response (), "\"state\": \"done\"")
          || strstr (orc_engine_response (), "\"state\": \"failed\""))
        return;
      usleep (10000);
    }
  printf ("test_engine: FAIL: run did not finish in 5s\n");
  checks_failed++;
}

int
main (void)
{
  struct orc_config cfg = { 0 };
  char command[1024];
  char dirtemplate[] = "inst-sim-XXXXXX";
  char *dir;

  /* The test owns its scratch directory of simulated instances,
   * created and removed here — nothing leaks into the tree. */
  dir = mkdtemp (dirtemplate);
  if (dir == NULL)
    {
      printf ("test_engine: FAIL: mkdtemp\n");
      return 2;
    }

  /* The test instances: two agree, one disagrees, one silent. */
  seed_instance (dir, 1, "[0]: 0.9\n[1]: 0.8");
  seed_instance (dir, 2, "[0]: 0.8\n[1]: 0.9");
  seed_instance (dir, 3, "[0]: 0.2\n[1]: 0.1");
  {
    char path[512];
    FILE *f;

    snprintf (path, sizeof path, "%s/llm4.out", dir);
    f = fopen (path, "w");                /* no output line at all */
    if (f == NULL)
      exit (2);
    fprintf (f, "Output:\n(nothing)\n");
    fclose (f);
  }

  cfg.storage = "mem";
  cfg.mount = true;
  /* The dir: transport of the test instances, from the argument. */
  {
    static char spec[512];

    snprintf (spec, sizeof spec, "dir:%s", dir);
    cfg.instio = spec;
  }
  if (orc_engine_init (&cfg) < 0)
    {
      printf ("test_engine: FAIL: engine init\n");
      return 2;
    }

  /* 1. The idle status is the initial response. */
  CHECK_STR (orc_engine_response (), "\"state\": \"idle\"");
  CHECK_STR (orc_engine_response (), "\"instances\": []");

  /* 2. A full run: 4 instances, topologies cycled, majority. */
  snprintf (command, sizeof command,
            "{\"instances\": 4, \"topologies\": [\"2,4,1\", \"2,8,1\"],"
            " \"input\": [0.5, 0.3], \"aggregate\": \"majority\"}");
  process_run (command);
  CHECK_STR (orc_engine_response (), "\"run_id\": 1");
  CHECK_STR (orc_engine_response (), "\"aggregate_strategy\": \"majority\"");
  CHECK_STR (orc_engine_response (), "\"output\": \"[1,1]\"");
  /* Two of the three answering instances fully agree with the
   * aggregate, one does not: 2/3. */
  CHECK_STR (orc_engine_response (), "\"confidence\": 0.667");
  CHECK_STR (orc_engine_response (), "\"state\": \"done\"");

  /* 3. The status of the run (trio type 2). */
  process ("{\"command\": \"status\"}");
  CHECK_STR (orc_engine_response (), "\"run_id\": 1");
  CHECK_STR (orc_engine_response (), "\"state\": \"done\"");
  CHECK_STR (orc_engine_response (), "\"id\": 1");
  CHECK_STR (orc_engine_response (), "\"state\": \"failed\"");
  CHECK_STR (orc_engine_response (), "\"topology\": \"2,8,1\"");

  /* 4. The mem twin of /db holds the rows, as collected —
   * durability from the first execution. */
  {
    const struct orc_mem_state *mem =
      orc_storage_mem_state (orc_engine_storage ());

    CHECK (mem != NULL);
    CHECK (mem->n_runs == 1);
    CHECK (mem->n_instances == 4);
    CHECK_STR (mem->runs[0].aggregate_strategy, "majority");
    CHECK_STR (mem->runs[0].descriptor, "\"instances\": 4");
    CHECK_STR (mem->instances[0].input, "[0.5,0.3]");
    CHECK_STR (mem->instances[0].output, "[0.9,0.8]");
    CHECK_STR (mem->instances[0].status, "ok");
    CHECK_STR (mem->instances[3].status, "failed");
    /* The instance that stayed silent persisted no output. */
    CHECK (strcmp (mem->instances[3].output, "null") == 0);
  }

  /* 5. Invalid commands are answers, never crashes. */
  process ("{\"instances\": 0}");
  CHECK_STR (orc_engine_response (), "\"invalid\": \"instances\"");
  process ("{\"select\": 1}");
  /* Like /db: the offending key IS the detail of the answer. */
  CHECK_STR (orc_engine_response (), "\"invalid\": \"select\"");

  /* 6. The result is still servable. */
  process ("{\"command\": \"result\"}");
  CHECK_STR (orc_engine_response (), "\"output\": \"[1,1]\"");

  /* 7. Phase A3: history aggregates run_instances per topology. */
  process ("{\"command\": \"history\"}");
  CHECK_STR (orc_engine_response (), "\"command\": \"history\"");
  CHECK_STR (orc_engine_response (), "\"topology\": \"2,4,1\"");
  CHECK_STR (orc_engine_response (), "\"total\": 2");
  CHECK_STR (orc_engine_response (), "\"topology\": \"2,8,1\"");

  /* 8. Phase A3: replay of run 1 re-executes from the archive and
   * matches the historical aggregate (deterministic simulator). */
  process ("{\"command\": \"replay\", \"run_id\": 1}");
  CHECK_STR (orc_engine_response (), "\"command\": \"replay\"");
  CHECK_STR (orc_engine_response (), "\"run_id\": 1");
  CHECK_STR (orc_engine_response (), "\"match\": true");
  CHECK_STR (orc_engine_response (), "\"replayed\": [1,1]");
  CHECK_STR (orc_engine_response (), "\"historical\": [1,1]");

  /* 9. Replay of an unknown run is a readable answer. */
  process ("{\"command\": \"replay\", \"run_id\": 999}");
  CHECK_STR (orc_engine_response (), "\"error\": \"not_found\"");

  /* 10. Phase A4: instance rows carry scores, weights were learned. */
  {
    const struct orc_mem_state *mem =
      orc_storage_mem_state (orc_engine_storage ());

    CHECK (mem->instances[0].has_score == true);
    CHECK (mem->instances[0].score > 0.9);      /* agrees with [1,1] */
    CHECK (mem->instances[3].has_score == false); /* failed: no score */
    CHECK (mem->n_aggregator >= 2);              /* 2,4,1 and 2,8,1 */
  }

  /* 11. Phase A4: watch is a pure-read state view. */
  process ("{\"command\": \"watch\"}");
  CHECK_STR (orc_engine_response (), "\"command\": \"watch\"");
  CHECK_STR (orc_engine_response (), "\"run\": {");
  CHECK_STR (orc_engine_response (), "\"incidents\": [");

  /* 12. Phase A4: "topologies": "auto" picks the learned best. */
  snprintf (command, sizeof command,
            "{\"instances\": 2, \"topologies\": \"auto\","
            " \"input\": [0.5, 0.3], \"aggregate\": \"majority\"}");
  process_run (command);
  CHECK_STR (orc_engine_response (), "\"state\": \"done\"");
  process ("{\"command\": \"status\"}");
  /* the learned weights rank 2,4,1 first (both runs used it most) */
  CHECK_STR (orc_engine_response (), "\"topology\": \"2,4,1\"");

  /* 13. Self-learning loop (autolearn): off by default, nothing is
   * archived even for a confident run. */
  {
    const struct orc_mem_state *mem =
      orc_storage_mem_state (orc_engine_storage ());

    CHECK (mem->n_training == 0);
  }

  /* 14. Enable autolearn with a low threshold: the next confident
   * run is archived as an autolearn://run-N training example. */
  process ("{\"command\": \"autolearn\", \"enabled\": true,"
           " \"threshold\": 0.0}");
  CHECK_STR (orc_engine_response (), "\"enabled\": true");
  CHECK_STR (orc_engine_response (), "\"threshold\": 0.000");
  snprintf (command, sizeof command,
            "{\"instances\": 2, \"topologies\": [\"2,4,1\"],"
            " \"input\": [0.5, 0.3], \"aggregate\": \"mean\"}");
  process_run (command);
  CHECK_STR (orc_engine_response (), "\"state\": \"done\"");
  {
    const struct orc_mem_state *mem =
      orc_storage_mem_state (orc_engine_storage ());

    CHECK (mem->n_training == 1);
    CHECK_STR (mem->training[0].source_url, "autolearn://run-");
    CHECK (strlen (mem->training[0].checksum) == 64);
  }

  /* 15. Idempotent: re-running the SAME task (same input, same
   * output) archives nothing new — the checksum covers only the
   * (input, output) pair, not the run_id. */
  snprintf (command, sizeof command,
            "{\"instances\": 2, \"topologies\": [\"2,4,1\"],"
            " \"input\": [0.5, 0.3], \"aggregate\": \"mean\"}");
  process_run (command);
  {
    const struct orc_mem_state *mem =
      orc_storage_mem_state (orc_engine_storage ());

    CHECK (mem->n_training == 1);
  }
  process ("{\"command\": \"watch\"}");
  CHECK_STR (orc_engine_response (), "\"autolearn\": {");
  CHECK_STR (orc_engine_response (), "\"enabled\": true");
  CHECK_STR (orc_engine_response (), "\"archived\": 1");

  /* 16. Boundary: threshold 1.0 is met by a full-agreement run
   * (confidence 1.0, comparison is >=), so it archives too. */
  process ("{\"command\": \"autolearn\", \"threshold\": 1.0}");
  snprintf (command, sizeof command,
            "{\"instances\": 2, \"topologies\": [\"2,4,1\"],"
            " \"input\": [0.9, 0.1], \"aggregate\": \"mean\"}");
  process_run (command);
  {
    const struct orc_mem_state *mem =
      orc_storage_mem_state (orc_engine_storage ());

    CHECK (mem->n_training == 2);   /* confidence 1.0 >= 1.0 */
  }

  /* 17. Conversation: the instances talk to each other over rounds;
   * the transcript is archived in training_data (conversation://). */
  process ("{\"command\": \"conversation\", \"rounds\": 3,"
           " \"run\": {\"instances\": 2, \"topologies\": [\"2,4,1\"],"
           " \"input\": [0.5, 0.3], \"aggregate\": \"mean\"}}");
  CHECK_STR (orc_engine_response (), "\"command\": \"conversation\"");
  CHECK_STR (orc_engine_response (), "\"rounds\": 3");
  CHECK_STR (orc_engine_response (), "\"archived\": true");
  {
    const struct orc_mem_state *mem =
      orc_storage_mem_state (orc_engine_storage ());
    int conv = 0;

    for (int i = 0; i < mem->n_training; i++)
      if (strncmp (mem->training[i].source_url, "conversation://", 15) == 0)
        conv = 1;
    CHECK (conv);                       /* transcript archived */
    CHECK (mem->n_runs >= 3);           /* one run row per round */
  }

  /* 18. Phase 4.2: FIFO queue with priorities.  A long run holds the
   * engine busy; the next submissions are queued, ordered by
   * priority (higher first, FIFO within a priority). */
  {
    long long live_id = 0, id9 = 0, id1 = 0, id5 = 0, id0 = 0;
    const char *r;

    process ("{\"instances\": 64, \"topologies\": [\"2,4,1\"],"
             " \"input\": [0.5, 0.3], \"aggregate\": \"mean\"}");
    CHECK_STR (orc_engine_response (), "\"state\": \"submitted\"");
    r = strstr (orc_engine_response (), "\"run_id\": ");
    CHECK (r != NULL);
    if (r != NULL)
      live_id = atoll (r + 10);

    process ("{\"instances\": 2, \"topologies\": [\"2,4,1\"],"
             " \"input\": [0.1, 0.1], \"aggregate\": \"mean\", \"priority\": 9}");
    CHECK_STR (orc_engine_response (), "\"state\": \"queued\"");
    CHECK_STR (orc_engine_response (), "\"position\": 1");
    CHECK_STR (orc_engine_response (), "\"priority\": 9");
    r = strstr (orc_engine_response (), "\"run_id\": ");
    if (r != NULL)
      id9 = atoll (r + 10);
    process ("{\"instances\": 2, \"topologies\": [\"2,4,1\"],"
             " \"input\": [0.2, 0.2], \"aggregate\": \"mean\", \"priority\": 1}");
    CHECK_STR (orc_engine_response (), "\"position\": 2");
    r = strstr (orc_engine_response (), "\"run_id\": ");
    if (r != NULL)
      id1 = atoll (r + 10);
    process ("{\"instances\": 2, \"topologies\": [\"2,4,1\"],"
             " \"input\": [0.3, 0.3], \"aggregate\": \"mean\", \"priority\": 5}");
    CHECK_STR (orc_engine_response (), "\"position\": 2");
    r = strstr (orc_engine_response (), "\"run_id\": ");
    if (r != NULL)
      id5 = atoll (r + 10);
    process ("{\"instances\": 2, \"topologies\": [\"2,4,1\"],"
             " \"input\": [0.4, 0.4], \"aggregate\": \"mean\"}");
    CHECK_STR (orc_engine_response (), "\"position\": 4");
    r = strstr (orc_engine_response (), "\"run_id\": ");
    if (r != NULL)
      id0 = atoll (r + 10);

    /* queue: prio 9, then 5, then 1, then 0 (FIFO within a priority) */
    process ("{\"command\": \"queue\"}");
    r = orc_engine_response ();
    {
      char w9[32], w5[32], w1[32], w0[32];
      const char *p9, *p5, *p1, *p0;

      snprintf (w9, sizeof w9, "\"run_id\": %lld", id9);
      snprintf (w5, sizeof w5, "\"run_id\": %lld", id5);
      snprintf (w1, sizeof w1, "\"run_id\": %lld", id1);
      snprintf (w0, sizeof w0, "\"run_id\": %lld", id0);
      p9 = strstr (r, w9);
      p5 = strstr (r, w5);
      p1 = strstr (r, w1);
      p0 = strstr (r, w0);
      CHECK_STR (r, "\"len\": 4");
      CHECK (p9 != NULL && p5 != NULL && p1 != NULL && p0 != NULL);
      CHECK (p9 < p5 && p5 < p1 && p1 < p0);  /* priority order */
    }

    /* 19. Phase 4.2: cancel a QUEUED run — it leaves the queue and is
     * journaled as a "cancelled" incident (durable mark). */
    {
      const struct orc_mem_state *mem0 =
        orc_storage_mem_state (orc_engine_storage ());
      int inc0 = mem0->n_incidents;
      char cmd[96];

      snprintf (cmd, sizeof cmd,
                "{\"command\": \"cancel\", \"run_id\": %lld}", id1);
      process (cmd);
      CHECK_STR (orc_engine_response (), "\"state\": \"cancelled\"");
      process ("{\"command\": \"queue\"}");
      CHECK_STR (orc_engine_response (), "\"len\": 3");
      {
        char gone[32];

        snprintf (gone, sizeof gone, "\"run_id\": %lld", id1);
        CHECK (strstr (orc_engine_response (), gone) == NULL);
      }
      {
        const struct orc_mem_state *mem =
          orc_storage_mem_state (orc_engine_storage ());

        CHECK (mem->n_incidents == inc0 + 1);
        CHECK_STR (mem->incidents[mem->n_incidents - 1].kind, "cancelled");
        CHECK (mem->incidents[mem->n_incidents - 1].run_id == id1);
      }
      /* an unknown id is a readable error, not a crash */
      process ("{\"command\": \"cancel\", \"run_id\": 999999}");
      CHECK_STR (orc_engine_response (), "\"error\"");
    }

    /* 20. Phase 4.2: cancel the LIVE run — cooperative, the scheduler
     * polls between instances; the run ends "cancelled" and the queue
     * drains in priority order (9 before 5 before 0). */
    {
      char cmd[96], want[32];
      int tries;

      snprintf (cmd, sizeof cmd,
                "{\"command\": \"cancel\", \"run_id\": %lld}", live_id);
      process (cmd);
      CHECK_STR (orc_engine_response (), "\"state\": \"cancel-requested\"");

      /* the queue now drains: 9, then 5, then 0 — poll until the
       * last one (id0) is done */
      snprintf (want, sizeof want, "\"run_id\": %lld", id0);
      for (tries = 0; tries < 1000; tries++)
        {
          process ("{\"command\": \"status\"}");
          if (strstr (orc_engine_response (), want) != NULL
              && strstr (orc_engine_response (), "\"state\": \"done\""))
            break;
          usleep (10000);
        }
      CHECK_STR (orc_engine_response (), want);
      CHECK_STR (orc_engine_response (), "\"state\": \"done\"");
      process ("{\"command\": \"queue\"}");
      CHECK_STR (orc_engine_response (), "\"len\": 0");
      /* the live run was really cancelled: journaled incident */
      {
        const struct orc_mem_state *mem =
          orc_storage_mem_state (orc_engine_storage ());
        int saw = 0;

        for (int i = 0; i < mem->n_incidents; i++)
          if (mem->incidents[i].run_id == live_id
              && strcmp (mem->incidents[i].kind, "cancelled") == 0)
            saw = 1;
        CHECK (saw);
      }
    }
  }

  /* 21. Phase 4.2: crash recovery.  A run row WITHOUT instance rows
   * was submitted but never completed: orc_engine_recover re-enqueues
   * it (and only it — completed and cancelled runs are skipped). */
  {
    struct orc_run_row rrow;
    struct orc_inst_row irow;
    struct orc_incident_row inc;
    long long done_id = 0, pend_id = 0, canc_id = 0;
    long long iid = 0, cid = 0;
    int recovered;

    /* completed run: run row + one instance row */
    rrow.descriptor = "{\"instances\": 1, \"topologies\": [\"2,4,1\"],"
                      " \"input\": [0.1], \"aggregate\": \"mean\"}";
    rrow.aggregate_strategy = "mean";
    CHECK (orc_storage_write_run (orc_engine_storage (), &rrow,
                                  &done_id) == ORC_ST_OK);
    irow.run_id = done_id;
    irow.topology = "2,4,1";
    irow.input = "[0.1]";
    irow.output = "[0.9,0.8]";
    irow.status = "ok";
    irow.has_score = false;
    irow.score = 0;
    CHECK (orc_storage_write_instance (orc_engine_storage (), &irow,
                                       &iid) == ORC_ST_OK);
    /* interrupted run: run row, no instance rows */
    rrow.descriptor = "{\"instances\": 2, \"topologies\": [\"2,4,1\"],"
                      " \"input\": [0.2], \"aggregate\": \"mean\", \"priority\": 7}";
    CHECK (orc_storage_write_run (orc_engine_storage (), &rrow,
                                  &pend_id) == ORC_ST_OK);
    /* cancelled run: run row + a "cancelled" incident */
    rrow.descriptor = "{\"instances\": 1, \"topologies\": [\"2,4,1\"],"
                      " \"input\": [0.3], \"aggregate\": \"mean\"}";
    CHECK (orc_storage_write_run (orc_engine_storage (), &rrow,
                                  &canc_id) == ORC_ST_OK);
    inc.run_id = canc_id;
    inc.instance_id = 0;
    inc.kind = "cancelled";
    CHECK (orc_storage_write_incident (orc_engine_storage (), &inc,
                                       &cid) == ORC_ST_OK);

    recovered = orc_engine_recover ();
    CHECK (recovered == 1);            /* only the interrupted run */

    /* it was started immediately (nothing was live): poll until
     * the recovered run finishes — it is REPLAYED under its own id */
    {
      int tries;
      char want[32];

      snprintf (want, sizeof want, "\"run_id\": %lld", pend_id);
      for (tries = 0; tries < 500; tries++)
        {
          process ("{\"command\": \"status\"}");
          if (strstr (orc_engine_response (), want) != NULL
              && strstr (orc_engine_response (), "\"state\": \"done\""))
            break;
          usleep (10000);
        }
      CHECK_STR (orc_engine_response (), want);
      CHECK_STR (orc_engine_response (), "\"state\": \"done\"");
      /* aucun trou: the completed and cancelled rows were not
       * re-executed */
      process ("{\"command\": \"queue\"}");
      CHECK_STR (orc_engine_response (), "\"len\": 0");
    }
  }

  /* 22. Phase 4.3: autoscaling.  dir mode counts online instances
   * without real mounts.  Floor 2, ceiling 8, idle timeout 1s. */
  process ("{\"command\": \"autoscale\", \"enabled\": true,"
           " \"min\": 2, \"max\": 8, \"idle_timeout\": 1}");
  CHECK_STR (orc_engine_response (), "\"min\": 2");
  CHECK_STR (orc_engine_response (), "\"max\": 8");
  CHECK_STR (orc_engine_response (), "\"online\": 8");  /* clamped to max */

  /* manual scale down to the floor */
  process ("{\"command\": \"scale\", \"target\": 2}");
  CHECK_STR (orc_engine_response (), "\"online\": 2");
  process ("{\"command\": \"status\"}");
  CHECK_STR (orc_engine_response (), "\"online\": 2");

  /* a run of 6 instances forces a scale up to 6 (ceiling 8) */
  snprintf (command, sizeof command,
            "{\"instances\": 6, \"topologies\": [\"2,4,1\"],"
            " \"input\": [0.5, 0.3], \"aggregate\": \"mean\"}");
  process_run (command);
  CHECK_STR (orc_engine_response (), "\"state\": \"done\"");
  process ("{\"command\": \"status\"}");
  CHECK_STR (orc_engine_response (), "\"online\": 6");

  /* scale up beyond the ceiling is clamped */
  process ("{\"command\": \"scale\", \"target\": 64}");
  CHECK_STR (orc_engine_response (), "\"online\": 8");

  /* metrics expose the fleet gauges */
  process ("{\"command\": \"metrics\"}");
  CHECK_STR (orc_engine_response (), "gnuai_fleet_online 8");
  CHECK_STR (orc_engine_response (), "gnuai_fleet_min 2");
  CHECK_STR (orc_engine_response (), "gnuai_fleet_max 8");

  /* idle scale-down: after idle_timeout seconds without a run, a
   * read command brings the fleet back to the floor */
  sleep (2);
  process ("{\"command\": \"status\"}");
  CHECK_STR (orc_engine_response (), "\"online\": 2");

  /* autoscale disabled: no more scale-down */
  process ("{\"command\": \"autoscale\", \"enabled\": false}");
  CHECK_STR (orc_engine_response (), "\"enabled\": false");
  process ("{\"command\": \"scale\", \"target\": 6}");
  CHECK_STR (orc_engine_response (), "\"online\": 6");
  sleep (2);
  process ("{\"command\": \"status\"}");
  CHECK_STR (orc_engine_response (), "\"online\": 6");

  /* contract: scale needs a valid target */
  process ("{\"command\": \"scale\"}");
  CHECK_STR (orc_engine_response (), "\"invalid\"");
  process ("{\"command\": \"scale\", \"target\": 0}");
  CHECK_STR (orc_engine_response (), "\"invalid\": \"target\"");

  /* 23. Phase 4.4: model canary.  The canary instance is the highest
   * online id; the dir transport serves llm64.out for both the
   * previous-model probe and the candidate probe. */
  process ("{\"command\": \"autoscale\", \"min\": 1, \"max\": 64}");
  process ("{\"command\": \"scale\", \"target\": 64}");
  CHECK_STR (orc_engine_response (), "\"online\": 64");
  {
    char p64[512];
    FILE *f;

    snprintf (p64, sizeof p64, "%s/llm64.out", dir);
    f = fopen (p64, "w");
    if (f != NULL)
      {
        fprintf (f, "Output:\n[0]: 0.9\n[1]: 0.8\n");
        fclose (f);
      }
    snprintf (p64, sizeof p64, "%s/llm64.in", dir);
    f = fopen (p64, "w");
    if (f != NULL)
      fclose (f);
  }
  /* candidate == previous (same served output) -> promote */
  process ("{\"command\": \"canary\", \"model\": \"/tmp/cand.nn\","
           " \"previous\": \"/tmp/prev.nn\", \"threshold\": 0.05,"
           " \"run\": {\"instances\": 2, \"topologies\": [\"2,4,1\"],"
           " \"input\": [0.5, 0.3], \"aggregate\": \"mean\"}}");
  CHECK_STR (orc_engine_response (), "\"decision\": \"promote\"");
  CHECK_STR (orc_engine_response (), "\"score\": 1.000000");
  CHECK_STR (orc_engine_response (), "\"canary_instance\": 64");
  {
    const struct orc_mem_state *mem =
      orc_storage_mem_state (orc_engine_storage ());
    int saw = 0;

    for (int i = 0; i < mem->n_incidents; i++)
      if (strcmp (mem->incidents[i].kind, "canary-promote") == 0)
        saw = 1;
    CHECK (saw);                        /* decision journaled */
  }

  /* the canary instance now serves a divergent output -> rollback
   * (regression 1 - score > threshold) */
  {
    char p64[512];
    FILE *f;

    snprintf (p64, sizeof p64, "%s/llm64.out", dir);
    f = fopen (p64, "w");
    if (f != NULL)
      {
        fprintf (f, "Output:\n[0]: 0.1\n[1]: 0.2\n");
        fclose (f);
      }
    /* the previous probe reads the NEW file too in dir mode, so to
     * get a divergence we point "previous" at a different seeded
     * instance via a fresh output: emulate by restoring llm1 */
  }
  /* deterministic rollback: previous served output differs from the
   * candidate one.  In dir mode both probes read llm64.out, so use
   * two canary calls with a rewrite in between is racy; instead we
   * check the rollback path with a zero-similarity vector by making
   * the baseline the reference (no "previous"): baseline aggregate
   * is [0.85,0.85] (mean of llm1/llm2), llm64 serves [0.1,0.2] ->
   * score well below 1 - 0.05 */
  process ("{\"command\": \"canary\", \"model\": \"/tmp/cand.nn\","
           " \"threshold\": 0.05,"
           " \"run\": {\"instances\": 2, \"topologies\": [\"2,4,1\"],"
           " \"input\": [0.5, 0.3], \"aggregate\": \"mean\"}}");
  CHECK_STR (orc_engine_response (), "\"decision\": \"rollback\"");
  {
    const struct orc_mem_state *mem =
      orc_storage_mem_state (orc_engine_storage ());
    int saw = 0;

    for (int i = 0; i < mem->n_incidents; i++)
      if (strcmp (mem->incidents[i].kind, "canary-rollback") == 0)
        saw = 1;
    CHECK (saw);
  }
  process ("{\"command\": \"metrics\"}");
  CHECK_STR (orc_engine_response (), "gnuai_canary_promoted_total 1");
  CHECK_STR (orc_engine_response (), "gnuai_canary_rolled_back_total 1");

  /* contract: canary needs a model and a probe run */
  process ("{\"command\": \"canary\", \"run\": {\"instances\": 1,"
           " \"topologies\": [\"2,4,1\"], \"input\": [0.5],"
           " \"aggregate\": \"mean\"}}");
  CHECK_STR (orc_engine_response (), "\"invalid\": \"model\"");
  process ("{\"command\": \"canary\", \"model\": \"/tmp/x.nn\"}");
  CHECK_STR (orc_engine_response (), "\"invalid\": \"run\"");



  /* 5b. orc_storage_select_desc: most recent runs first (4.5
   * robustness: crash recovery must see the newest rows). */
  {
    char rows[4096];
    long cnt = 0;
    struct orc_run_row r1, r2;
    long long id1 = 0, id2 = 0;

    memset (&r1, 0, sizeof r1);
    memset (&r2, 0, sizeof r2);
    r1.descriptor = "{\"instances\": 1, \"topologies\": [\"1,1\"], "
                    "\"input\": [0], \"aggregate\": \"mean\"}";
    r1.aggregate_strategy = "mean";
    r2.descriptor = r1.descriptor;
    r2.aggregate_strategy = "mean";
    CHECK (orc_storage_write_run (orc_engine_storage (), &r1, &id1)
           == ORC_ST_OK);
    CHECK (orc_storage_write_run (orc_engine_storage (), &r2, &id2)
           == ORC_ST_OK);
    CHECK (id2 > id1);
    CHECK (orc_storage_select_desc (orc_engine_storage (), "runs",
                                   NULL, NULL, 1, rows, sizeof rows,
                                   &cnt) == ORC_ST_OK);
    {
      char want[32];

      snprintf (want, sizeof want, "\"id\": %lld", id2);
      CHECK (strstr (rows, want) != NULL);   /* newest first */
      CHECK (cnt == 1);
    }
    CHECK (orc_storage_select (orc_engine_storage (), "runs",
                               NULL, NULL, 1, rows, sizeof rows,
                               &cnt) == ORC_ST_OK);
    CHECK (strstr (rows, "\"id\": 1") != NULL);  /* oldest first */
  }


  orc_engine_shutdown ();
  /* Leave the tree exactly as we found it (distcheck checks). */
  for (int i = 1; i <= 64; i++)
    {
      char p[512];

      snprintf (p, sizeof p, "%s/llm%d.in", dir, i);
      unlink (p);
      snprintf (p, sizeof p, "%s/llm%d.out", dir, i);
      unlink (p);
    }
  rmdir (dir);

  printf ("test_engine: %d checks, %d failures\n",
          checks_run, checks_failed);
  return checks_failed > 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}
