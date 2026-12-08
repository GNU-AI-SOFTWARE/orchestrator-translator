/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * main-hurd.c — Entry point of the /orchestrate translator on
 * GNU/Hurd.
 *
 * The canonical trivfs translator structure, like neuron-translator
 * and data-base-translator: get the bootstrap port, reply with
 * trivfs_startup, then serve RPCs forever through the demuxer
 * (the hooks live in trivfs-hooks.c).  The command engine (the
 * scheduler, the aggregator, the storage layer) is initialized
 * before settrans gets its reply, so a mounted orchestrator is a
 * working orchestrator.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

/* GNU Mach 1.8+git20260224 (the 2026-03-14 preinstalled image):
 * its installed headers drop the processor_name_array_t
 * typedef, so the MIG-generated mach_host.h - and with it
 * <mach.h> itself - does not compile.  The current ports
 * package (2:1.8+git20260805-4) carries the typedef in
 * <mach/mach_types.h> as
 *   typedef mach_port_t *processor_name_array_t;
 * Define it the SAME way here: C tolerates the identical
 * redefinition, so this keeps compiling on fixed systems. */

#include <mach/port.h>                  /* mach_port_t */
typedef mach_port_t *processor_name_array_t;

#include <hurd.h>
#include <hurd/ports.h>
#include <hurd/netfs.h>
#include <hurd/fsys.h>

#include <argp.h>
#include <error.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "orchestrate.h"

/* netfs (phase A1b): the fixed node tree is built by
 * orc_netfs_init_tree() (netfs-hooks.c) before netfs_startup. */
void orc_netfs_init_tree (void);

const char *argp_program_version = "orchestrator-translator (GNU AI) "
                                    VERSION;
const char *argp_program_bug_address = "<claire@gnu-ai.org>";
static char doc[] = "Coordination layer of the GNU AI stack"
                    " for GNU/Hurd.";

static void
print_version_hook (FILE *stream, struct argp_state *state)
{
  (void) state;

  fprintf (stream, "%s\n", argp_program_version);
  fprintf (stream, "License GPLv3+: GNU GPL version 3 or later"
           " <https://gnu.org/licenses/gpl.html>.\n");
  fprintf (stream, "This is free software: you are free to change"
           " and redistribute it.\n");
  fprintf (stream, "There is NO WARRANTY, to the extent permitted"
           " by law.\n");
}

void (*argp_program_version_hook) (FILE *, struct argp_state *)
    = print_version_hook;

/* The frozen mount conventions (PLAN.md section 3.3): instances
 * on /llm<N>, persistence through /db. */
static struct argp_option options[] = {
  {"instances", 'i', "SPEC", 0,
   "instance transport: node:/llm (default) or dir:<path>", 0},
  {"neuron", 'n', "PATH", 0,
   "neuron translator binary settrans starts (default"
   " /hurd/sigmoid-neuron-translator)", 0},
  {"no-mount", 'M', 0, 0, "reuse already mounted instances", 0},
  {"nodes", 'N', "N", 0,
   "partition the fleet into N logical nodes (phase 4.1, default 1)", 0},
  {"fleet", 'F', "M", 0,
   "fleet size in /llm nodes (phase 4.1, default 64)", 0},
  {"min-instances", 'm', "N", 0,
   "autoscaling floor (phase 4.3, default 1)", 0},
  {"max-instances", 'x', "N", 0,
   "autoscaling ceiling (phase 4.3, default fleet)", 0},
  {"idle-timeout", 't', "S", 0,
   "idle seconds before scale-down (phase 4.3, default 30)", 0},
  {"no-autoscale", 'A', 0, 0,
   "disable the idle scale-down (phase 4.3)", 0},
  {"storage", 's', "SPEC", 0,
   "storage backend: db:/db (default), dbexec:<bin> or mem"
   " (tests only)", 0},
  {"httpfs", 'H', "PATH", 0,
   "httpfs translator binary used by the fetch command"
   " (default: $HTTPFS_BIN, /root/src/httpfs-translator/src/httpfs,"
   " /usr/local/bin/httpfs, then PATH)", 0},
  {"help", 'h', 0, 0, "display this help and exit", 0},
  { 0 }
};

static struct orc_config cfg = { 0 };
static bool cfg_no_mount = false;
static bool cfg_no_autoscale = false;

static error_t
parse_opt (int key, char *arg, struct argp_state *state)
{
  switch (key)
    {
    case 'i':
      cfg.instio = arg;
      break;
    case 'n':
      cfg.neuron_bin = arg;
      break;
    case 'M':
      cfg_no_mount = true;
      break;
    case 'N':
      cfg.nodes = atoi (arg);
      break;
    case 'F':
      cfg.fleet = atoi (arg);
      break;
    case 'm':
      cfg.min_online = atoi (arg);
      break;
    case 'x':
      cfg.max_online = atoi (arg);
      break;
    case 't':
      cfg.idle_timeout = atoll (arg);
      break;
    case 'A':
      cfg_no_autoscale = true;
      break;
    case 's':
      cfg.storage = arg;
      break;
    case 'H':
      cfg.httpfs = arg;
      break;
    case 'h':
      argp_state_help (state, stdout, ARGP_HELP_STD_HELP);
      exit (EXIT_SUCCESS);
    case ARGP_KEY_SUCCESS:
      cfg.mount = !cfg_no_mount;
      cfg.autoscale = !cfg_no_autoscale;   /* phase 4.3: default on */
      if (cfg.idle_timeout <= 0)
        cfg.idle_timeout = 30;
      if (cfg.nodes < 1)
        cfg.nodes = 1;
      if (cfg.fleet < 1)
        cfg.fleet = 64;
      break;
    default:
      return ARGP_ERR_UNKNOWN;
    }
  return 0;
}

static struct argp argp = { options, parse_opt, 0, doc, 0, 0, 0 };

int
main (int argc, char *argv[])
{
  mach_port_t bootstrap;

  argp_parse (&argp, argc, argv, 0, 0, 0);

  /* libnetfs first, exactly like httpfs/inference: the tree and the
   * port buckets exist before settrans is answered.  The engine is
   * initialized only AFTER netfs_startup: until the startup RPC is
   * done, this process has no root port, so opening /db or mounting
   * /llm<N> would send filesystem RPCs on the bootstrap port and
   * corrupt the handshake. */
  netfs_init ();
  orc_netfs_init_tree ();

  task_get_bootstrap_port (mach_task_self (), &bootstrap);
  if (bootstrap == MACH_PORT_NULL)
    error (1, 0, "Must be started as a translator");

  /* NB: the return value of netfs_startup is the reply's retry port
   * name, not an error code — httpfs and inference-translator ignore
   * it, and so do we.  Failures inside netfs_startup are fatal via
   * error() before it returns. */
  netfs_startup (bootstrap, 0);

  /* Now the root port is ours: transports and storage can open. */
  if (orc_engine_init (&cfg) < 0)
    error (1, errno, "initializing the orchestration engine");

  netfs_server_loop ();                      /* never returns */

  orc_engine_shutdown ();
  return 0;
}
