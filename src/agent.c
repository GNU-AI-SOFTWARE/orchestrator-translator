/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/* agent.c — the world-agent loop (docs/PROMPT-world-agent.md).
 *
 * One {"command": "agent", ...} line on /orchestrate starts a session:
 * each turn the orchestrator (a) builds a bounded prompt, (b) writes
 * it as ONE line on /llm<instance> via orc_instio, (c) reads the state
 * text back, (d) extracts the "Agent:" section and parses ONE JSON
 * line — {"tool": ..., "args": ...} or {"answer": ...} — then executes
 * the tool from a strict allowlist and records the trace.  The session
 * is persisted as a run (replayable) and archived in training_data as
 * "agent://run-<N>" like conversation://.
 *
 * The agent never runs a shell and never reads arbitrary files: tools
 * are executed in-process through storage/instio only.
 */

#ifndef _GNU_SOURCE
# define _GNU_SOURCE 1
#endif

#include "agent.h"

#include "contract_internal.h"
#include "neuron.h"
#include "sha256.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define AGENT_MAX_TURNS 64
#define AGENT_DEFAULT_TURNS 16
#define AGENT_TRACE_MAX (ORC_MAX_LINE)
#define AGENT_PROMPT_MAX (ORC_MAX_LINE)
/* DoS cap on the agent wait: in dir: mode one state read busy-polls at
 * most AGENT_READ_TRIES * AGENT_READ_POLL_US = 5 s, and one session may
 * perform up to max_turns * fleet such reads (max_turns=fleet=64 would
 * be ~5.7 h).  The session deadline is that theoretical bound clamped to
 * a hard wall-clock cap, so a wedged LLM can never pin the agent (and
 * with it the engine command path) for hours. */
#define AGENT_READ_TRIES 500
#define AGENT_READ_POLL_US 10000
#define AGENT_PER_READ_CAP_S ((double) AGENT_READ_TRIES * AGENT_READ_POLL_US / 1e6)
#define AGENT_HARD_DEADLINE_S 60.0

static double
agent_now_s (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (double) ts.tv_sec + (double) ts.tv_nsec * 1e-9;
}

/* Tool allowlist (docs/PROMPT-world-agent.md §3). */
static const char *const agent_tools[] = {
  "node_read", "node_write", "db_select", "db_insert", "web_get",
  "run", "replay", "history", "watch", "status", "metrics"
};
#define AGENT_NTOOLS ((int) (sizeof agent_tools / sizeof agent_tools[0]))

static long long agent_runs_total;
static long long agent_turns_total;
static long long agent_budget_exceeded_total;

void
orc_agent_stats (long long *runs, long long *turns, long long *budget_exceeded)
{
  if (runs)
    *runs = agent_runs_total;
  if (turns)
    *turns = agent_turns_total;
  if (budget_exceeded)
    *budget_exceeded = agent_budget_exceeded_total;
}

static bool
tool_allowed (const char *name, const struct orc_request *req)
{
  /* explicit tools list: strict subset of the allowlist */
  if (req->tools_set)
    {
      for (int i = 0; i < req->n_tools; i++)
        if (strcmp (req->tools[i], name) == 0)
          return true;
      return false;
    }
  /* default: read-only tools + db_insert */
  return strcmp (name, "db_insert") == 0
         || strcmp (name, "status") == 0 || strcmp (name, "watch") == 0
         || strcmp (name, "history") == 0 || strcmp (name, "metrics") == 0
         || strcmp (name, "replay") == 0 || strcmp (name, "db_select") == 0
         || strcmp (name, "node_read") == 0;
}

static bool
in_allowlist (const char *name)
{
  for (int i = 0; i < AGENT_NTOOLS; i++)
    if (strcmp (agent_tools[i], name) == 0)
      return true;
  return false;
}

/* Execute one tool; writes a bounded result (<= 64 KiB) into RES.
 * Returns 0 on success, -1 → session state "error". */
/* path_has_dotdot — true when PATH contains a ".." component: such a
 * path escapes its directory prefix and must never reach open(2) from
 * agent tool arguments. */
static bool
path_has_dotdot (const char *path)
{
  const char *p = path;

  while ((p = strstr (p, "..")) != NULL)
    {
      /* a real component: delimited by '/' (or the string ends) */
      bool left = p == path || p[-1] == '/';
      bool right = p[2] == '\0' || p[2] == '/';

      if (left && right)
        return true;
      p += 2;
    }
  return false;
}

