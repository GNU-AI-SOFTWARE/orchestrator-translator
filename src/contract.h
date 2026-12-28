/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * contract.h — The frozen task descriptor and command line of
 * /orchestrate (PLAN.md sections 3.3 and 5 phase 0).
 *
 * One command is ONE complete JSON line.  Everything the caller
 * needs to know is in the data: a violation of the contract is a
 * readable "invalid" response, never a crash, never a guess — the
 * same discipline as /db.
 *
 * Pure C23/POSIX, no allocation: the caller provides the buffers.
 */

#ifndef ORC_CONTRACT_H
#define ORC_CONTRACT_H

#include <stdbool.h>
#include <stddef.h>

/* --- Limits (phase 1) ------------------------------------------------
 * The command line stays small: network contents arrive with
 * phase 3 (via httpfs), never inline.  The input vector is
 * bounded by the command line of a neuron-translator instance
 * (SPEC.md section 2). */
#define ORC_MAX_LINE       (64u * 1024u)   /* bytes per command line */
#define ORC_MAX_INSTANCES  64
#define ORC_MAX_TOPOLOGIES 64
#define ORC_MAX_TOPOLOGY   63              /* bytes, NUL excluded */
#define ORC_MAX_INPUT      64              /* values per input vector */
#define ORC_MAX_OUTPUT     256             /* values per instance output */
#define ORC_SCRATCH        (ORC_MAX_LINE + 4096u)
#define ORC_MAX_RESPONSE   (16u * 1024u)   /* status/result JSON bound;
                                             * the spec command serves the
                                             * embedded standards (~10 KiB),
                                             * hence 16 KiB, not 2 KiB */

/* --- Commands --------------------------------------------------------- */
enum orc_command
  {
    ORC_CMD_INVALID = 0,
    ORC_CMD_RUN,          /* {"run": {...}} or a bare descriptor */
    ORC_CMD_STATUS,       /* {"command": "status"} */
    ORC_CMD_RESULT,       /* {"command": "result"} */
    ORC_CMD_FETCH,        /* {"command": "fetch", "url": ...} (phase 3) */
    ORC_CMD_FETCH_RUN,    /* {"command": "fetch_run", "url": ...,  */
                          /*  "run": {...} sans "input"}            */
    ORC_CMD_REPLAY,       /* {"command": "replay", "run_id": N} (A3) */
    ORC_CMD_HISTORY,      /* {"command": "history"} (A3)             */
    ORC_CMD_WATCH,        /* {"command": "watch"} (A4)               */
    ORC_CMD_AUTOLEARN,    /* {"command": "autolearn", "enabled": b,  */
                          /*  "threshold": x} (self-learning loop)   */
    ORC_CMD_CONVERSATION, /* {"command": "conversation", "rounds": N, */
    ORC_CMD_SHARD,        /* {"command": "shard", "model": ..., "shards": N, */
    ORC_CMD_METRICS,      /* {"command": "metrics"} (phase E5, Prometheus-style) */
    ORC_CMD_AGENT,        /* {"command": "agent", "goal": ..., ...} (world agent) */
    ORC_CMD_QUEUE,        /* {"command": "queue"} — list queued runs (4.2) */
    ORC_CMD_CANCEL,       /* {"command": "cancel", "run_id": N} (4.2) */
    ORC_CMD_SCALE,        /* {"command": "scale", "target": N} (4.3) */
    ORC_CMD_AUTOSCALE,    /* {"command": "autoscale", "enabled": b, ...} (4.3) */
    ORC_CMD_CANARY,       /* {"command": "canary", "model": ..., "run": {...}} (4.4) */
                          /*  + descriptor keys} : the instances     */
                          /*  talk to each other for N rounds, the    */
                          /*  transcript is archived in /db           */
    ORC_CMD_SPEC,         /* {"command": "spec", "name": "r7rs"} — reference */
                          /*  standard embarquee (version dev), ex. le    */
                          /*  R7RS du langage Scheme (docs/standards/)    */
    ORC_CMD_AGENTS,       /* {"command": "agents"} — liste embarquee des    */
                          /*  agents GNU AI (.opencode/agents)           */
  };

