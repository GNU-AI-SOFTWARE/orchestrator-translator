/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * orchestrate.h — The command engine of /orchestrate.
 *
 * The whole translator behind its two faces (trivfs server on
 * GNU/Hurd, verification REPL elsewhere): one command line in,
 * one response line served by reads — the same slot mechanism
 * as /db, one cursor per reader.  The engine holds the state of
 * the last run; the status and the result are the trio JSON
 * types 2 and 3, frozen with inference-translator.
 */

#ifndef ORC_ORCHESTRATE_H
#define ORC_ORCHESTRATE_H

#include <stddef.h>

#include "contract.h"
#include "instio.h"
#include "storage.h"

/* Engine configuration, resolved once at startup (mount or REPL):
 * the instance transport spec ("node:/llm", "dir:..."), the
 * neuron translator binary (node mode), whether to mount, and
 * the storage spec ("db:/db", "dbexec:...", "mem") with the
 * optional conninfo handed to the dbexec child. */
struct orc_config
  {
    const char *instio;
    const char *neuron_bin;
    bool mount;
    const char *storage;
    const char *conninfo;
    const char *httpfs;       /* phase 3: httpfs binary for fetch */
    int nodes;                /* phase 4.1: logical nodes (default 1) */
    int fleet;                /* phase 4.1: fleet size (default 64) */
    int min_online;           /* phase 4.3: autoscaling floor (default 1) */
    int max_online;           /* phase 4.3: autoscaling ceiling (default fleet) */
    bool autoscale;           /* phase 4.3: scale down when idle (default true) */
    long long idle_timeout;   /* phase 4.3: idle seconds before scale-down
                                 (default 30) */
  };

/* Init from a configuration; the initial response slot is the
 * idle status.  Returns 0 or -1 with errno. */
int orc_engine_init (const struct orc_config *cfg);
void orc_engine_shutdown (void);

/* Process one complete command line (without its newline).
 * Returns 0, or -1 with errno == EIO when the transport layer
 * failed (an instance or /db unreachable); the response slot is
 * left unchanged in that case. */
int orc_engine_process_line (const char *line, size_t len);

/* The response to the last completed command (or the idle
 * status): served by reads, one cursor per reader. */
const char *orc_engine_response (void);
size_t orc_engine_response_len (void);

/* Phase 4.2: rebuild the FIFO queue from the persisted run rows
 * (a run without instance rows was never completed) and start the
 * head when idle.  Called by orc_engine_init; exposed for tests.
 * Returns the number of runs re-enqueued. */
int orc_engine_recover (void);

/* Unit tests only: the storage handle of the engine, to assert
 * the rows the run persisted (the mem backend). */
struct orc_storage *orc_engine_storage (void);

/* netfs views (A1b): build the trio type 2 / type 3 JSON into BUF,
 * one fresh build per call.  Returns the length, 0 when it does
 * not fit.  Thread-safe. */
size_t orc_engine_build_status (char *buf, size_t cap);
size_t orc_engine_build_result (char *buf, size_t cap);

#endif /* ORC_ORCHESTRATE_H */