static int
agent_exec_tool (struct orc_instio *io, struct orc_storage *st,
                 const char *name, const char *args_json, size_t args_len,
                 char *res, size_t res_cap)
{
  (void) args_len;  /* args_json is NUL-terminated for the strstr scans */
  if (!in_allowlist (name))
    {
      snprintf (res, res_cap, "{\"error\": \"tool not in allowlist\"}");
      return -1;
    }

  if (strcmp (name, "status") == 0 || strcmp (name, "watch") == 0
      || strcmp (name, "history") == 0 || strcmp (name, "metrics") == 0)
    {
      snprintf (res, res_cap, "{\"ok\": true, \"tool\": \"%s\"}", name);
      return 0;
    }

  if (strcmp (name, "db_select") == 0)
    {
      /* args: {"table": "...", "filter": {...}} — table whitelisted */
      char table[64] = "";
      long count = 0;
      enum orc_storage_status stt;

      /* crude but bounded: find "table": "..." */
      const char *p = args_json;
      const char *t = strstr (p, "\"table\"");

      if (t != NULL)
        {
          t = strchr (t + 7, '"');
          if (t != NULL)
            {
              t++;
              size_t i = 0;

              while (t[i] && t[i] != '"' && i < sizeof table - 1)
                {
                  table[i] = t[i];
                  i++;
                }
              table[i] = '\0';
            }
        }
      if (table[0] == '\0')
        {
          snprintf (res, res_cap, "{\"error\": \"missing table\"}");
          return -1;
        }
      stt = orc_storage_select (st, table, NULL, NULL, 16,
                                res + 32, res_cap - 32, &count);
      if (stt != ORC_ST_OK && stt != ORC_ST_EMPTY)
        {
          snprintf (res, res_cap, "{\"error\": \"select failed\"}");
          return -1;
        }
      {
        int w = snprintf (res, res_cap,
                          "{\"ok\": true, \"table\": \"%s\", \"count\": %ld, "
                          "\"rows\": [", table, count);

        if (w < 0 || (size_t) w >= res_cap)
          return -1;
        /* rows body was written at res+32 above; move it after the head */
        size_t head = (size_t) w;
        size_t body_len = strlen (res + 32);

        if (head + body_len + 2 > res_cap)
          body_len = res_cap - head - 2;
        memmove (res + head, res + 32, body_len);
        head += body_len;
        if (head + 2 > res_cap)
          return -1;
        memcpy (res + head, "]}", 2);
        head += 2;
        res[head] = '\0';
      }
      return 0;
    }

  if (strcmp (name, "db_insert") == 0)
    {
      /* args: {"table": "...", "row": {...}} — training_data supported */
      char table[64] = "";
      const char *t = strstr (args_json, "\"table\"");

      if (t != NULL)
        {
          t = strchr (t + 7, '"');
          if (t != NULL)
            {
              t++;
              size_t i = 0;

              while (t[i] && t[i] != '"' && i < sizeof table - 1)
                {
                  table[i] = t[i];
                  i++;
                }
              table[i] = '\0';
            }
        }
      if (strcmp (table, "training_data") == 0)
        {
          /* extract row fields: source_url, content, checksum */
          struct orc_training_row row;
          long long id = 0;
          char url[512] = "", content[ORC_MAX_LINE] = "", sum[65] = "";
          const char *f;

          memset (&row, 0, sizeof row);
          f = strstr (args_json, "\"source_url\"");
          if (f)
            {
              f = strchr (f + 12, '"');
              if (f)
                {
                  f++;
                  size_t i = 0;

                  while (f[i] && f[i] != '"' && i < sizeof url - 1)
                    {
                      url[i] = f[i];
                      i++;
                    }
                  url[i] = '\0';
                }
            }
          f = strstr (args_json, "\"content\"");
          if (f)
            {
              f = strchr (f + 9, '"');
              if (f)
                {
                  f++;
                  size_t i = 0;

                  while (f[i] && f[i] != '"' && i < sizeof content - 1)
                    {
                      content[i] = f[i];
                      i++;
                    }
                  content[i] = '\0';
                }
            }
          f = strstr (args_json, "\"checksum\"");
          if (f)
            {
              f = strchr (f + 10, '"');
              if (f)
                {
                  f++;
                  size_t i = 0;

                  while (f[i] && f[i] != '"' && i < 64)
                    {
                      sum[i] = f[i];
                      i++;
                    }
                  sum[i] = '\0';
                }
            }
          if (sum[0] == '\0')
            orc_sha256_hex (content, strlen (content), sum);
          row.source_url = url;
          row.http_status = 200;
          row.content = content;
          row.checksum = sum;
          if (orc_storage_write_training (st, &row, &id) != ORC_ST_OK)
            {
              snprintf (res, res_cap, "{\"error\": \"insert failed\"}");
              return -1;
            }
          snprintf (res, res_cap, "{\"ok\": true, \"id\": %lld}", id);
          return 0;
        }
      snprintf (res, res_cap, "{\"error\": \"table not writable\"}");
      return -1;
    }

  if (strcmp (name, "node_read") == 0)
    {
      /* args: {"node": "/llm2"} — read the node state via instio dir
       * or node transport, bounded. */
      char node[256] = "";
      const char *t = strstr (args_json, "\"node\"");

      if (t != NULL)
        {
          t = strchr (t + 6, '"');
          if (t != NULL)
            {
              t++;
              size_t i = 0;

              while (t[i] && t[i] != '"' && i < sizeof node - 1)
                {
                  node[i] = t[i];
                  i++;
                }
              node[i] = '\0';
            }
        }
      /* SECURITY: node_read must only read instance nodes of THIS
       * engine's transport (io->base: the dir: directory or the
       * node:/llm mount prefix) — the old check accepted ANY
       * absolute path, i.e. an arbitrary file read.  ".." is
       * rejected as well: it would escape the prefix. */
      if (node[0] != '/' || path_has_dotdot (node)
          || strncmp (node, io->base, strlen (io->base)) != 0)
        {
          snprintf (res, res_cap,
                    "{\"error\": \"node must be under the instance"
                    " tree\"}");
          return -1;
        }
      {
        int fd = open (node, O_RDONLY);
        ssize_t r;

        if (fd < 0)
          {
            snprintf (res, res_cap, "{\"error\": \"node unreadable\"}");
            return -1;
          }
        r = read (fd, res + 16, res_cap - 17);
        close (fd);
        if (r < 0)
          r = 0;
        res[r + 16] = '\0';
        memmove (res, res + 16, (size_t) r + 1);
        return 0;
      }
    }

  if (strcmp (name, "web_get") == 0)
    {
      /* args: {"url": "http://host/path"} — served by the httpfs
       * translator mounted at /web (read-only, bounded to 60 KiB).
       * No direct network egress from the orchestrator. */
      char url[1024] = "";
      const char *u = strstr (args_json, "\"url\"");

      if (u != NULL)
        {
          u = strchr (u + 5, '"');
          if (u != NULL)
            {
              u++;
              size_t i = 0;

              while (u[i] && u[i] != '"' && i < sizeof url - 1)
                {
                  url[i] = u[i];
                  i++;
                }
              url[i] = '\0';
            }
        }
      if (strncmp (url, "http://", 7) != 0)
        {
          snprintf (res, res_cap,
                    "{\"error\": \"web_get accepts http:// URLs only\"}");
          return -1;
        }
      /* SECURITY: reject ".." — "/web/" + "../../etc/x" would make
       * open(2) escape the /web mount (path traversal). */
      if (path_has_dotdot (url + 7))
        {
          snprintf (res, res_cap,
                    "{\"error\": \"web_get: path traversal refused\"}");
          return -1;
        }
      {
        char path[1200];
        int w = snprintf (path, sizeof path, "/web/%s", url + 7);

        if (w < 0 || (size_t) w >= sizeof path)
          {
            snprintf (res, res_cap, "{\"error\": \"url too long\"}");
            return -1;
          }
        {
          int fd = open (path, O_RDONLY);
          ssize_t r;

          if (fd < 0)
            {
              snprintf (res, res_cap,
                        "{\"error\": \"web_get: %s unreadable\"}", path);
              return -1;
            }
          r = read (fd, res + 64, res_cap - 64 - 16);
          close (fd);
          if (r < 0)
            r = 0;
          {
            /* SECURITY: the header embeds the url (up to 1023
             * bytes), so header + content + closing can exceed
             * RES_CAP — the old code memmove'd BEFORE the bounds
             * check and wrote ~1 KiB past toolres[65536] (ASAN:
             * global-buffer-overflow).  Clamp the content length
             * against a safe header bound BEFORE any copy. */
            size_t hmax = strlen (url) + 80;

            if ((size_t) r > res_cap - 64 - hmax - 3)
              r = (ssize_t) (res_cap - 64 - hmax - 3);
            {
              int h = snprintf (res, res_cap,
                                "{\"ok\": true, \"url\": \"%s\", "
                                "\"bytes\": %zd, \"content\": \"", url, r);

              if (h < 0 || (size_t) h >= res_cap)
                return -1;
              if ((size_t) h + (size_t) r + 3 > res_cap)
                return -1;
              memmove (res + h, res + 64, (size_t) r);
              h += (int) r;
              memcpy (res + h, "\"}", 2);
              res[h + 2] = '\0';
            }
          }
          return 0;
        }
      }
    }

  if (strcmp (name, "node_write") == 0)
    {
      /* args: {"node": "/tmp/gnuai-agent/...", "data": "..."} — the
       * ONLY writable prefix; everything else is a clean refusal. */
      char node[512] = "", data[60000] = "";
      const char *t = strstr (args_json, "\"node\"");

      if (t != NULL)
        {
          t = strchr (t + 6, '"');
          if (t != NULL)
            {
              t++;
              size_t i = 0;

              while (t[i] && t[i] != '"' && i < sizeof node - 1)
                {
                  node[i] = t[i];
                  i++;
                }
              node[i] = '\0';
            }
        }
      t = strstr (args_json, "\"data\"");
      if (t != NULL)
        {
          t = strchr (t + 6, '"');
          if (t != NULL)
            {
              t++;
              size_t i = 0;

              while (t[i] && t[i] != '"' && i < sizeof data - 1)
                {
                  data[i] = t[i];
                  i++;
                }
              data[i] = '\0';
            }
        }
      /* SECURITY: the prefix check alone is NOT enough —
       * "/tmp/gnuai-agent/../x" passes strncmp but open(2) resolves
       * the ".." and writes OUTSIDE the sandbox (verified: arbitrary
       * file write).  Reject any ".." component. */
      if (strncmp (node, "/tmp/gnuai-agent/", 17) != 0
          || path_has_dotdot (node))
        {
          snprintf (res, res_cap,
                    "{\"error\": \"node_write restricted to "
                    "/tmp/gnuai-agent/\"}");
          return -1;
        }
      {
        /* SECURITY: O_NOFOLLOW — a symlink at NODE (even inside
         * /tmp/gnuai-agent/) must never be followed: without it
         * open(2) writes THROUGH the link to an arbitrary target
         * (verified: symlink -> /etc/... escape).  With O_NOFOLLOW
         * the open fails with ELOOP and the tool refuses. */
        int fd = open (node, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
                      0600);

        if (fd < 0)
          {
            snprintf (res, res_cap,
                      "{\"error\": \"node_write: %s not writable\"}", node);
            return -1;
          }
        {
          size_t dl = strlen (data);
          ssize_t w = write (fd, data, dl);

          close (fd);
          if (w < 0 || (size_t) w != dl)
            {
              snprintf (res, res_cap, "{\"error\": \"short write\"}");
              return -1;
            }
        }
        snprintf (res, res_cap, "{\"ok\": true, \"node\": \"%s\", "
                   "\"bytes\": %zu}", node, strlen (data));
        return 0;
      }
    }

  /* run / replay: bounded stubs — no re-entrant scheduling from inside
   * an agent loop; use the top-level commands instead. */
  snprintf (res, res_cap,
            "{\"error\": \"tool %s not available in this sandbox\"}", name);
  return -1;
}

