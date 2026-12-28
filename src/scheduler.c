/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * scheduler.c — Starting and collecting the instances of one run.
 *
 * For each instance: mount (node mode) or open (dir mode), write
 * the topology line, write the input line, read the state text,
 * pick the output vector out of it, persist the row — then move
 * to the next instance.  A failed instance is a status ("failed"),
 * never a crash of the run: the run survives with fewer answers,
 * which is exactly what the aggregator is for (PLAN.md section
 * 5, phase 2 generalizes this to mid-run losses).
 */

#ifndef _GNU_SOURCE
# define _GNU_SOURCE 1        /* clock_gettime */
#endif

#include "scheduler.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "neuron.h"

static long long
sched_now_ms (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* One attempt at collecting the output of instance ID: mount or
 * open, write topology, write input, read the state text.  Returns
 * true and fills OUT/N_OUT when an output vector was collected. */
static bool
try_instance (struct orc_instio *io, int id, const char *topology,
              const char *input_line, char *text, size_t text_cap,
              double *out, int *n_out)
{
  struct orc_inst inst;
  long len;

  if (orc_inst_begin (io, id, &inst) < 0)
    return false;
  if (orc_inst_write (&inst, topology) < 0)
    {
      orc_inst_end (&inst);
      return false;
    }
  if (orc_inst_write (&inst, input_line) < 0)
    {
      orc_inst_end (&inst);
      return false;
    }
  len = orc_inst_read (&inst, text, text_cap);
  orc_inst_end (&inst);
  if (len < 0)
    return false;
  text[len < (long) text_cap ? len : (long) text_cap - 1] = '\0';
  *n_out = orc_neuron_parse_outputs (text, (size_t) len, out,
                                     ORC_MAX_OUTPUT);
  return *n_out > 0;
}

int
orc_scheduler_run (struct orc_instio *io, struct orc_storage *st,
                   const struct orc_descriptor *desc,
                   long long run_id, struct orc_sched_result *res,
                   bool (*cancel_cb) (void *ctx), void *ctx,
                   long long deadline_ms)
{
  char input_line[ORC_MAX_INPUT * 16 + 2];
  char text[ORC_INST_TEXT_MAX];
  double out[ORC_MAX_OUTPUT];

  memset (res, 0, sizeof *res);
  res->n = desc->instances;

  if (orc_neuron_input_line (desc->input, desc->n_input, input_line,
                             sizeof input_line) == 0)
    {
      errno = EINVAL;                       /* unreachable: bounded */
      return -1;
    }

  if (desc->n_topologies < 1)
    {
      errno = EINVAL;
      return -1;
    }

  /* Phase 4.1 — multi-node placement: instance k of the run is placed
   * round-robin over the io->nodes logical nodes, so a run of N
   * instances spreads evenly instead of filling one node first.
   * The owning node is recorded per instance for health/metrics. */
  int nodes = io->nodes > 0 ? io->nodes : 1;
  int per_node = orc_instio_per_node (io);

  for (int i = 0; i < desc->instances; i++)
    {
      struct orc_inst_out *o = &res->inst[i];
      const char *topology =
        desc->topologies[i % desc->n_topologies];
      int n_out = -1;
      bool ok = false;
      const char *incident_kind = NULL;
      int node = i % nodes;
      int id = node * per_node + i / nodes + 1;

      /* Phase 4.2: cooperative cancellation, polled between
       * instances (never mid-instance: a mounted translator must
       * finish the command it was given). */
      if (cancel_cb != NULL && cancel_cb (ctx))
        {
          res->cancelled = true;
          for (int j = i; j < desc->instances; j++)
            {
              res->inst[j].cancelled = true;
              res->inst[j].ok = false;
              strcpy (res->inst[j].topology,
                      desc->topologies[j % desc->n_topologies]);
            }
          break;
        }

      /* Wall-clock deadline (DoS cap): polled between instances so a
       * wedged fleet stalls the caller at most until the deadline —
       * essential when the caller holds the engine lock. */
      if (deadline_ms > 0 && sched_now_ms () >= deadline_ms)
        {
          res->timed_out = true;
          for (int j = i; j < desc->instances; j++)
            {
              res->inst[j].cancelled = true;
              res->inst[j].ok = false;
              strcpy (res->inst[j].topology,
                      desc->topologies[j % desc->n_topologies]);
            }
          break;
        }

      strcpy (o->topology, topology);
      o->id = id;
      o->node = node;

      /* Supervisor (PLAN phase 2): one restart per failed instance,
       * each failure persisted in the incidents table. */
      ok = try_instance (io, id, topology, input_line, text,
                         sizeof text, out, &n_out);
      if (!ok)
        {
          struct orc_incident_row inc;

          inc.run_id = run_id;
          inc.instance_id = 0;
          inc.kind = "crash";
          orc_storage_write_incident (st, &inc, NULL);
          ok = try_instance (io, id, topology, input_line, text,
                             sizeof text, out, &n_out);
          if (!ok)
            incident_kind = "restart";
        }
      if (ok)
        {
          o->n_out = n_out;
          memcpy (o->out, out, (size_t) n_out * sizeof *out);
          res->n_ok++;
        }

      o->ok = ok;
      {
        /* Phase A4: the instance rows are persisted by the caller
         * (engine worker / replay) once the aggregate — and thus the
         * per-instance scores — is known.  Only the incident is
         * journaled here. */
        if (!ok)
          {
            struct orc_incident_row inc;

            inc.run_id = run_id;
            inc.instance_id = 0;
            inc.kind = incident_kind != NULL ? incident_kind : "crash";
            orc_storage_write_incident (st, &inc, NULL);
          }
      }
    }

  return 0;
}
