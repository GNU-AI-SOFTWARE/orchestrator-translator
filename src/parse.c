/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * contract.c — The frozen command line of /orchestrate (SPEC.md
 * sections 5 and 6).
 *
 * Hand written, allocation free, single pass JSON scanner of the
 * command shapes: a task descriptor (bare or under "run"), or an
 * explicit command ("status", "result").  Only what the contract
 * freezes is accepted; everything else is a readable "invalid"
 * answer with its reason.
 */
#include "contract.h"
/*
 * ---------------------------------------------------------------------
 *  NOTE DU DÉVELOPPEUR (style Delannoy)
 * ---------------------------------------------------------------------
 *  Rôle de ce fichier : l'analyseur syntaxique du contrat JSON de
 *  /orchestrate.  Un seul passage, sans allocation, sur une ligne :
 *  on remplit une struct orc_request, et toute entrée douteuse produit
 *  une réponse "invalid" lisible avec la clé incriminée.
 *
 *  Règles de robustesse (audit) :
 *    - tout entier est parsé par parse_ll() qui SATURÉ à LLONG_MAX :
 *      une chaîne de 30 chiffres ne doit jamais provoquer de
 *      dépassement signé (comportement indéterminé) ;
 *    - les champs numériques sont ensuite validés par plage
 *      (target/min/max/idle_timeout/shards/run_id/...) ;
 *    - aucune copie dans un tampon fixe sans vérification préalable
 *      de la longueur.
 * ---------------------------------------------------------------------
 */
#include "contract.h"
#include "contract_internal.h"
#include "scheme.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

/* Parse a decimal integer field: digits only (optional leading '-'),
 * saturating instead of overflowing on absurdly long digit runs.
 * Returns false (and leaves *out untouched) on a malformed value. */
static bool
parse_ll (const char *s, long long *out)
{
  const char *p = s;
  bool neg = false;
  long long v = 0;

  if (*p == '-')
    {
      neg = true;
      p++;
    }
  if (*p == '\0')
    return false;
  for (; *p; p++)
    {
      if (*p < '0' || *p > '9')
        return false;
      if (v > (LLONG_MAX - 9) / 10)
        v = LLONG_MAX;            /* saturate, never overflow */
      else
        v = v * 10 + (*p - '0');
    }
  *out = neg ? -v : v;
  return true;
}

/* ---------------------------------------------------------------------
 *  orc_parse — one command line to one request.
 * ------------------------------------------------------------------- */

void
orc_parse (const char *line, size_t len,
           char *scratch, size_t scratch_cap,
           struct orc_request *req)
{
  struct scanner sc;
  bool have_command = false;
  bool have_run = false;
  bool have_descriptor_keys = false;
  bool have_url = false;

  memset (req, 0, sizeof *req);
  req->command = ORC_CMD_INVALID;
  req->invalid = ORC_INVALID_LINE;

  sc.s = line;
  sc.pos = 0;
  sc.len = len;
  sc.scratch = scratch;
  sc.scratch_cap = scratch_cap;
  sc.scratch_len = 0;
  sc.err = 0;

  skip_ws (&sc);
  /* Syntaxe Scheme/Lisp (S-expression R7RS) : une ligne qui commence
   * par '(' — ou par '\'' (forme quotée '(commande)) — est lue par le
   * lecteur scheme (mêmes commandes, mêmes mots-clés avec '#:').
   * Retourne 0 si ce n'est pas du scheme. */
  if (peek (&sc) == '(' || peek (&sc) == '\'' || peek (&sc) == '`'
      || (peek (&sc) == '#' && sc.pos + 1 < sc.len && sc.s[sc.pos + 1] == '|'))
    {
      int r = orc_parse_scheme (line, len, scratch, scratch_cap, req);
      if (r != 0)
        return;                     /* 1 = parsé, -1 = invalid rempli */
    }

  skip_ws (&sc);
  if (peek (&sc) != '{')
    return;
  sc.pos++;