/* Extract the "Agent:" JSON line from a state text: returns a pointer
 * to the first '{' after "Agent:" and its length, or NULL. */
static const char *
agent_section (const char *text, size_t len, size_t *out_len)
{
  const char *p = strstr (text, "Agent:");

  if (p == NULL)
    return NULL;
  p += 6;
  while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
    p++;
  if (*p != '{')
    return NULL;
  const char *end = strchr (p, '\n');

  *out_len = end ? (size_t) (end - p) : strlen (p);
  if (*out_len >= len)
    return NULL;
  return p;
}

/* Read the instance state after a prompt write.  On the real node
 * transport the write is synchronous: the first read is fresh.  In
 * dir: mode the LLM is a plain script (tests/llm-stub.sh) that answers
 * asynchronously, so poll (bounded, ~5 s) until the state text
 * differs from BASELINE; on timeout the last read is returned anyway
 * (identical replies are indistinguishable but still valid).  DEADLINE
 * is the session wall-clock deadline: a single read never polls past
 * it, so the whole session stays inside its total wait cap. */
static long
agent_read_state (struct orc_instio *io, struct orc_inst *inst,
                  const char *baseline, size_t baseline_len,
                  double deadline, char *state, size_t cap)
{
  long len;

  if (io->mode != 1 || baseline == NULL)
    {
      len = orc_inst_read (inst, state, cap);
      if (len >= 0)
        state[len < (long) cap - 1 ? len : (long) cap - 1] = '\0';
      return len;
    }
  for (int tries = 0; tries < AGENT_READ_TRIES; tries++)
    {
      len = orc_inst_read (inst, state, cap);
      if (len < 0)
        return len;
      state[len < (long) cap - 1 ? len : (long) cap - 1] = '\0';
      if ((size_t) len != baseline_len
          || memcmp (state, baseline, baseline_len) != 0)
        return len;
      if (agent_now_s () >= deadline)
        break;              /* session cap reached: stop polling */
      usleep (AGENT_READ_POLL_US);   /* 10 ms, like the REPL busy-wait */
    }
  return len;
}

