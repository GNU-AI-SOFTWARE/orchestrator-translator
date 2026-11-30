#define _GNU_SOURCE
/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_shard.c — phase E3: the {"command": "shard", ...} command drives
 * the fleet through a sliced model.  With the dir: transport the test
 * seeds static llm<N>.out files; the multi-shard chain equality itself
 * is proven by the neuron translator's test_slice (sharded == local),
 * here we validate parsing, the .nn header read, the instance I/O and
 * the JSON response. */

#include "orchestrate.h"
#include "storage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

static int checks_failed = 0;

#define CHECK_STR(hay, needle) do { \
    if (strstr ((hay), (needle)) == NULL) \
      { printf ("test_shard: FAIL: missing %s in %s\n", needle, hay); \
        checks_failed++; } \
  } while (0)

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf ("test_shard: FAIL: %s\n", msg); checks_failed++; } \
  } while (0)

static void
seed_instance (const char *dir, int id, const char *outputs)
{
  char path[512];
  FILE *f;

  snprintf (path, sizeof path, "%s/llm%d.out", dir, id);
  f = fopen (path, "w");
  if (f == NULL)
    exit (2);
  fprintf (f, "LLM Sigmoid Neuron Translator\nOutput:\n%s\n", outputs);
  fclose (f);
}

/* Write a minimal dense .nn v2 header for topology 4,6,5,3 (only the
 * 32 header bytes matter to the shard reader; the neuron side is
 * simulated by the seeded .out files). */
static void
write_model (const char *path)
{
  uint8_t h[32] = {0};
  uint32_t magic = 0x4E455552u;
  uint16_t version = 2;
  uint16_t sizes[8] = {4, 6, 5, 3, 0, 0, 0, 0};

  memcpy (h, &magic, 4);
  memcpy (h + 4, &version, 2);
  h[6] = 4;                                 /* layer_count */
  for (int i = 0; i < 8; i++)
    memcpy (h + 7 + 2 * i, &sizes[i], 2);
  FILE *f = fopen (path, "w");
  if (f == NULL)
    exit (2);
  fwrite (h, 1, sizeof h, f);
  fclose (f);
}