  skip_ws (&sc);
  if (peek (&sc) == '}')
    {
      sc.pos++;
      skip_ws (&sc);
      if (sc.pos == sc.len)
        req->invalid = ORC_INVALID_FIELD;   /* empty is not a command */
      else
        req->invalid = ORC_INVALID_LINE;
      set_detail (req, "run");
      return;
    }

  for (;;)
    {
      const char *key;
      size_t keylen = 0;
      char keybuf[32];

      skip_ws (&sc);
      key = parse_string (&sc, &keylen);
      if (key == NULL)
        {
          req->invalid = ORC_INVALID_JSON;
          return;
        }
      if (keylen >= sizeof keybuf)
        {
          req->invalid = ORC_INVALID_KEY;
          set_detail (req, key);
          return;
        }
      memcpy (keybuf, key, keylen);
      keybuf[keylen] = '\0';

      skip_ws (&sc);
      if (next (&sc) != ':')
        {
          req->invalid = ORC_INVALID_JSON;
          return;
        }
      skip_ws (&sc);

      if (strcmp (keybuf, "run") == 0)
        {
          if (parse_descriptor (&sc, req) < 0)
            {
              if (req->invalid == ORC_INVALID_LINE)
                req->invalid = ORC_INVALID_JSON;
              return;
            }
          have_run = true;
        }
      else if (strcmp (keybuf, "command") == 0)
        {
          const char *c;
          size_t clen = 0;

          c = parse_string (&sc, &clen);
          if (c == NULL)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          if (strcmp (c, "status") == 0)
            req->command = ORC_CMD_STATUS;
          else if (strcmp (c, "result") == 0)
            req->command = ORC_CMD_RESULT;
          else if (strcmp (c, "fetch") == 0)
            req->command = ORC_CMD_FETCH;
          else if (strcmp (c, "fetch_run") == 0)
            {
              req->command = ORC_CMD_FETCH_RUN;
              req->input_optional = true;   /* input comes from the URL */
            }
          else if (strcmp (c, "replay") == 0)
            req->command = ORC_CMD_REPLAY;
          else if (strcmp (c, "history") == 0)
            req->command = ORC_CMD_HISTORY;
          else if (strcmp (c, "watch") == 0)
            req->command = ORC_CMD_WATCH;
          else if (strcmp (c, "autolearn") == 0)
            req->command = ORC_CMD_AUTOLEARN;
          else if (strcmp (c, "conversation") == 0)
            req->command = ORC_CMD_CONVERSATION;
          else if (strcmp (c, "shard") == 0)
            req->command = ORC_CMD_SHARD;
          else if (strcmp (c, "metrics") == 0)
            req->command = ORC_CMD_METRICS;
          else if (strcmp (c, "agent") == 0)
            req->command = ORC_CMD_AGENT;
          else if (strcmp (c, "queue") == 0)
            req->command = ORC_CMD_QUEUE;
          else if (strcmp (c, "cancel") == 0)
            req->command = ORC_CMD_CANCEL;
          else if (strcmp (c, "scale") == 0)
            req->command = ORC_CMD_SCALE;
          else if (strcmp (c, "autoscale") == 0)
            req->command = ORC_CMD_AUTOSCALE;
          else if (strcmp (c, "canary") == 0)
            req->command = ORC_CMD_CANARY;
          else if (strcmp (c, "spec") == 0)
            req->command = ORC_CMD_SPEC;
          else if (strcmp (c, "agents") == 0)
            req->command = ORC_CMD_AGENTS;
          else
            {
              req->invalid = ORC_INVALID_VALUE;
              set_detail (req, "command");
              return;
            }
          have_command = true;
        }
      else if (strcmp (keybuf, "url") == 0)
        {
          const char *u;
          size_t ulen = 0;

          u = parse_string (&sc, &ulen);
          if (u == NULL)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          if (ulen >= sizeof req->url)
            {
              req->invalid = ORC_INVALID_TOOLONG;
              set_detail (req, "url");
              return;
            }
          memcpy (req->url, u, ulen);
          req->url[ulen] = '\0';
          have_url = true;
        }
      else if (strcmp (keybuf, "enabled") == 0)
        {
          /* autolearn: {"command": "autolearn", "enabled": true} */
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          if (v1 - v0 == 4 && memcmp (sc.s + v0, "true", 4) == 0)
            req->autolearn_enabled = true;
          else if (v1 - v0 == 5 && memcmp (sc.s + v0, "false", 5) == 0)
            req->autolearn_enabled = false;
          else
            {
              req->invalid = ORC_INVALID_TYPE;
              set_detail (req, "enabled");
              return;
            }
          req->autolearn_set = true;
          req->autoscale_set = true;   /* same key for autoscale (4.3) */
          req->autoscale_enabled = req->autolearn_enabled;
        }
      else if (strcmp (keybuf, "threshold") == 0)
        {
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          {
            char numbuf[64];

            if (v1 - v0 >= sizeof numbuf)
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "threshold");
                return;
              }
            memcpy (numbuf, sc.s + v0, v1 - v0);
            numbuf[v1 - v0] = '\0';
            req->threshold = strtod (numbuf, NULL);
          }
          if (!(req->threshold >= 0.0 && req->threshold <= 1.0))
            {
              req->invalid = ORC_INVALID_VALUE;
              set_detail (req, "threshold");
              return;
            }
          req->has_threshold = true;
        }
      else if (strcmp (keybuf, "target") == 0
               || strcmp (keybuf, "min") == 0
               || strcmp (keybuf, "max") == 0
               || strcmp (keybuf, "idle_timeout") == 0)
        {
          /* phase 4.3: integer fields of scale/autoscale */
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          {
            char numbuf[24];

            if (v1 - v0 >= sizeof numbuf)
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, keybuf);
                return;
              }
            memcpy (numbuf, sc.s + v0, v1 - v0);
            numbuf[v1 - v0] = '\0';
            {
              long long v = 0;

              if (!parse_ll (numbuf, &v))
                {
                  req->invalid = ORC_INVALID_TYPE;
                  set_detail (req, keybuf);
                  return;
                }
              if (strcmp (keybuf, "target") == 0)
                {
                  req->scale_target = v;
                  req->has_target = true;
                }
              else if (strcmp (keybuf, "min") == 0)
                {
                  req->min_online = v;
                  req->has_min = true;
                }
              else if (strcmp (keybuf, "max") == 0)
                {
                  req->max_online = v;
                  req->has_max = true;
                }
              else
                {
                  req->idle_timeout = v;
                  req->has_idle = true;
                }
              req->autoscale_set = true;
              if (strcmp (keybuf, "target") != 0)
                req->autoscale_set = true;
            }
          }
          if (strcmp (keybuf, "target") == 0
              && (req->scale_target < 1
                  || req->scale_target > ORC_MAX_INSTANCES))
            {
              req->command = ORC_CMD_INVALID;
              req->invalid = ORC_INVALID_VALUE;
              set_detail (req, "target");
              return;
            }
          /* the other autoscale fields must stay inside their usable
           * ranges; an out-of-range value is rejected, not clamped */
          if (strcmp (keybuf, "min") == 0
              && (req->min_online < 0
                  || req->min_online > ORC_MAX_INSTANCES))
            {
              req->command = ORC_CMD_INVALID;
              req->invalid = ORC_INVALID_VALUE;
              set_detail (req, "min");
              return;
            }
          if (strcmp (keybuf, "max") == 0
              && (req->max_online < 1
                  || req->max_online > ORC_MAX_INSTANCES))
            {
              req->command = ORC_CMD_INVALID;
              req->invalid = ORC_INVALID_VALUE;
              set_detail (req, "max");
              return;
            }
          if (strcmp (keybuf, "idle_timeout") == 0
              && (req->idle_timeout < 0
                  || req->idle_timeout > 31536000LL))   /* 1 year, s */
            {
              req->command = ORC_CMD_INVALID;
              req->invalid = ORC_INVALID_VALUE;
              set_detail (req, "idle_timeout");
              return;
            }
        }
      else if (strcmp (keybuf, "previous") == 0)
        {
          /* canary (4.4): {"command": "canary", "previous": "/path.nn"} */
          const char *m;
          size_t mlen = 0;

          m = parse_string (&sc, &mlen);
          if (m == NULL)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          if (mlen >= sizeof req->previous)
            {
              req->invalid = ORC_INVALID_TOOLONG;
              set_detail (req, "previous");
              return;
            }
          memcpy (req->previous, m, mlen);
          req->previous[mlen] = '\0';
          req->has_previous = true;
        }
      else if (strcmp (keybuf, "model") == 0)
        {
          /* shard: {"command": "shard", "model": "/path/model.nn", ...} */
          const char *m;
          size_t mlen = 0;

          m = parse_string (&sc, &mlen);
          if (m == NULL)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          if (mlen >= sizeof req->model)
            {
              req->invalid = ORC_INVALID_TOOLONG;
              set_detail (req, "model");
              return;
            }
          memcpy (req->model, m, mlen);
          req->model[mlen] = '\0';
          req->has_model = true;
        }
      else if (strcmp (keybuf, "shards") == 0)
        {
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          {
            char numbuf[24];

            if (v1 - v0 >= sizeof numbuf)
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "shards");
                return;
              }
            memcpy (numbuf, sc.s + v0, v1 - v0);
            numbuf[v1 - v0] = '\0';
            if (!parse_ll (numbuf, &req->shards))
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "shards");
                return;
              }
          }
          req->has_shards = true;
        }
      else if (strcmp (keybuf, "goal") == 0)
        {
          /* agent: {"command": "agent", "goal": "..."} (1..4096 chars) */
          const char *g;
          size_t glen = 0;

          g = parse_string (&sc, &glen);
          if (g == NULL)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          if (glen >= sizeof req->goal)
            {
              req->invalid = ORC_INVALID_TOOLONG;
              set_detail (req, "goal");
              return;
            }
          memcpy (req->goal, g, glen);
          req->goal[glen] = '\0';
          req->goal_len = glen;
          req->has_goal = true;
        }
      else if (strcmp (keybuf, "tools") == 0)
        {
          /* agent: "tools": ["db_insert", "status", ...] */
          if (peek (&sc) != '[')
            {
              req->invalid = ORC_INVALID_TYPE;
              set_detail (req, "tools");
              return;
            }
          next (&sc);
          skip_ws (&sc);
          while (peek (&sc) != ']')
            {
              const char *t;
              size_t tl = 0;

              t = parse_string (&sc, &tl);
              if (t == NULL)
                {
                  req->invalid = ORC_INVALID_JSON;
                  return;
                }
              if (req->n_tools < 16 && tl < 32)
                {
                  memcpy (req->tools[req->n_tools], t, tl);
                  req->tools[req->n_tools][tl] = '\0';
                  req->n_tools++;
                }
              skip_ws (&sc);
              if (peek (&sc) == ',')
                {
                  next (&sc);
                  skip_ws (&sc);
                }
              else if (peek (&sc) != ']')
                {
                  req->invalid = ORC_INVALID_JSON;
                  return;
                }
            }
          next (&sc);                     /* consume ']' */
          req->tools_set = true;
        }
      else if (strcmp (keybuf, "max_turns") == 0)
        {
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          {
            char numbuf[24];

            if (v1 - v0 >= sizeof numbuf)
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "max_turns");
                return;
              }
            memcpy (numbuf, sc.s + v0, v1 - v0);
            numbuf[v1 - v0] = '\0';
            if (!parse_ll (numbuf, &req->max_turns))
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "max_turns");
                return;
              }
          }
        }
      else if (strcmp (keybuf, "instance") == 0)
        {
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          {
            char numbuf[24];

            if (v1 - v0 >= sizeof numbuf)
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "instance");
                return;
              }
            memcpy (numbuf, sc.s + v0, v1 - v0);
            numbuf[v1 - v0] = '\0';
            if (!parse_ll (numbuf, &req->agent_instance))
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "agent_instance");
                return;
              }
          }
        }
      else if (strcmp (keybuf, "fleet") == 0)
        {
          /* agent v2: "fleet": N — vote over /llm1..N (1..64) */
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          {
            char numbuf[24];

            if (v1 - v0 >= sizeof numbuf)
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "fleet");
                return;
              }
            memcpy (numbuf, sc.s + v0, v1 - v0);
            numbuf[v1 - v0] = '\0';
            if (!parse_ll (numbuf, &req->agent_fleet))
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "agent_fleet");
                return;
              }
          }
        }
      else if (strcmp (keybuf, "budget") == 0)
        {
          /* agent v3 (4.5): "budget": N — compute budget in bytes */
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          {
            char numbuf[24];

            if (v1 - v0 >= sizeof numbuf)
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "budget");
                return;
              }
            memcpy (numbuf, sc.s + v0, v1 - v0);
            numbuf[v1 - v0] = '\0';
            if (!parse_ll (numbuf, &req->agent_budget))
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "agent_budget");
                return;
              }
          }
        }
      else if (strcmp (keybuf, "rounds") == 0)
        {
          /* conversation: {"command": "conversation", "rounds": N, ...} */
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          {
            char numbuf[24];

            if (v1 - v0 >= sizeof numbuf)
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "rounds");
                return;
              }
            memcpy (numbuf, sc.s + v0, v1 - v0);
            numbuf[v1 - v0] = '\0';
            if (!parse_ll (numbuf, &req->rounds))
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "rounds");
                return;
              }
          }
          if (req->rounds < 1 || req->rounds > 64)
            {
              req->invalid = ORC_INVALID_VALUE;
              set_detail (req, "rounds");
              return;
            }
        }
      else if (strcmp (keybuf, "run_id") == 0)
        {
          size_t v0, v1;

          if (skip_value (&sc, &v0, &v1) < 0)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          {
            char numbuf[24];

            if (v1 - v0 >= sizeof numbuf)
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "run_id");
                return;
              }
            memcpy (numbuf, sc.s + v0, v1 - v0);
            numbuf[v1 - v0] = '\0';
            if (!parse_ll (numbuf, &req->run_id))
              {
                req->invalid = ORC_INVALID_TYPE;
                set_detail (req, "run_id");
                return;
              }
          }
        }
      else if (strcmp (keybuf, "name") == 0)
        {
          /* spec: {"command": "spec", "name": "lisp"} — the name may
           * be validated only once the command is known (key order
           * is free), so just store it here. */
          const char *v;
          size_t vlen = 0;

          v = parse_string (&sc, &vlen);
          if (v == NULL)
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          if (vlen == 0 || vlen >= sizeof req->spec_name)
            {
              req->invalid = ORC_INVALID_VALUE;
              set_detail (req, "name");
              return;
            }
          memcpy (req->spec_name, v, vlen);
          req->spec_name[vlen] = '\0';
          req->has_spec_name = true;
        }
      else if (strcmp (keybuf, "instances") == 0
               || strcmp (keybuf, "topologies") == 0
               || strcmp (keybuf, "input") == 0
               || strcmp (keybuf, "aggregate") == 0
               || strcmp (keybuf, "priority") == 0)
        {
          /* A bare descriptor: rewind onto the key and parse the
           * whole object as the descriptor.  Mixed with an
           * explicit "run" it is not a command shape. */
          if (have_run)
            {
              req->invalid = ORC_INVALID_KEY;
              set_detail (req, keybuf);
              return;
            }
          while (sc.pos > 0 && sc.s[sc.pos] != '{')
            sc.pos--;
          if (sc.s[sc.pos] != '{')
            {
              req->invalid = ORC_INVALID_JSON;
              return;
            }
          if (parse_descriptor (&sc, req) < 0)
            {
              if (req->invalid == ORC_INVALID_LINE)
                req->invalid = ORC_INVALID_JSON;
              return;
            }
          have_descriptor_keys = true;
          /* A bare descriptor IS the whole top-level object: it
           * was consumed entirely, the command is complete. */
          break;
        }
      else
        {
          req->invalid = ORC_INVALID_KEY;
          set_detail (req, keybuf);
          return;
        }

      skip_ws (&sc);
      {
        int c = next (&sc);

        if (c == ',')
          continue;
        if (c == '}')
          break;
        req->invalid = ORC_INVALID_JSON;
        return;
      }
    }

  skip_ws (&sc);
  if (sc.pos != sc.len)
    {
      req->invalid = ORC_INVALID_LINE;
      return;
    }

  if (have_run || have_descriptor_keys)
    {
      if (have_command)
        {
          /* fetch_run pairs a command with a nested run (the input
           * is fetched, not given); conversation likewise carries
           * its descriptor in a nested "run". */
          if ((req->command == ORC_CMD_FETCH_RUN && have_run && have_url)
              || (req->command == ORC_CMD_CONVERSATION && have_run)
              || (req->command == ORC_CMD_SHARD && have_run)
              || (req->command == ORC_CMD_CANARY && have_run && req->has_model))
            return;
          /* name the missing piece for canary: a probe run without
           * a model is a missing "model" field */
          if (req->command == ORC_CMD_CANARY && have_run)
            {
              req->command = ORC_CMD_INVALID;
              req->invalid = ORC_INVALID_FIELD;
              set_detail (req, "model");
              return;
            }
          req->command = ORC_CMD_INVALID;
          req->invalid = ORC_INVALID_KEY;
          set_detail (req, "command");
          return;
        }
      req->command = ORC_CMD_RUN;
      return;
    }
  if (have_command)
    {
      /* fetch needs its url; fetch_run without a run is a fetch. */
      if (req->command == ORC_CMD_FETCH && !have_url)
        {
          req->invalid = ORC_INVALID_FIELD;
          set_detail (req, "url");
          return;
        }
      if (req->command == ORC_CMD_FETCH_RUN)
        {
          if (!have_url)
            {
              req->invalid = ORC_INVALID_FIELD;
              set_detail (req, "url");
              return;
            }
          req->command = ORC_CMD_FETCH;     /* no run: plain fetch */
        }
      if ((req->command == ORC_CMD_REPLAY || req->command == ORC_CMD_CANCEL)
          && req->run_id <= 0)
        {
          req->command = ORC_CMD_INVALID;
          req->invalid = ORC_INVALID_FIELD;
          set_detail (req, "run_id");
          return;
        }
      if (req->command == ORC_CMD_SCALE && !req->has_target)
        {
          req->command = ORC_CMD_INVALID;
          req->invalid = ORC_INVALID_FIELD;
          set_detail (req, "target");
          return;
        }
      if (req->command == ORC_CMD_AUTOSCALE && !req->autoscale_set)
        {
          req->command = ORC_CMD_INVALID;
          req->invalid = ORC_INVALID_FIELD;
          set_detail (req, "autoscale");
          return;
        }
      if (req->command == ORC_CMD_CANARY && (!have_run || !req->has_model))
        {
          req->command = ORC_CMD_INVALID;
          req->invalid = ORC_INVALID_FIELD;
          set_detail (req, req->has_model ? "run" : "model");
          return;
        }
      if (req->command == ORC_CMD_SPEC)
        {
          if (!req->has_spec_name)
            {
              req->command = ORC_CMD_INVALID;
              req->invalid = ORC_INVALID_FIELD;
              set_detail (req, "name");
              return;
            }
        }
      else if (req->has_spec_name)
        {
          /* "name" is only meaningful for the spec command. */
          req->command = ORC_CMD_INVALID;
          req->invalid = ORC_INVALID_KEY;
          set_detail (req, "name");
          return;
        }
      return;                       /* STATUS/RESULT/FETCH/REPLAY/HISTORY */
    }

  req->invalid = ORC_INVALID_FIELD;
  set_detail (req, "run");
}