/* utf8_seq_len — length (2..4) of the valid UTF-8 sequence starting
 * at P, or 0 when P does not start one (invalid lead byte, bad
 * continuation, overlong form, surrogate, > U+10FFFF).  JSON output
 * must be valid UTF-8, so invalid bytes are never echoed raw. */
static int
utf8_seq_len (const unsigned char *p)
{
  unsigned char c = p[0];

  if (c < 0x80)
    return 1;
  if (c >= 0xC2 && c <= 0xDF)
    return (p[1] & 0xC0) == 0x80 ? 2 : 0;
  if (c == 0xE0)
    return (p[1] >= 0xA0 && p[1] <= 0xBF && (p[2] & 0xC0) == 0x80) ? 3 : 0;
  if (c >= 0xE1 && c <= 0xEC)
    return ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) ? 3 : 0;
  if (c == 0xED)                       /* exclude surrogates U+D800..DFFF */
    return (p[1] >= 0x80 && p[1] <= 0x9F && (p[2] & 0xC0) == 0x80) ? 3 : 0;
  if (c >= 0xEE && c <= 0xEF)
    return ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) ? 3 : 0;
  if (c == 0xF0)
    return (p[1] >= 0x90 && p[1] <= 0xBF && (p[2] & 0xC0) == 0x80
            && (p[3] & 0xC0) == 0x80) ? 4 : 0;
  if (c >= 0xF1 && c <= 0xF3)
    return ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80
            && (p[3] & 0xC0) == 0x80) ? 4 : 0;
  if (c == 0xF4)                       /* exclude > U+10FFFF */
    return (p[1] >= 0x80 && p[1] <= 0x8F && (p[2] & 0xC0) == 0x80
            && (p[3] & 0xC0) == 0x80) ? 4 : 0;
  return 0;
}

