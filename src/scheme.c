/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * scheme.c — /orchestrate command reader in Scheme syntax (R7RS).
 *
 * A line starting with '(' is an S-expression:
 *   (status)  (result)  (history)  (watch)  (metrics)  (queue)
 *   (spec "lisp")            or  (spec #:name "lisp")
 *   (fetch "https://…")      or  (fetch #:url "…")
 *   (replay 1)               or  (replay #:run_id 1)
 *   (run #:instances 1 #:topologies ("2,4,1") #:input (0.5 0.3)
 *        #:aggregate mean)
 *   (autolearn #:enabled #t #:threshold 0.9)
 *   (agent #:goal "…" #:tools (status metrics) #:max-turns 8)
 *
 * Same commands, same keywords as JSON (prefixed '#:' like R7RS
 * keywords), same bounds: a violation stays a readable "invalid"
 * response, never a crash.  No allocation: decoded strings and
 * symbols go into the arena provided by the caller.
 */

#include "scheme.h"
#include "contract_internal.h"

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

struct ssc
  {
    const char *s;
    size_t pos, len;
    char *arena;
    size_t cap, used;
    int depth;                  /* SECURITY: recursion depth of s_value
                                 * (only (quote v) recurses); a 64 KiB
                                 * line of nested (quote ...) must not
                                 * exhaust a small Hurd thread stack */
  };

static void
s_skip_ws (struct ssc *sc)
{
  for (;;)
    {
      while (sc->pos < sc->len)
        {
          char c = sc->s[sc->pos];
          if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            sc->pos++;
          else if (c == ';')                    /* line comment */
            {
              while (sc->pos < sc->len && sc->s[sc->pos] != '\n')
                sc->pos++;
            }
          else if (c == '#' && sc->pos + 1 < sc->len
                   && sc->s[sc->pos + 1] == '|')
            break;                              /* block #| ... |# */
          else
            return;
        }
      /* block comment #| ... |#, nestable (Common Lisp) */
      if (sc->pos + 1 < sc->len && sc->s[sc->pos] == '#'
          && sc->s[sc->pos + 1] == '|')
        {
          int depth = 1;

          sc->pos += 2;
          while (sc->pos < sc->len && depth > 0)
            {
              if (sc->s[sc->pos] == '#' && sc->pos + 1 < sc->len
                  && sc->s[sc->pos + 1] == '|')
                { depth++; sc->pos += 2; }
              else if (sc->s[sc->pos] == '|' && sc->pos + 1 < sc->len
                       && sc->s[sc->pos + 1] == '#')
                { depth--; sc->pos += 2; }
              else
                sc->pos++;
            }
          continue;
        }
      return;
    }
}

static char
s_peek (struct ssc *sc)
{
  return sc->pos < sc->len ? sc->s[sc->pos] : '\0';
}

static char
s_next (struct ssc *sc)
{
  return sc->pos < sc->len ? sc->s[sc->pos++] : '\0';
}

static const char *
s_arena (struct ssc *sc, const char *p, size_t len)
{
  char *out;

  if (len + 1 > sc->cap - sc->used)
    return NULL;
  out = sc->arena + sc->used;
  memcpy (out, p, len);
  out[len] = '\0';
  sc->used += len + 1;
  return out;
}

/* String "…" decoded into the arena. */
static const char *
s_string (struct ssc *sc)
{
  char *buf;
  size_t n = 0;

  if (s_next (sc) != '"')
    return NULL;
  if (sc->used >= sc->cap)
    return NULL;
  buf = sc->arena + sc->used;
  while (sc->pos < sc->len)
    {
      char c = sc->s[sc->pos++];
      if (c == '"')
        {
          buf[n] = '\0';
          sc->used += n + 1;
          return buf;
        }
      if (c == '\\' && sc->pos < sc->len)
        {
          char e = sc->s[sc->pos++];
          switch (e)
            {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case '\\': c = '\\'; break;
            case '"': c = '"'; break;
            default: return NULL;
            }
        }
      if (n + 2 > sc->cap - sc->used)
        return NULL;
      buf[n++] = c;
    }
  return NULL;
}

/* Symbol or keyword (#:name), copied into the arena. */
static const char *
s_symbol (struct ssc *sc)
{
  size_t start = sc->pos;

  while (sc->pos < sc->len)
    {
      char c = sc->s[sc->pos];
      if (isspace ((unsigned char) c) || c == '(' || c == ')'
          || c == '"' || c == ';')
        break;
      sc->pos++;
    }
  if (sc->pos == start)
    return NULL;
  return s_arena (sc, sc->s + start, sc->pos - start);
}

enum sval_kind { SVAL_NONE, SVAL_STR, SVAL_SYM, SVAL_NUM, SVAL_BOOL,
                 SVAL_LIST, SVAL_KEYWORD, SVAL_END };

struct sval
  {
    enum sval_kind kind;
    const char *str;      /* STR / SYM / KEYWORD (arena, NUL) */
    double num;
    int boolean;
  };

static struct sval
s_none (void)
{
  struct sval v;
  v.kind = SVAL_NONE; v.str = NULL; v.num = 0; v.boolean = 0;
  return v;
}

/* Parse a value; SVAL_LIST leaves the scanner ON the '(' (the caller
 * iterates with s_list_next), SVAL_END = list ')' consumed. */
static struct sval
s_value (struct ssc *sc)
{
  struct sval v = s_none ();
  char c;

  s_skip_ws (sc);
  c = s_peek (sc);
  if (c == '\0')
    return v;
  /* Reader-macro prefixes that evaluate to the next value —
   * 'x (quote), `x (backquote), ,x ,@x (unquote), #'x (function) —
   * are consumed ITERATIVELY, not by recursion, so that a max-length
   * (64 KiB) line full of prefixes cannot exhaust the stack, even on
   * a thread with a small stack (GNU/Hurd). */
  for (;;)
    {
      if (c == '\'' || c == '`' || c == ',')
        {
          sc->pos++;
          if (c == ',' && s_peek (sc) == '@')
            sc->pos++;                            /* ,@ */
          s_skip_ws (sc);
          c = s_peek (sc);
          continue;
        }
      if (c == '#' && sc->pos + 1 < sc->len && sc->s[sc->pos + 1] == '\'')
        {
          sc->pos += 2;                           /* #'f = (function f) */
          s_skip_ws (sc);
          c = s_peek (sc);
          continue;
        }
      break;
    }
  if (c == '#')
    {
          if (sc->pos + 1 >= sc->len)
            return v;
          char n = sc->s[sc->pos + 1];
          /* #'f was already consumed by the prefix loop above */
          if (n == '(')                           /* #(...) vector -> list */
            {
              sc->pos++;
              v.kind = SVAL_LIST;
              return v;
            }
          if (n == '\\')                         /* #\a character */
            {
              sc->pos += 2;
              {
                size_t start = sc->pos;
                while (sc->pos < sc->len && !isspace ((unsigned char) sc->s[sc->pos])
                       && sc->s[sc->pos] != '(' && sc->s[sc->pos] != ')'
                       && sc->s[sc->pos] != '"' && sc->s[sc->pos] != ';')
                  sc->pos++;
                if (sc->pos == start && sc->pos < sc->len)
                  sc->pos++;                      /* a single character */
                {
                  const char *nm = s_arena (sc, sc->s + start, sc->pos - start);
                  if (nm == NULL)
                    return v;
                  v.kind = SVAL_SYM; v.str = nm;
                  return v;
                }
              }
            }
          if (n == 'x' || n == 'X' || n == 'b' || n == 'B'
              || n == 'o' || n == 'O')
            {
              /* #x1F #b101 #o17 : integer in base 2/8/16 (Common Lisp) */
              int base = (n == 'x' || n == 'X') ? 16 : (n == 'b' || n == 'B') ? 2 : 8;
              size_t start;

              sc->pos += 2;
              start = sc->pos;
              while (sc->pos < sc->len && !isspace ((unsigned char) sc->s[sc->pos])
                     && sc->s[sc->pos] != '(' && sc->s[sc->pos] != ')'
                     && sc->s[sc->pos] != '"' && sc->s[sc->pos] != ';')
                sc->pos++;
              if (sc->pos > start)
                {
                  const char *tok = s_arena (sc, sc->s + start, sc->pos - start);
                  char *e;
                  long long n2;

                  if (tok == NULL)
                    return v;
                  n2 = strtoll (tok, &e, base);
                  if (e != tok && *e == '\0')
                    {
                      v.kind = SVAL_NUM; v.num = (double) n2;
                      return v;
                    }
                }
              return v;
            }
          if (n == 'c' || n == 'C')
            {
              /* #c(1 2) complex: read and cleanly rejected */
              return v;
            }
          if (n == 't' || n == 'f')
            {
              sc->pos += 2;
              v.kind = SVAL_BOOL;
              v.boolean = (n == 't');
              return v;
            }
          if (n == ':')
            {
              /* Common Lisp keyword :name (in addition to R7RS #:name) */
              sc->pos += 2;
              {
                const char *k = s_symbol (sc);
                if (k == NULL)
                  return v;
                v.kind = SVAL_KEYWORD; v.str = k;
                return v;
              }
            }
          return v;                               /* #other: rejected */
    }
  if (c == ')')
    {
      sc->pos++;
      v.kind = SVAL_END;
      return v;
    }
  if (c == '"')
    {
      const char *st = s_string (sc);
      if (st == NULL)
        return v;
      v.kind = SVAL_STR; v.str = st;
      return v;
    }
  if (c == '|')
    {
      /* symbol with spaces |symbol| (Common Lisp) */
      const char *sym;

      sc->pos++;
      {
        size_t start = sc->pos;

        while (sc->pos < sc->len && sc->s[sc->pos] != '|')
          sc->pos++;
        if (sc->pos >= sc->len)
          return v;
        sym = s_arena (sc, sc->s + start, sc->pos - start);
        sc->pos++;                                /* '|' final */
        if (sym == NULL)
          return v;
        v.kind = SVAL_SYM; v.str = sym;
        return v;
      }
    }
  if (c == ':')
    {
      /* CL keyword :name */
      sc->pos++;
      {
        const char *k = s_symbol (sc);
        if (k == NULL)
          return v;
        v.kind = SVAL_KEYWORD; v.str = k;
        return v;
      }
    }
  if (c == '(')
    {
      /* (quote v) as a value: evaluates to v */
      size_t save = sc->pos;
      const char *q;

      sc->pos++;
      s_skip_ws (sc);
      q = s_symbol (sc);
      if (q != NULL && strcmp (q, "quote") == 0)
        {
          struct sval inner;

          /* SECURITY: cap the recursion — (quote (quote (quote …)))
           * nests one s_value frame per level and a max-length line
           * holds thousands of them. */
          if (sc->depth >= 128)
            return v;                   /* too deep: reject cleanly */
          sc->depth++;
          inner = s_value (sc);
          sc->depth--;

          s_skip_ws (sc);
          if (s_next (sc) != ')')
            {
              v.kind = SVAL_NONE;
              return v;
            }
          return inner;
        }
      sc->pos = save;
      v.kind = SVAL_LIST;
      return v;
    }
  /* nombre ou symbole */
  {
    size_t start = sc->pos;
    const char *tok;
    char *end;
    double d;

    while (sc->pos < sc->len)
      {
        char ch = sc->s[sc->pos];
        if (isspace ((unsigned char) ch) || ch == '(' || ch == ')'
            || ch == '"' || ch == ';' || ch == '\'' || ch == '`' || ch == ','
            || ch == '|')
          break;
        sc->pos++;
      }
    if (sc->pos == start)
      return v;
    tok = s_arena (sc, sc->s + start, sc->pos - start);
    if (tok == NULL)
      return v;
    /* CL decimal exponent 'd'/'D' -> 'e' for strtod — but ONLY when
     * the token really is a number in d-exponent form: the rewrite is
     * applied tentatively and kept only when the mutated token parses
     * fully as a number AND the original did not (so hex literals
     * like 0x1d5 keep their strtod value).  A plain symbol such as
     * "9d" must stay a symbol — never mutate it. */
    {
      char *dp = strchr (tok, 'd');
      char *dP = strchr (tok, 'D');
      char *p = dp ? dp : dP;
      bool num_start = tok[0] == '+' || tok[0] == '-' || tok[0] == '.'
                       || isdigit ((unsigned char) tok[0]);

      if (p != NULL && num_start)
        {
          char saved = *p;

          d = strtod (tok, &end);
          if (end == tok || *end != '\0')
            {
              /* not already a plain number: try the d->e form */
              *(char *) p = 'e';
              d = strtod (tok, &end);
              if (end != tok && *end == '\0')
                {
                  v.kind = SVAL_NUM; v.num = d;
                  return v;
                }
              *p = saved;               /* not a d-exponent number */
            }
        }
    }
    d = strtod (tok, &end);
    if (end != tok && *end == '\0')
      {
        v.kind = SVAL_NUM; v.num = d;
        return v;
      }
    /* rational a/b (e.g. 1/6): accepted as decimal */
    {
      const char *slash = strchr (tok, '/');
      if (slash != NULL && slash != tok)
        {
          char *e1, *e2;
          double a = strtod (tok, &e1);
          double b = strtod (slash + 1, &e2);
          if (e1 == slash && *e2 == '\0' && b != 0)
            {
              v.kind = SVAL_NUM; v.num = a / b;
              return v;
            }
        }
    }
    /* Lisp booleans: t and nil */
    if (strcmp (tok, "t") == 0)
      {
        v.kind = SVAL_BOOL; v.boolean = 1;
        return v;
      }
    if (strcmp (tok, "nil") == 0)
      {
        v.kind = SVAL_BOOL; v.boolean = 0;
        return v;
      }
    v.kind = SVAL_SYM; v.str = tok;
    return v;
  }
}

/* Iterate an open list: next value, SVAL_END on ')'. */
static struct sval
s_list_next (struct ssc *sc)
{
  s_skip_ws (sc);
  if (s_peek (sc) == ')')
    {
      sc->pos++;
      return (struct sval) { SVAL_END, NULL, 0, 0 };
    }
  return s_value (sc);
}

static void
s_fail (struct orc_request *req, enum orc_invalid why, const char *detail)
{
  req->command = ORC_CMD_INVALID;
  req->invalid = why;
  set_detail (req, detail);
}

static bool
s_num_int (struct sval v, long long *out)
{
  /* Range-check BEFORE the cast: (long long) on a double outside
   * [-2^63, 2^63-1] (e.g. 1e300) is undefined behavior (UBSan:
   * float-cast-overflow).  9.2e18 stays strictly inside the range. */
  if (v.kind != SVAL_NUM || !isfinite (v.num)
      || fabs (v.num) >= 9.2e18
      || v.num != (double) (long long) v.num)
    return false;
  *out = (long long) v.num;
  return true;
}

/* ---- field filling ---------------------------------------------------- */

struct sdesc_flags { bool instances, topologies, input, aggregate; };

static int
s_field_desc (struct orc_request *req, const char *key, struct sval v,
              struct ssc *sc, struct sdesc_flags *f)
{
  struct orc_descriptor *d = &req->desc;

  if (strcmp (key, "instances") == 0)
    {
      long long n;
      if (!s_num_int (v, &n) || n < 1 || n > ORC_MAX_INSTANCES)
        { s_fail (req, ORC_INVALID_VALUE, "instances"); return -1; }
      d->instances = (int) n;
      f->instances = true;
    }
  else if (strcmp (key, "topologies") == 0)
    {
      if (v.kind == SVAL_STR || v.kind == SVAL_SYM)
        {
          if (strcmp (v.str, "auto") == 0)
            d->auto_topologies = true;
          else if (d->n_topologies >= ORC_MAX_TOPOLOGIES)
            /* repeated #:topologies beyond the array would be an OOB
             * write past d->topologies[ORC_MAX_TOPOLOGIES] */
            { s_fail (req, ORC_INVALID_VALUE, "topologies"); return -1; }
          else if (strlen (v.str) < ORC_MAX_TOPOLOGY)
            strcpy (d->topologies[d->n_topologies++], v.str);
          else
            { s_fail (req, ORC_INVALID_VALUE, "topologies"); return -1; }
        }
      else if (v.kind == SVAL_LIST)
        {
          s_next (sc);                          /* '(' */
          for (;;)
            {
              struct sval t = s_list_next (sc);
              if (t.kind == SVAL_END)
                break;
              if (t.kind != SVAL_STR || d->n_topologies >= ORC_MAX_TOPOLOGIES
                  || strlen (t.str) >= ORC_MAX_TOPOLOGY)
                { s_fail (req, ORC_INVALID_VALUE, "topologies"); return -1; }
              strcpy (d->topologies[d->n_topologies++], t.str);
            }
        }
      else
        { s_fail (req, ORC_INVALID_TYPE, "topologies"); return -1; }
      f->topologies = true;
    }
  else if (strcmp (key, "input") == 0)
    {
      if (v.kind != SVAL_LIST)
        { s_fail (req, ORC_INVALID_TYPE, "input"); return -1; }
      s_next (sc);                              /* '(' */
      for (;;)
        {
          struct sval x = s_list_next (sc);
          if (x.kind == SVAL_END)
            break;
          if (x.kind != SVAL_NUM || d->n_input >= ORC_MAX_INPUT)
            { s_fail (req, ORC_INVALID_VALUE, "input"); return -1; }
          d->input[d->n_input++] = x.num;
        }
      f->input = true;
    }
  else if (strcmp (key, "aggregate") == 0)
    {
      if (v.kind != SVAL_STR && v.kind != SVAL_SYM && v.kind != SVAL_KEYWORD)
        { s_fail (req, ORC_INVALID_TYPE, "aggregate"); return -1; }
      if (strcmp (v.str, "majority") != 0 && strcmp (v.str, "mean") != 0)
        { s_fail (req, ORC_INVALID_VALUE, "aggregate"); return -1; }
      strcpy (d->aggregate, v.str);
      f->aggregate = true;
    }
  else if (strcmp (key, "priority") == 0)
    {
      long long n;
      if (!s_num_int (v, &n) || n < -99 || n > 99)
        { s_fail (req, ORC_INVALID_VALUE, "priority"); return -1; }
      d->priority = (int) n;
    }
  else
    return 1;                                   /* not a descriptor key */
  return 0;
}

/* Handle ONE keyword pair according to the current command. */
static int
s_field (struct orc_request *req, const char *key, struct sval v,
         struct ssc *sc, struct sdesc_flags *f)
{
  long long n;

  /* descriptor-wide keys first */
  if (req->command == ORC_CMD_RUN || req->command == ORC_CMD_CONVERSATION
      || req->command == ORC_CMD_SHARD || req->command == ORC_CMD_CANARY
      || req->command == ORC_CMD_FETCH_RUN)
    {
      int r = s_field_desc (req, key, v, sc, f);
      if (r != 1)                               /* 0 = handled, -1 = error */
        return r;
    }

  switch (req->command)
    {
    case ORC_CMD_SPEC:
      if (strcmp (key, "name") == 0)
        {
          if (v.kind != SVAL_STR || strlen (v.str) == 0
              || strlen (v.str) >= sizeof req->spec_name)
            { s_fail (req, ORC_INVALID_VALUE, "name"); return -1; }
          strcpy (req->spec_name, v.str);
          req->has_spec_name = true;
          return 0;
        }
      break;
    case ORC_CMD_FETCH:
    case ORC_CMD_FETCH_RUN:
      if (strcmp (key, "url") == 0)
        {
          if (v.kind != SVAL_STR || strlen (v.str) >= sizeof req->url)
            { s_fail (req, ORC_INVALID_VALUE, "url"); return -1; }
          strcpy (req->url, v.str);
          return 0;
        }
      break;
    case ORC_CMD_REPLAY:
    case ORC_CMD_CANCEL:
      if (strcmp (key, "run_id") == 0 || strcmp (key, "run-id") == 0)
        {
          if (!s_num_int (v, &n) || n < 1)
            { s_fail (req, ORC_INVALID_VALUE, "run_id"); return -1; }
          req->run_id = n;
          return 0;
        }
      break;
    case ORC_CMD_AUTOLEARN:
      if (strcmp (key, "enabled") == 0)
        {
          if (v.kind != SVAL_BOOL)
            { s_fail (req, ORC_INVALID_TYPE, "enabled"); return -1; }
          req->autolearn_set = true;
          req->autolearn_enabled = v.boolean;
          return 0;
        }
      if (strcmp (key, "threshold") == 0)
        {
          if (v.kind != SVAL_NUM)
            { s_fail (req, ORC_INVALID_TYPE, "threshold"); return -1; }
          req->has_threshold = true;
          req->threshold = v.num;
          return 0;
        }
      break;
    case ORC_CMD_SCALE:
      if (strcmp (key, "target") == 0)
        {
          if (!s_num_int (v, &n) || n < 0 || n > ORC_MAX_INSTANCES)
            { s_fail (req, ORC_INVALID_VALUE, "target"); return -1; }
          req->has_target = true;
          req->scale_target = n;
          return 0;
        }
      break;
    case ORC_CMD_AUTOSCALE:
      if (strcmp (key, "enabled") == 0)
        {
          if (v.kind != SVAL_BOOL)
            { s_fail (req, ORC_INVALID_TYPE, "enabled"); return -1; }
          req->autoscale_set = true;
          req->autoscale_enabled = v.boolean;
          return 0;
        }
      if (strcmp (key, "min") == 0 || strcmp (key, "max") == 0
          || strcmp (key, "idle_timeout") == 0 || strcmp (key, "idle-timeout") == 0)
        {
          if (!s_num_int (v, &n))
            { s_fail (req, ORC_INVALID_VALUE, key); return -1; }
          req->autoscale_set = true;
          if (strcmp (key, "min") == 0)
            { req->has_min = true; req->min_online = n; }
          else if (strcmp (key, "max") == 0)
            { req->has_max = true; req->max_online = n; }
          else
            { req->has_idle = true; req->idle_timeout = n; }
          return 0;
        }
      break;
    case ORC_CMD_CONVERSATION:
      if (strcmp (key, "rounds") == 0)
        {
          if (!s_num_int (v, &n) || n < 1 || n > 64)
            { s_fail (req, ORC_INVALID_VALUE, "rounds"); return -1; }
          req->rounds = n;
          return 0;
        }
      break;
    case ORC_CMD_SHARD:
      if (strcmp (key, "model") == 0)
        {
          if (v.kind != SVAL_STR || strlen (v.str) >= sizeof req->model)
            { s_fail (req, ORC_INVALID_VALUE, "model"); return -1; }
          strcpy (req->model, v.str);
          req->has_model = true;
          return 0;
        }
      if (strcmp (key, "shards") == 0)
        {
          if (!s_num_int (v, &n) || n < 1)
            { s_fail (req, ORC_INVALID_VALUE, "shards"); return -1; }
          req->shards = n;
          req->has_shards = true;
          return 0;
        }
      break;
    case ORC_CMD_CANARY:
      if (strcmp (key, "model") == 0)
        {
          if (v.kind != SVAL_STR || strlen (v.str) >= sizeof req->model)
            { s_fail (req, ORC_INVALID_VALUE, "model"); return -1; }
          strcpy (req->model, v.str);
          req->has_model = true;
          return 0;
        }
      if (strcmp (key, "previous") == 0)
        {
          if (v.kind != SVAL_STR || strlen (v.str) >= sizeof req->previous)
            { s_fail (req, ORC_INVALID_VALUE, "previous"); return -1; }
          strcpy (req->previous, v.str);
          req->has_previous = true;
          return 0;
        }
      break;
    case ORC_CMD_AGENT:
      if (strcmp (key, "goal") == 0)
        {
          if (v.kind != SVAL_STR || strlen (v.str) == 0
              || strlen (v.str) >= sizeof req->goal)
            { s_fail (req, ORC_INVALID_VALUE, "goal"); return -1; }
          strcpy (req->goal, v.str);
          req->goal_len = strlen (v.str);
          req->has_goal = true;
          return 0;
        }
      if (strcmp (key, "tools") == 0)
        {
          if (v.kind != SVAL_LIST)
            { s_fail (req, ORC_INVALID_TYPE, "tools"); return -1; }
          s_next (sc);                          /* '(' */
          for (;;)
            {
              struct sval t = s_list_next (sc);
              if (t.kind == SVAL_END)
                break;
              if ((t.kind != SVAL_SYM && t.kind != SVAL_STR)
                  || req->n_tools >= 16
                  || strlen (t.str) >= sizeof req->tools[0])
                { s_fail (req, ORC_INVALID_VALUE, "tools"); return -1; }
              strcpy (req->tools[req->n_tools++], t.str);
            }
          req->tools_set = true;
          return 0;
        }
      if (strcmp (key, "max_turns") == 0 || strcmp (key, "max-turns") == 0)
        {
          if (!s_num_int (v, &n) || n < 1 || n > 64)
            { s_fail (req, ORC_INVALID_VALUE, "max_turns"); return -1; }
          req->max_turns = n;
          return 0;
        }
      if (strcmp (key, "instance") == 0)
        {
          if (!s_num_int (v, &n) || n < 1)
            { s_fail (req, ORC_INVALID_VALUE, "instance"); return -1; }
          req->agent_instance = n;
          return 0;
        }
      if (strcmp (key, "fleet") == 0)
        {
          if (!s_num_int (v, &n) || n < 1 || n > ORC_MAX_INSTANCES)
            { s_fail (req, ORC_INVALID_VALUE, "fleet"); return -1; }
          req->agent_fleet = n;
          return 0;
        }
      if (strcmp (key, "budget") == 0)
        {
          if (!s_num_int (v, &n) || n < 1 || n > 64LL * 1024 * 1024)
            { s_fail (req, ORC_INVALID_VALUE, "budget"); return -1; }
          req->agent_budget = n;
          return 0;
        }
      break;
    default:
      break;
    }
  s_fail (req, ORC_INVALID_KEY, key);
  return -1;
}

/* ---- entry point ------------------------------------------------------- */

int
orc_parse_scheme (const char *line, size_t len,
                    char *scratch, size_t scratch_cap,
                    struct orc_request *req)
{
  struct ssc sc;
  const char *cmd;
  struct sdesc_flags f = { false, false, false, false };
  bool positional_done = false;

  memset (req, 0, sizeof *req);
  req->command = ORC_CMD_INVALID;
  req->invalid = ORC_INVALID_LINE;

  sc.s = line;
  sc.pos = 0;
  sc.len = len;
  sc.arena = scratch;
  sc.cap = scratch_cap;
  sc.used = 0;
  sc.depth = 0;

  s_skip_ws (&sc);
  if (s_peek (&sc) == '\'' || s_peek (&sc) == '`')   /* '(c) or `(c) */
    {
      sc.pos++;
      s_skip_ws (&sc);
    }
  if (s_peek (&sc) != '(')
    return 0;                                   /* not an S-expression */
  sc.pos++;
  s_skip_ws (&sc);
  cmd = s_symbol (&sc);
  if (cmd == NULL)
    {
      s_fail (req, ORC_INVALID_JSON, "(");
      return -1;
    }

  /* Lisp form (quote x): the quoted symbol IS the command, so that
   * '(status) and (quote status) are accepted like (status). */
  if (strcmp (cmd, "quote") == 0)
    {
      struct sval q = s_value (&sc);

      if (q.kind != SVAL_SYM)
        {
          s_fail (req, ORC_INVALID_VALUE, "quote");
          return -1;
        }
      cmd = q.str;
    }

  if (strcmp (cmd, "status") == 0)
    req->command = ORC_CMD_STATUS;
  else if (strcmp (cmd, "result") == 0)
    req->command = ORC_CMD_RESULT;
  else if (strcmp (cmd, "history") == 0)
    req->command = ORC_CMD_HISTORY;
  else if (strcmp (cmd, "watch") == 0)
    req->command = ORC_CMD_WATCH;
  else if (strcmp (cmd, "metrics") == 0)
    req->command = ORC_CMD_METRICS;
  else if (strcmp (cmd, "queue") == 0)
    req->command = ORC_CMD_QUEUE;
  else if (strcmp (cmd, "spec") == 0)
    req->command = ORC_CMD_SPEC;
  else if (strcmp (cmd, "agents") == 0)
    req->command = ORC_CMD_AGENTS;
  else if (strcmp (cmd, "fetch") == 0)
    req->command = ORC_CMD_FETCH;
  else if (strcmp (cmd, "fetch-run") == 0 || strcmp (cmd, "fetch_run") == 0)
    { req->command = ORC_CMD_FETCH_RUN; req->input_optional = true; }
  else if (strcmp (cmd, "replay") == 0)
    req->command = ORC_CMD_REPLAY;
  else if (strcmp (cmd, "cancel") == 0)
    req->command = ORC_CMD_CANCEL;
  else if (strcmp (cmd, "autolearn") == 0)
    req->command = ORC_CMD_AUTOLEARN;
  else if (strcmp (cmd, "scale") == 0)
    req->command = ORC_CMD_SCALE;
  else if (strcmp (cmd, "autoscale") == 0)
    req->command = ORC_CMD_AUTOSCALE;
  else if (strcmp (cmd, "conversation") == 0)
    req->command = ORC_CMD_CONVERSATION;
  else if (strcmp (cmd, "shard") == 0)
    req->command = ORC_CMD_SHARD;
  else if (strcmp (cmd, "canary") == 0)
    req->command = ORC_CMD_CANARY;
  else if (strcmp (cmd, "agent") == 0)
    req->command = ORC_CMD_AGENT;
  else if (strcmp (cmd, "run") == 0)
    req->command = ORC_CMD_RUN;
  else
    {
      s_fail (req, ORC_INVALID_VALUE, "command");
      return -1;
    }

  /* List body: keyword pairs, or ONE positional value for
   * spec / fetch / replay / cancel. */
  for (;;)
    {
      struct sval k = s_list_next (&sc);

      if (k.kind == SVAL_END)
        break;
      if (k.kind == SVAL_KEYWORD)
        {
          struct sval v = s_value (&sc);
          if (v.kind == SVAL_NONE)
            {
              s_fail (req, ORC_INVALID_JSON, k.str);
              return -1;
            }
          if (s_field (req, k.str, v, &sc, &f) < 0)
            return -1;
          continue;
        }
      /* positional value: only one, for the 4 simple commands */
      if (!positional_done
          && (req->command == ORC_CMD_SPEC || req->command == ORC_CMD_FETCH
              || req->command == ORC_CMD_REPLAY || req->command == ORC_CMD_CANCEL))
        {
          positional_done = true;
          if (req->command == ORC_CMD_SPEC)
            {
              if (k.kind != SVAL_STR || strlen (k.str) >= sizeof req->spec_name)
                { s_fail (req, ORC_INVALID_VALUE, "name"); return -1; }
              strcpy (req->spec_name, k.str);
              req->has_spec_name = true;
            }
          else if (req->command == ORC_CMD_FETCH)
            {
              if (k.kind != SVAL_STR || strlen (k.str) >= sizeof req->url)
                { s_fail (req, ORC_INVALID_VALUE, "url"); return -1; }
              strcpy (req->url, k.str);
            }
          else
            {
              long long n;
              if (!s_num_int (k, &n) || n < 1)
                { s_fail (req, ORC_INVALID_VALUE, "run_id"); return -1; }
              req->run_id = n;
            }
          continue;
        }
      s_fail (req, ORC_INVALID_KEY, "keyword");
      return -1;
    }

  s_skip_ws (&sc);
  if (sc.pos != sc.len)
    {
      s_fail (req, ORC_INVALID_LINE, cmd);
      return -1;
    }

  /* Final validations — identical to the JSON contract. */
  if (req->command == ORC_CMD_SPEC && !req->has_spec_name)
    { s_fail (req, ORC_INVALID_FIELD, "name"); return -1; }
  if ((req->command == ORC_CMD_FETCH || req->command == ORC_CMD_FETCH_RUN)
      && req->url[0] == '\0')
    { s_fail (req, ORC_INVALID_FIELD, "url"); return -1; }
  if ((req->command == ORC_CMD_REPLAY || req->command == ORC_CMD_CANCEL)
      && req->run_id <= 0)
    { s_fail (req, ORC_INVALID_FIELD, "run_id"); return -1; }
  if (req->command == ORC_CMD_SCALE && !req->has_target)
    { s_fail (req, ORC_INVALID_FIELD, "target"); return -1; }
  if (req->command == ORC_CMD_AUTOSCALE && !req->autoscale_set)
    { s_fail (req, ORC_INVALID_FIELD, "autoscale"); return -1; }
  if (req->command == ORC_CMD_AGENT && !req->has_goal)
    { s_fail (req, ORC_INVALID_FIELD, "goal"); return -1; }
  if (req->command == ORC_CMD_RUN || req->command == ORC_CMD_CONVERSATION
      || req->command == ORC_CMD_SHARD || req->command == ORC_CMD_CANARY)
    {
      if (!f.instances) { s_fail (req, ORC_INVALID_FIELD, "instances"); return -1; }
      if (!f.topologies) { s_fail (req, ORC_INVALID_FIELD, "topologies"); return -1; }
      if (!f.aggregate) { s_fail (req, ORC_INVALID_FIELD, "aggregate"); return -1; }
      if (req->command != ORC_CMD_FETCH_RUN && !f.input)
        { s_fail (req, ORC_INVALID_FIELD, "input"); return -1; }
      if (req->command == ORC_CMD_SHARD && (!req->has_model || !req->has_shards))
        { s_fail (req, ORC_INVALID_FIELD, req->has_model ? "shards" : "model"); return -1; }
      if (req->command == ORC_CMD_CANARY && !req->has_model)
        { s_fail (req, ORC_INVALID_FIELD, "model"); return -1; }
    }
  return 1;
}