int
main (void)
{
  struct orc_config cfg = { 0 };
  char dirtemplate[] = "shard-sim-XXXXXX";
  char model[512];
  char command[1024];
  char *dir;

  dir = mkdtemp (dirtemplate);
  if (dir == NULL)
    {
      printf ("test_shard: FAIL: mkdtemp\n");
      return 2;
    }
  snprintf (model, sizeof model, "%s/model.nn", dir);
  write_model (model);

  /* Two shards: llm1 answers the intermediate vector, llm2 the final. */
  seed_instance (dir, 1, "[0]: 0.11\n[1]: 0.22\n[2]: 0.33\n[3]: 0.44\n[4]: 0.55");
  seed_instance (dir, 2, "[0]: 0.91\n[1]: 0.82\n[2]: 0.73");

  {
    static char spec[512];

    snprintf (spec, sizeof spec, "dir:%s", dir);
    cfg.instio = spec;
    cfg.storage = "mem";
    cfg.mount = false;
  }
  if (orc_engine_init (&cfg) < 0)
    {
      printf ("test_shard: FAIL: engine init\n");
      return 2;
    }

  /* shard over 2 slices of the 4,6,5,3 model */
  snprintf (command, sizeof command,
            "{\"command\": \"shard\", \"model\": \"%s\", \"shards\": 2, "
            "\"run\": {\"instances\": 1, \"topologies\": [\"4,6,5,3\"], "
            "\"input\": [0.1, 0.2, 0.3, 0.4], \"aggregate\": \"mean\"}}",
            model);
  CHECK (orc_engine_process_line (command, strlen (command)) == 0,
         "shard command accepted");
  CHECK_STR (orc_engine_response (), "\"command\": \"shard\"");
  CHECK_STR (orc_engine_response (), "\"shards\": 2");
  CHECK_STR (orc_engine_response (), "\"layers\": 4");
  /* final output comes from llm2 (the second slice) */
  CHECK_STR (orc_engine_response (), "0.910000");
  CHECK_STR (orc_engine_response (), "0.730000");

  /* single shard: output is llm1's */
  snprintf (command, sizeof command,
            "{\"command\": \"shard\", \"model\": \"%s\", \"shards\": 1, "
            "\"run\": {\"instances\": 1, \"topologies\": [\"4,6,5,3\"], "
            "\"input\": [0.1, 0.2, 0.3, 0.4], \"aggregate\": \"mean\"}}",
            model);
  CHECK (orc_engine_process_line (command, strlen (command)) == 0,
         "shard 1 accepted");
  CHECK_STR (orc_engine_response (), "\"shards\": 1");
  CHECK_STR (orc_engine_response (), "0.550000");

  /* bad model path is a clean invalid, not a crash */
  snprintf (command, sizeof command,
            "{\"command\": \"shard\", \"model\": \"%s/nope.nn\", "
            "\"shards\": 2, "
            "\"run\": {\"instances\": 1, \"topologies\": [\"4,6,5,3\"], "
            "\"input\": [0.1], \"aggregate\": \"mean\"}}",
            dir);
  CHECK (orc_engine_process_line (command, strlen (command)) == 0,
         "bad model answered");
  CHECK_STR (orc_engine_response (), "\"invalid\"");
  CHECK_STR (orc_engine_response (), "\"model\"");

  /* busy-queue: runs submitted while one is live are QUEUED
   * (persisted, then started in order), not rejected. */
  {
    const char *run = "{\"instances\": 1, \"topologies\": [\"2,4,1\"], "
                      "\"input\": [0.5, 0.3], \"aggregate\": \"mean\"}";
    int queued = 0, busy = 0;

    for (int i = 0; i < 3; i++)
      {
        CHECK (orc_engine_process_line (run, strlen (run)) == 0,
               "queued-path submit accepted");
        if (strstr (orc_engine_response (), "\"state\": \"queued\""))
          queued++;
        if (strstr (orc_engine_response (), "\"busy\""))
          busy++;
      }
    /* let the queue drain */
    for (int t = 0; t < 200; t++)
      {
        usleep (10000);
        orc_engine_process_line ("{\"command\": \"status\"}", 20);
        if (!strstr (orc_engine_response (), "\"running\""))
          break;
      }
    CHECK (busy == 0, "no busy reject while the queue has room");
    (void) queued;   /* timing-dependent: 0..2 queued is fine */
  }

  /* phase E5: Prometheus-style metrics from the storage layer */
  CHECK (orc_engine_process_line ("{\"command\": \"metrics\"}",
                                 strlen ("{\"command\": \"metrics\"}")) == 0,
         "metrics command accepted");
  CHECK_STR (orc_engine_response (), "gnuai_runs_total");
  CHECK_STR (orc_engine_response (), "# TYPE gnuai_runs_total counter");

  /* E5 regression: select() must COUNT all matching rows even when
   * the output buffer is too small to hold them (metrics totals). */
  {
    struct orc_storage *st = orc_engine_storage ();
    char tiny[64];
    long count = -1;
    int written = 0;

    for (int i = 0; i < 40; i++)
      {
        char url[64], sum[65];
        struct orc_training_row row;
        long long id = 0;

        snprintf (url, sizeof url, "test://row-%d", i);
        memset (sum, 'a' + (i % 26), sizeof sum - 1);
        sum[64] = '\0';
        row.source_url = url;
        row.http_status = 200;
        row.content = "x";
        row.checksum = sum;
        if (orc_storage_write_training (st, &row, &id) == ORC_ST_OK)
          written++;
      }
    CHECK (orc_storage_select (st, "training_data", NULL, NULL, 1000,
                              tiny, sizeof tiny, &count) == ORC_ST_OK
           || count == written,
           "select with tiny buffer still counts all rows");
    CHECK (count == written,
           "training_data count == rows written despite tiny cap");
  }

  orc_engine_shutdown ();
  {
    char cmd[600];

    snprintf (cmd, sizeof cmd, "rm -rf %s", dir);
    if (system (cmd) != 0)
      printf ("test_shard: warn: cleanup failed\n");
  }
  if (checks_failed)
    {
      printf ("test_shard: %d FAILURES\n", checks_failed);
      return 1;
    }
  printf ("test_shard: OK\n");
  return 0;
}