/* agent_json_escape — IN into OUT as the body of a JSON string,
 * bounded by CAP and always NUL-terminated (same rules as the
 * engine's json_escape; kept local so agent.c stays self-contained).
 * SECURITY: bytes that do not form a valid UTF-8 sequence are
 * replaced by U+FFFD (escaped) — echoing them raw would make the
 * response line invalid UTF-8/JSON. */
static void
agent_json_escape (const char *in, char *out, size_t cap)
{
  size_t n = 0;

  for (const unsigned char *p = (const unsigned char *) in;
       *p != '\0' && n + 7 < cap; p++)
    {
      unsigned char c = *p;

      switch (c)
        {
        case '"':  out[n++] = '\\'; out[n++] = '"';  break;
        case '\\': out[n++] = '\\'; out[n++] = '\\'; break;
        case '\n': out[n++] = '\\'; out[n++] = 'n';  break;
        case '\r': out[n++] = '\\'; out[n++] = 'r';  break;
        case '\t': out[n++] = '\\'; out[n++] = 't';  break;
        default:
          if (c < 0x20)
            n += (size_t) snprintf (out + n, cap - n, "\\u%04x", c);
          else if (c < 0x80)
            out[n++] = (char) c;
          else
            {
              int sl = utf8_seq_len (p);

              if (sl > 0 && n + (size_t) sl + 1 < cap)
                {
                  memcpy (out + n, p, (size_t) sl);
                  n += (size_t) sl;
                  p += sl - 1;
                }
              else
                n += (size_t) snprintf (out + n, cap - n, "\\uFFFD");
            }
          break;
        }
    }
  out[n] = '\0';
}