/* --- Readable reasons of the "invalid" response ----------------------- */
enum orc_invalid
  {
    ORC_INVALID_LINE = 0,   /* not one single complete JSON object */
    ORC_INVALID_JSON,       /* malformed JSON */
    ORC_INVALID_FIELD,      /* required field missing */
    ORC_INVALID_TYPE,       /* field with the wrong JSON type */
    ORC_INVALID_VALUE,      /* value out of the contract bounds */
    ORC_INVALID_KEY,        /* unknown key */
    ORC_INVALID_TOOLONG,    /* command line exceeds ORC_MAX_LINE */
  };

const char *orc_invalid_reason (enum orc_invalid reason);

/* --- The task descriptor (frozen, SPEC.md section 6) ------------------- */
struct orc_descriptor
  {
    int  instances;                        /* 1..ORC_MAX_INSTANCES */
    int  n_topologies;
    char topologies[ORC_MAX_TOPOLOGIES][ORC_MAX_TOPOLOGY + 1];
    bool auto_topologies;                  /* phase A4: "topologies": "auto" */
    int  n_input;
    double input[ORC_MAX_INPUT];
    char aggregate[16];                    /* "majority" | "mean" */
    int  priority;                         /* phase 4.2: queue priority
                                            * (-99..99, default 0, higher
                                            * runs first, FIFO within a
                                            * priority) */
    char raw[ORC_MAX_LINE];                /* verbatim JSON, persisted */
  };

struct orc_request
  {
    enum orc_command command;
    struct orc_descriptor desc;
    char url[2048];         /* fetch / fetch_run */
    bool input_optional;    /* fetch_run: input comes from the fetch */
    long long run_id;       /* replay */
    /* autolearn (self-learning loop) */
    bool autolearn_set;
    bool autolearn_enabled;
    bool has_threshold;
    double threshold;
    long long rounds;      /* conversation: number of exchange rounds */
    /* shard (phase E3): model file + shard count; input comes from run */
    char model[512];
    long long shards;
    bool has_model;
    bool has_shards;
    char previous[512];     /* canary (4.4): model to restore on rollback */
    bool has_previous;
    /* agent (world agent, docs/PROMPT-world-agent.md) */
    char goal[4097];        /* 1..4096 chars, required */
    size_t goal_len;
    bool has_goal;
    char tools[16][32];     /* allowlist subset, default read-only+db_insert */
    int n_tools;
    bool tools_set;
    long long max_turns;    /* 0 = unset (default 16), 1..64 */
    long long agent_instance; /* 0 = unset (default 1), >= 1 */
    long long agent_fleet;    /* world-agent v2: 0 = unset (default 1),
                                 1..ORC_MAX_INSTANCES /llm nodes vote */
    long long agent_budget;   /* world-agent v3 (4.5): compute budget in
                                 bytes over LLM I/O + tool results;
                                 0 = unset (default), 1..64 MiB */
    /* phase 4.3: autoscaling */
    bool has_target;            /* scale: "target": N (required) */
    long long scale_target;
    bool autoscale_set;         /* autoscale: at least one field given */
    bool autoscale_enabled;
    bool has_min;
    long long min_online;
    bool has_max;
    long long max_online;
    bool has_idle;
    long long idle_timeout;     /* seconds before scaling down when idle */
    /* spec: {"command": "spec", "name": "r7rs"} */
    char spec_name[64];         /* required, e.g. "r7rs" */
    bool has_spec_name;
    /* When command is ORC_CMD_INVALID: */
    enum orc_invalid invalid;
    char invalid_detail[32];
  };

/* Parse one complete command line (without its newline).
 * Always fills REQ: on failure command is ORC_CMD_INVALID. */
void orc_parse (const char *line, size_t len,
                char *scratch, size_t scratch_cap,
                struct orc_request *req);

/* --- Response builders ------------------------------------------------
 * Write one JSON line (no trailing newline) into BUF, return its
 * length; 0 when it does not fit (never truncate a JSON line). */
size_t orc_response_invalid (char *buf, size_t cap,
                             enum orc_invalid reason,
                             const char *detail);
size_t orc_response_empty (char *buf, size_t cap);

#endif /* ORC_CONTRACT_H */
