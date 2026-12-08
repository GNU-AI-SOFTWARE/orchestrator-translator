/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/* agent.h — the world-agent loop (docs/PROMPT-world-agent.md).
 *
 * The agent drives the LLM ONLY through the instance transport
 * (orc_instio: write one prompt line, read the state text), so any
 * plain .sh can replace the LLM by touching the node files directly
 * (tests/llm-stub.sh).  No shell, no sockets, no direct model access.
 */

#ifndef ORC_AGENT_H
#define ORC_AGENT_H

#include "contract.h"
#include "instio.h"
#include "storage.h"

/* Run one agent session and build the response line into SLOT.
 * Returns the response length (>= 0; the slot holds a valid or
 * invalid answer), or -1 with errno == EIO on transport failure. */
int orc_agent_run (struct orc_instio *io, struct orc_storage *st,
                   const struct orc_request *req,
                   char *slot, size_t cap);

/* World-agent v3 (phase 4.5) compute-budget bounds, in bytes: the
 * budget covers all LLM I/O (prompts written + states read) plus tool
 * results of one session. */
#define ORC_AGENT_DEFAULT_BUDGET (1024LL * 1024)        /* 1 MiB */
#define ORC_AGENT_MAX_BUDGET (64LL * 1024 * 1024)       /* 64 MiB */

/* E5 metrics: agent session counters. */
void orc_agent_stats (long long *runs, long long *turns,
                      long long *budget_exceeded);

#endif /* ORC_AGENT_H */