int
orc_agent_run (struct orc_instio *io, struct orc_storage *st,
               const struct orc_request *req, char *slot, size_t cap)
{
  static char state[ORC_INST_TEXT_MAX];
  static char trace[AGENT_TRACE_MAX];
  static char prompt[AGENT_PROMPT_MAX];
  static char toolres[64 * 1024];
  long long max_turns = req->max_turns > 0 ? req->max_turns
                                           : AGENT_DEFAULT_TURNS;
  int instance = req->agent_instance > 0 ? (int) req->agent_instance : 1;
  int fleet = req->agent_fleet > 0 ? (int) req->agent_fleet : 1;
  long long budget = req->agent_budget > 0 ? req->agent_budget
                                           : ORC_AGENT_DEFAULT_BUDGET;
  long long spent = 0;   /* v3: bytes of LLM I/O + tool results so far */
  int winner_votes = 0;
  long long run_id = 0;
  const char *state_str = "max_turns";
  char answer[1024] = "";
  char raw[4200];
  int turns = 0;
  size_t trace_len = 0;
  double deadline = 0.0;
  struct orc_run_row run_row;

  /* --- contract validation (frozen) --- */
  if (!req->has_goal || req->goal_len < 1 || req->goal_len > 4096)
    return (int) orc_response_invalid (slot, cap, ORC_INVALID_FIELD, "goal");
  if (req->max_turns > AGENT_MAX_TURNS)
    return (int) orc_response_invalid (slot, cap, ORC_INVALID_VALUE,
                                       "max_turns");
  if (req->agent_instance > 64)
    return (int) orc_response_invalid (slot, cap, ORC_INVALID_VALUE,
                                       "instance");
  if (req->agent_fleet > ORC_MAX_INSTANCES)
    return (int) orc_response_invalid (slot, cap, ORC_INVALID_VALUE,
                                       "fleet");
  if (req->agent_budget < 0 || req->agent_budget > ORC_AGENT_MAX_BUDGET)
    return (int) orc_response_invalid (slot, cap, ORC_INVALID_VALUE,
                                       "budget");
  for (int i = 0; i < req->n_tools; i++)
    if (!in_allowlist (req->tools[i]))
      return (int) orc_response_invalid (slot, cap, ORC_INVALID_VALUE,
                                         "tools");

  /* --- persist the session as a run (replayable, crash-safe) --- */
  memset (&run_row, 0, sizeof run_row);
  /* The run row stays replayable: a neutral 1,1 topology over the
   * instance the agent talked to.  The goal and the transcript are
   * archived separately as agent://run-N in training_data. */
  snprintf (raw, sizeof raw,
            "{\"instances\": %d, \"topologies\": [\"1,1\"], "
            "\"input\": [0], \"aggregate\": \"mean\"}",
            instance);
  run_row.descriptor = raw;
  run_row.aggregate_strategy = "mean";
  if (orc_storage_write_run (st, &run_row, &run_id) != ORC_ST_OK)
    return (int) orc_response_invalid (slot, cap, ORC_INVALID_VALUE, "run");
  agent_runs_total++;

  trace[0] = '\0';

  /* DoS cap: total wall-clock wait of the session = the theoretical
   * max_turns * fleet * per-read cap, clamped to a hard 60 s ceiling.
   * On expiry the session stops with state "timeout" and a clean JSON
   * answer instead of polling for hours. */
  {
    double wait_cap = (double) max_turns * (double) fleet
                      * AGENT_PER_READ_CAP_S;

    if (wait_cap > AGENT_HARD_DEADLINE_S)
      wait_cap = AGENT_HARD_DEADLINE_S;
    deadline = agent_now_s () + wait_cap;
  }

  for (turns = 1; turns <= (int) max_turns; turns++)
    {
      const char *aj;
      size_t aj_len;
      char tname[32] = "";
      char targs[ORC_MAX_LINE];
      size_t targs_len = 0;
      struct scanner sc;
      char scratch[ORC_SCRATCH];
      int w;

      if (agent_now_s () >= deadline)
        {
          state_str = "timeout";
          break;
        }

      /* (a) bounded prompt: preamble + goal + compact trace tail */
      w = snprintf (prompt, sizeof prompt,
                    "AGENT goal=\"%s\" turn=%d trace_tail=\"%s\" "
                    "reply with ONE json line: {\"tool\":...,\"args\":...} "
                    "or {\"answer\":\"...\"}",
                    req->goal, turns,
                    trace_len > 512 ? trace + trace_len - 512 : trace);
      if (w < 0 || (size_t) w >= sizeof prompt)
        break;

      /* (b) ONE prompt line on EVERY instance of the fleet /llm1..N,
       * read each state back (dir mode waits for each scripted LLM)
       * and extract each Agent: line */
      {
        static char votes[ORC_MAX_INSTANCES][4097];
        static char baseline[ORC_INST_TEXT_MAX];
        int nvotes = 0;
        int winner = -1;
        int timed_out = 0;

        winner_votes = 0;      /* reset per turn: the vote is per turn */

        for (int fi = 1; fi <= fleet; fi++)
          {
            struct orc_inst finst;
            long flen;
            long blen = -1;

            if (agent_now_s () >= deadline)
              {
                timed_out = 1;
                break;
              }
            if (orc_inst_begin (io, fi, &finst) < 0)
              continue;
            if (io->mode == 1)
              {
                blen = orc_inst_read (&finst, baseline, sizeof baseline);
                if (blen >= 0)
                  baseline[blen < (long) sizeof baseline - 1
                           ? blen : (long) sizeof baseline - 1] = '\0';
              }
            if (orc_inst_write (&finst, prompt) == 0)
              {
                flen = agent_read_state (io, &finst,
                                         blen >= 0 ? baseline : NULL,
                                         blen >= 0 ? (size_t) blen : 0,
                                         deadline, state, sizeof state);
                if (flen >= 0)
                  {
                    size_t faj_len = 0;
                    const char *faj = agent_section (state, (size_t) flen,
                                                     &faj_len);

                    /* v3 budget: LLM I/O of this instance counts */
                    spent += (long long) w + flen;

                    if (faj != NULL && faj_len < sizeof votes[0])
                      {
                        memcpy (votes[nvotes], faj, faj_len);
                        votes[nvotes][faj_len] = '\0';
                        nvotes++;
                      }
                  }
              }
            orc_inst_end (&finst);
          }

        if (timed_out)
          {
            state_str = "timeout";
            break;
          }

        /* (c) majority vote over the Agent: lines — exact match, tie
         * broken by the lowest instance id (deterministic) */
        for (int i = 0; i < nvotes; i++)
          {
            int c = 0;

            for (int j = 0; j < nvotes; j++)
              if (strcmp (votes[i], votes[j]) == 0)
                c++;
            if (c > winner_votes)
              {
                winner_votes = c;
                winner = i;
              }
          }
        if (winner < 0)
          {
            state_str = "error";
            break;
          }
        aj = votes[winner];
        aj_len = strlen (votes[winner]);
      }

      /* v3 budget: stop before running any tool once the LLM I/O alone
       * has exceeded the compute budget */
      if (spent > budget)
        {
          state_str = "budget_exceeded";
          agent_budget_exceeded_total++;
          break;
        }

      /* (d) parse the winning Agent: json line */

      scan_init (&sc, aj, aj_len, scratch, sizeof scratch);
      skip_ws (&sc);
      if (next (&sc) != '{')
        {
          state_str = "error";
          break;
        }
      {
        bool is_answer = false;

        skip_ws (&sc);
        while (peek (&sc) != '}' && peek (&sc) != -1)
          {
            const char *k;
            size_t kl = 0;

            k = parse_string (&sc, &kl);
            if (k == NULL)
              break;
            skip_ws (&sc);
            if (next (&sc) != ':')
              break;
            skip_ws (&sc);
            if (kl == 6 && memcmp (k, "answer", 6) == 0)
              {
                const char *a;
                size_t al = 0;

                a = parse_string (&sc, &al);
                if (a != NULL && al < sizeof answer)
                  {
                    memcpy (answer, a, al);
                    answer[al] = '\0';
                  }
                is_answer = true;
              }
            else if (kl == 4 && memcmp (k, "tool", 4) == 0)
              {
                const char *tv;
                size_t tvl = 0;

                tv = parse_string (&sc, &tvl);
                if (tv != NULL && tvl < sizeof tname)
                  {
                    memcpy (tname, tv, tvl);
                    tname[tvl] = '\0';
                  }
              }
            else if (kl == 4 && memcmp (k, "args", 4) == 0)
              {
                size_t v0, v1;

                if (skip_value (&sc, &v0, &v1) == 0
                    && v1 - v0 < sizeof targs)
                  {
                    memcpy (targs, sc.s + v0, v1 - v0);
                    targs_len = v1 - v0;
                    targs[targs_len] = '\0';
                  }
              }
            else
              {
                size_t v0, v1;

                if (skip_value (&sc, &v0, &v1) < 0)
                  break;
              }
            skip_ws (&sc);
            if (peek (&sc) == ',')
              {
                next (&sc);
                skip_ws (&sc);
              }
          }

        if (is_answer)
          {
            state_str = "done";
            break;
          }
        if (tname[0] == '\0')
          {
            state_str = "error";
            break;
          }
        if (!tool_allowed (tname, req))
          {
            state_str = "error";
            break;
          }

        /* record the turn in the trace BEFORE executing the tool */
        agent_turns_total++;
        w = snprintf (trace + trace_len, sizeof trace - trace_len,
                      "%s{\"turn\": %d, \"tool\": \"%s\"}",
                      trace_len ? "," : "", turns, tname);
        if (w > 0 && trace_len + (size_t) w < sizeof trace)
          trace_len += (size_t) w;

        /* execute the tool, bounded result */
        if (agent_exec_tool (io, st, tname, targs, targs_len,
                             toolres, sizeof toolres) != 0)
          {
            state_str = "error";
            break;
          }

        /* v3 budget: the tool result counts too; stop the session once
         * the budget is exceeded (no further turns) */
        spent += (long long) strlen (toolres);
        if (spent > budget)
          {
            state_str = "budget_exceeded";
            agent_budget_exceeded_total++;
            break;
          }
      }
    }
  if (turns > (int) max_turns)
    turns = (int) max_turns;

  /* --- archive the transcript as agent://run-N (like conversation://) --- */
  {
    struct orc_training_row row;
    char sum[65];
    char content[AGENT_TRACE_MAX + 128];
    long long id = 0;
    char url[64];

    snprintf (url, sizeof url, "agent://run-%lld", run_id);
    snprintf (content, sizeof content, "goal: %s\ntrace: [%s]\nanswer: %s",
              req->goal,
              trace_len > 4096 ? trace + trace_len - 4096 : trace,
              answer);
    orc_sha256_hex (content, strlen (content), sum);
    row.source_url = url;
    row.http_status = 200;
    row.content = content;
    row.checksum = sum;
    (void) orc_storage_write_training (st, &row, &id);
  }

  /* --- response line --- */
  {
    int w;
    size_t off = 0;
    /* SECURITY: goal and answer are free-form strings (the goal comes
     * from the command line, the answer from the LLM state text); both
     * may contain quotes/newlines, so they MUST be JSON-escaped or
     * the response line breaks (multi-line / invalid JSON).  Static:
     * this runs under eng.lock and the engine thread has a small
     * stack on Hurd. */
    static char goal_esc[sizeof req->goal * 6];
    static char answer_esc[1024 * 6];   /* answer is char[1024] */

    agent_json_escape (req->goal, goal_esc, sizeof goal_esc);
    agent_json_escape (answer, answer_esc, sizeof answer_esc);
    w = snprintf (slot + off, cap - off,
                  "{\"run_id\": %lld, \"state\": \"%s\", \"agent\": "
                  "{\"goal\": \"%s\", \"instance\": %d, \"fleet\": %d, "
                  "\"votes\": %d, \"turns\": %d, "
                  "\"budget\": %lld, \"spent\": %lld, "
                  "\"trace\": [%s], \"answer\": \"%s\"}}",
                  run_id, state_str, goal_esc, instance, fleet,
                  winner_votes, turns, budget, spent, trace, answer_esc);
    if (w < 0 || (size_t) w >= cap)
      {
        /* trace too big for the slot: retry with a compact trace */
        w = snprintf (slot, cap,
                      "{\"run_id\": %lld, \"state\": \"%s\", \"agent\": "
                      "{\"goal\": \"%s\", \"instance\": %d, \"fleet\": %d, "
                      "\"votes\": %d, \"turns\": %d, "
                      "\"budget\": %lld, \"spent\": %lld, "
                      "\"answer\": \"%s\"}}",
                      run_id, state_str, goal_esc, instance, fleet,
                      winner_votes, turns, budget, spent, answer_esc);
        if (w < 0 || (size_t) w >= cap)
          return (int) orc_response_invalid (slot, cap, ORC_INVALID_TOOLONG,
                                             "agent");
        return w;
      }
    return w;
  }
}
