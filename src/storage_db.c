/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * storage_db.c — The data-base-translator backend.
 *
 * The orchestrator never speaks SQL: it writes one instruction
 * line to /db and reads one response line — exactly the frozen
 * contract of data-base-translator (its SPEC.md).  Node mode
 * keeps one open descriptor on the translator node (each write
 * installs a fresh response, the read serves it).  Child mode
 * runs the db-translator verification binary over pipes for the
 * integration tests: same protocol, same answers.
 *
 * Expected constraints are statuses (duplicate, invalid); a
 * transport failure (no response, broken pipe) is
 * ORC_ST_TRANSPORT — surfaced as EIO by the engine, per the
 * philosophy of the stack.
 */

#ifndef _GNU_SOURCE
# define _GNU_SOURCE 1        /* clock_gettime */
#endif

#include "storage_db.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* One instruction line is bounded by the /db contract; the
 * response is a tiny JSON line. */
#define ORC_DB_LINE_MAX 4096
#define ORC_DB_RESP_MAX 512

/* Wall-clock deadline for ONE /db round trip (ms).  The translator
 * is a local node or child, so a healthy answer is near-instant; a
 * wedged one (or a response line carrying an embedded NUL, which
 * used to wedge the line scan forever) must not pin the engine —
 * storage writes run under the engine's eng.lock, so this deadline
 * also bounds that lock hold.  On expiry the round trip fails as
 * a transport error (ETIMEDOUT), never a hang. */
#define ORC_DB_RT_TIMEOUT_MS 5000

static long long
db_now_ms (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Remaining time until DEADLINE (ms), clamped to [0, tmo_max]. */
static int
db_remaining_ms (long long deadline)
{
  long long r = deadline - db_now_ms ();

  return r < 0 ? 0 : (int) r;
}

/* Bounded full write of BUF to FD (non-blocking fd, poll between
 * attempts).  Returns 0, or -1 with errno (ETIMEDOUT on deadline). */
static int
db_write_all (int fd, const char *buf, size_t len, long long deadline)
{
  size_t off = 0;

  while (off < len)
    {
      struct pollfd pfd = { fd, POLLOUT, 0 };
      int pr = poll (&pfd, 1, db_remaining_ms (deadline));

      if (pr < 0)
        {
          if (errno == EINTR)
            continue;
          return -1;
        }
      if (pr == 0)
        {
          errno = ETIMEDOUT;
          return -1;
        }
      {
        ssize_t w = write (fd, buf + off, len - off);

        if (w < 0)
          {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
              continue;
            return -1;
          }
        off += (size_t) w;
      }
    }
  return 0;
}

/* Bounded poll for readability of FD.  Returns 1 when readable,
 * 0 on deadline (errno ETIMEDOUT), -1 on poll error. */
static int
db_wait_readable (int fd, long long deadline)
{
  for (;;)
    {
      struct pollfd pfd = { fd, POLLIN, 0 };
      int pr = poll (&pfd, 1, db_remaining_ms (deadline));

      if (pr < 0)
        {
          if (errno == EINTR)
            continue;
          return -1;
        }
      if (pr == 0)
        {
          errno = ETIMEDOUT;
          return 0;
        }
      return 1;
    }
}

int
orc_db_open (struct orc_db *db, const char *spec, const char *conninfo)
{
  memset (db, 0, sizeof *db);
  pthread_mutex_init (&db->lock, NULL);
  db->fd = -1;
  db->in_fd = -1;
  db->out_fd = -1;
  db->pid = -1;

  if (strncmp (spec, "db:", 3) == 0)
    {
      const char *path = spec + 3;

      db->mode = 0;
      if (*path == '\0')
        path = "/db";
      /* O_NONBLOCK: every read/write is poll-bounded (see
       * db_roundtrip), so a wedged translator can never block the
       * engine on a single syscall. */
      db->fd = open (path, O_RDWR | O_NONBLOCK);
      if (db->fd < 0)
        return -1;
      return 0;
    }
  if (strncmp (spec, "dbexec:", 7) == 0)
    {
      const char *bin = spec + 7;
      int in_pipe[2];
      int out_pipe[2];
      pid_t pid;

      db->mode = 1;
      if (*bin == '\0')
        {
          errno = EINVAL;
          return -1;
        }
      snprintf (db->bin, sizeof db->bin, "%s", bin);

      if (pipe (in_pipe) < 0)
        return -1;
      if (pipe (out_pipe) < 0)
        {
          close (in_pipe[0]);
          close (in_pipe[1]);
          return -1;
        }

      pid = fork ();
      if (pid < 0)
        {
          close (in_pipe[0]);
          close (in_pipe[1]);
          close (out_pipe[0]);
          close (out_pipe[1]);
          return -1;
        }
      if (pid == 0)
        {
          /* The child becomes the db-translator verification
           * binary, speaking the same line protocol on stdio. */
          dup2 (in_pipe[0], 0);
          dup2 (out_pipe[1], 1);
          close (in_pipe[0]);
          close (in_pipe[1]);
          close (out_pipe[0]);
          close (out_pipe[1]);
          if (conninfo != NULL && conninfo[0] != '\0')
            execl (bin, bin, "--conninfo", conninfo, (char *) NULL);
          else
            execl (bin, bin, (char *) NULL);
          _exit (127);
        }

      close (in_pipe[0]);
      close (out_pipe[1]);
      db->pid = pid;
      db->in_fd = in_pipe[1];
      db->out_fd = out_pipe[0];
      /* non-blocking: the round trip is poll-bounded */
      fcntl (db->in_fd, F_SETFL, fcntl (db->in_fd, F_GETFL) | O_NONBLOCK);
      fcntl (db->out_fd, F_SETFL, fcntl (db->out_fd, F_GETFL) | O_NONBLOCK);
      return 0;
    }

  errno = EINVAL;
  return -1;
}

void
orc_db_close (struct orc_db *db)
{
  pthread_mutex_destroy (&db->lock);
  if (db->mode == 0)
    {
      if (db->fd >= 0)
        close (db->fd);
    }
  else
    {
      if (db->in_fd >= 0)
        close (db->in_fd);
      if (db->out_fd >= 0)
        close (db->out_fd);
      if (db->pid > 0)
        {
          int status;
          int i;

          /* Bounded reap: poll with WNOHANG up to ~1 s, then SIGKILL
           * and poll ~0.5 s more — an unbounded waitpid(0) could
           * hang shutdown forever on a wedged child. */
          for (i = 0; i < 100; i++)
            {
              if (waitpid (db->pid, &status, WNOHANG) == db->pid)
                break;
              usleep (10000);
            }
          if (i == 100)
            {
              kill (db->pid, SIGKILL);
              for (i = 0; i < 50; i++)
                {
                  if (waitpid (db->pid, &status, WNOHANG) == db->pid)
                    break;
                  usleep (10000);
                }
            }
        }
    }
  db->fd = -1;
  db->in_fd = -1;
  db->out_fd = -1;
  db->pid = -1;
}

/* Write one full line (newline added), then read one response
 * line.  Both halves are poll-bounded by a single wall-clock
 * deadline (ORC_DB_RT_TIMEOUT_MS): a wedged /db must fail as a
 * transport error, never hang the engine (storage calls run under
 * the engine lock).  The response-line scan is bounded to the bytes
 * actually read (memchr, not strchr): an embedded NUL in the line
 * must not hide the newline — strchr stopped at the NUL and the
 * loop kept reading forever.  Returns 0 with the response in RESP,
 * or -1 with errno (transport). */
static int
db_roundtrip (struct orc_db *db, const char *line, char *resp,
              size_t resp_cap)
{
  size_t len = strlen (line);
  char wbuf[ORC_DB_LINE_MAX + 2];
  size_t total = 0;
  long long deadline = db_now_ms () + ORC_DB_RT_TIMEOUT_MS;

  if (len + 1 > sizeof wbuf)
    {
      errno = EMSGSIZE;
      return -1;
    }
  memcpy (wbuf, line, len);
  wbuf[len] = '\n';
  len++;

  if (db->mode == 0)
    {
      if (db_write_all (db->fd, wbuf, len, deadline) < 0)
        return -1;
      /* The write installed the response at cursor 0 of this
       * open: read it fully. */
      for (;;)
        {
          ssize_t r;
          int wr = db_wait_readable (db->fd, deadline);

          if (wr <= 0)
            return -1;              /* ETIMEDOUT or poll error */
          if (total >= resp_cap)
            {
              errno = EMSGSIZE;
              return -1;
            }
          r = read (db->fd, resp + total, resp_cap - total);
          if (r < 0)
            {
              if (errno == EINTR || errno == EAGAIN
                  || errno == EWOULDBLOCK)
                continue;
              return -1;
            }
          if (r == 0)
            break;
          total += (size_t) r;
        }
    }
  else
    {
      if (db_write_all (db->in_fd, wbuf, len, deadline) < 0)
        return -1;
      /* The child answers exactly one line per instruction.  Always
       * read at most resp_cap - 1 - total bytes: the NUL written at
       * resp[total] after each read must stay inside the buffer (the
       * old code wrote it at resp[total + r], one byte past the end
       * when a response exactly filled the buffer). */
      for (;;)
        {
          ssize_t r;
          int wr;

          if (total >= resp_cap - 1)
            {
              errno = EMSGSIZE;
              return -1;
            }
          wr = db_wait_readable (db->out_fd, deadline);
          if (wr <= 0)
            return -1;              /* ETIMEDOUT or poll error */
          r = read (db->out_fd, resp + total, resp_cap - 1 - total);
          if (r < 0)
            {
              if (errno == EINTR || errno == EAGAIN
                  || errno == EWOULDBLOCK)
                continue;
              return -1;
            }
          if (r == 0)
            {
              errno = EPIPE;                 /* the child died */
              return -1;
            }
          total += (size_t) r;
          resp[total] = '\0';
          {
            /* memchr over the bytes actually read: an embedded NUL
             * cannot hide the newline from the scan. */
            char *nl = memchr (resp, '\n', total);

            if (nl != NULL)
              {
                *nl = '\0';
                return 0;
              }
          }
        }
    }

  resp[total] = '\0';
  /* Trim the line at the first newline within the bytes read. */
  {
    char *nl = memchr (resp, '\n', total);

    if (nl != NULL)
      *nl = '\0';
  }
  return 0;
}

/* Interpret one /db response line into a storage status. */
static enum orc_storage_status
interpret (const char *resp, long long *id)
{
  long long v = 0;

  if (id == NULL)
    {
      static long long sink;

      id = &sink;
    }
  *id = 0;
  if (strncmp (resp, "{\"ok\": true, \"id\":", 18) == 0)
    {
      v = strtoll (resp + 18, NULL, 10);
      *id = v;
      return ORC_ST_OK;
    }
  if (strncmp (resp, "{\"duplicate\":", 13) == 0)
    {
      v = strtoll (resp + 13, NULL, 10);
      *id = v;
      return ORC_ST_DUPLICATE;
    }
  if (strncmp (resp, "{\"invalid\":", 11) == 0)
    return ORC_ST_INVALID;
  if (strncmp (resp, "{\"empty\":", 9) == 0)
    return ORC_ST_EMPTY;
  return ORC_ST_TRANSPORT;
}

/* Append S to BUF as an escaped JSON string literal ("..."), bounded
 * by CAP.  Returns the new length, or 0 when it does not fit (the
 * caller refuses the write as ORC_ST_INVALID): a topology containing
 * a quote must never break the instruction line sent to /db. */
static size_t
put_json_str (char *buf, size_t len, size_t cap, const char *s)
{
  if (len + 1 >= cap)
    return 0;
  buf[len++] = '"';
  for (const unsigned char *p = (const unsigned char *) s;
       *p != '\0'; p++)
    {
      unsigned char c = *p;
      const char *esc = NULL;
      char tmp[8];

      switch (c)
        {
        case '"':  esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\n': esc = "\\n";  break;
        case '\r': esc = "\\r";  break;
        case '\t': esc = "\\t";  break;
        default:
          if (c < 0x20)
            {
              snprintf (tmp, sizeof tmp, "\\u%04x", (unsigned) c);
              esc = tmp;
            }
          break;
        }
      size_t n = esc != NULL ? strlen (esc) : 1;

      if (len + n + 1 >= cap)
        return 0;
      if (esc != NULL)
        memcpy (buf + len, esc, n);
      else
        buf[len] = (char) c;
      len += n;
    }
  if (len + 1 >= cap)
    return 0;
  buf[len++] = '"';
  return len;
}

/* appendf — vsnprintf FMT at BUF + *N (buffer capacity CAP), advancing
 * *N on success; returns false when the formatted text does not fit
 * (the caller refuses the write as ORC_ST_INVALID). */
static bool
appendf (char *buf, size_t cap, size_t *n, const char *fmt, ...)
{
  va_list ap;
  int w;

  if (*n >= cap)
    return false;
  va_start (ap, fmt);
  w = vsnprintf (buf + *n, cap - *n, fmt, ap);
  va_end (ap);
  if (w < 0 || (size_t) w >= cap - *n)
    return false;
  *n += (size_t) w;
  return true;
}

/* Submit one instruction, return its status.  Caller holds db->lock. */
static enum orc_storage_status
db_submit_locked (struct orc_db *db, const char *line, long long *id)
{
  char resp[ORC_DB_RESP_MAX];

  if (db_roundtrip (db, line, resp, sizeof resp) < 0)
    {
      /* Only the transport fails as a POSIX error (EIO at the
       * engine level); the caller retries on the next write. */
      return ORC_ST_TRANSPORT;
    }
  return interpret (resp, id);
}

/* Submit one instruction, return its status.  db->lock serializes
 * EVERY round trip: the shared fd/pipe pair would otherwise race
 * between the command thread and the agent/worker threads. */
static enum orc_storage_status
db_submit (struct orc_db *db, const char *line, long long *id)
{
  enum orc_storage_status st;

  pthread_mutex_lock (&db->lock);
  st = db_submit_locked (db, line, id);
  pthread_mutex_unlock (&db->lock);
  return st;
}
enum orc_storage_status
orc_db_write_run (struct orc_db *db, const struct orc_run_row *row,
                  long long *id)
{
  char line[ORC_DB_LINE_MAX];
  size_t n = 0;

  /* descriptor is verbatim JSON by construction; aggregate_strategy
   * is escaped like any string field. */
  if (!appendf (line, sizeof line, &n,
                "{\"table\": \"runs\", \"row\": "
                "{\"descriptor\": %s, \"aggregate_strategy\": ",
                row->descriptor))
    return ORC_ST_INVALID;
  n = put_json_str (line, n, sizeof line, row->aggregate_strategy);
  if (n == 0)
    return ORC_ST_INVALID;
  if (!appendf (line, sizeof line, &n, "}}"))
    return ORC_ST_INVALID;
  return db_submit (db, line, id);
}

enum orc_storage_status
orc_db_write_instance (struct orc_db *db, const struct orc_inst_row *row,
                       long long *id)
{
  char line[ORC_DB_LINE_MAX];
  size_t n = 0;

  if (!appendf (line, sizeof line, &n,
                "{\"table\": \"run_instances\", \"row\": "
                "{\"run_id\": %lld, \"topology\": ",
                row->run_id))
    return ORC_ST_INVALID;
  n = put_json_str (line, n, sizeof line, row->topology);
  if (n == 0)
    return ORC_ST_INVALID;
  /* input/output are JSON vectors rendered by orc_storage_json_vector
   * (or "null"): they are already valid JSON, kept verbatim. */
  if (!appendf (line, sizeof line, &n,
                ", \"input\": %s, \"output\": %s, \"status\": ",
                row->input != NULL ? row->input : "null",
                row->output != NULL ? row->output : "null"))
    return ORC_ST_INVALID;
  n = put_json_str (line, n, sizeof line, row->status);
  if (n == 0)
    return ORC_ST_INVALID;
  if (row->has_score)                       /* phase A4 */
    if (!appendf (line, sizeof line, &n, ", \"score\": %.6f", row->score))
      return ORC_ST_INVALID;
  if (!appendf (line, sizeof line, &n, "}}"))
    return ORC_ST_INVALID;
  return db_submit (db, line, id);
}

/* training_data rows carry fetched content: the /db phase-1 contract
 * bounds one instruction at 256 Kio, so the line buffer is sized
 * accordingly (static: the write path never allocates). */
#define ORC_DB_TRAIN_LINE_MAX (280u * 1024u)

enum orc_storage_status
orc_db_write_training (struct orc_db *db, const struct orc_training_row *row,
                       long long *id)
{
  static char line[ORC_DB_TRAIN_LINE_MAX];
  size_t n = 0;
  enum orc_storage_status st;

  /* static buffer: serialize against the command thread; the lock is
   * held through the submit because db_submit_locked reads LINE. */
  pthread_mutex_lock (&db->lock);

  if (!appendf (line, sizeof line, &n,
                "{\"table\": \"training_data\", \"row\": "
                "{\"source_url\": "))
    goto out;
  n = put_json_str (line, n, sizeof line, row->source_url);
  if (n == 0)
    goto out;
  if (!appendf (line, sizeof line, &n,
                ", \"http_status\": %ld, \"content\": ", row->http_status))
    goto out;
  n = put_json_str (line, n, sizeof line, row->content);
  if (n == 0)
    goto out;
  if (!appendf (line, sizeof line, &n, ", \"checksum\": "))
    goto out;
  n = put_json_str (line, n, sizeof line, row->checksum);
  if (n == 0)
    goto out;
  if (!appendf (line, sizeof line, &n, "}}"))
    goto out;
  st = db_submit_locked (db, line, id);
  pthread_mutex_unlock (&db->lock);
  return st;
out:
  pthread_mutex_unlock (&db->lock);
  return ORC_ST_INVALID;
}

enum orc_storage_status
orc_db_write_incident (struct orc_db *db, const struct orc_incident_row *row,
                       long long *id)
{
  char line[ORC_DB_LINE_MAX];
  size_t n = 0;

  if (!appendf (line, sizeof line, &n,
                "{\"table\": \"incidents\", \"row\": "
                "{\"run_id\": %lld, \"instance_id\": ",
                row->run_id))
    return ORC_ST_INVALID;
  if (row->instance_id > 0)
    {
      if (!appendf (line, sizeof line, &n, "%lld", row->instance_id))
        return ORC_ST_INVALID;
    }
  else if (!appendf (line, sizeof line, &n, "null"))
    return ORC_ST_INVALID;
  if (!appendf (line, sizeof line, &n, ", \"kind\": "))
    return ORC_ST_INVALID;
  n = put_json_str (line, n, sizeof line, row->kind);
  if (n == 0)
    return ORC_ST_INVALID;
  if (!appendf (line, sizeof line, &n, "}}"))
    return ORC_ST_INVALID;
  return db_submit (db, line, id);
}

/* Phase A3 read half: one select, one (possibly large) response line.
 * The response rides a static buffer — select rows are not tiny. */
enum orc_storage_status
orc_db_select (struct orc_db *db, const char *table,
               const char *where_col, const char *where_val,
               long limit, bool order_desc, char *out, size_t cap,
               long *count)
{
  static char resp[256u * 1024u];
  char line[512];
  size_t n = 0;
  enum orc_storage_status st = ORC_ST_INVALID;

  /* static response buffer: serialize against the worker thread and
   * the command thread, both of which select through here; the lock
   * is held through the round trip because db_roundtrip reads RESP. */
  pthread_mutex_lock (&db->lock);

  /* SECURITY: the table name is data, never syntax — it goes through
   * the same JSON string escaper as the values (the agent db_select
   * tool feeds a table name extracted from LLM output; a quote in it
   * must not break out of the instruction line). */
  if (!appendf (line, sizeof line, &n, "{\"select\": "))
    goto out;
  n = put_json_str (line, n, sizeof line, table);
  if (n == 0)
    goto out;
  if (where_col != NULL)
    {
      /* SECURITY: only a pure digit run is emitted unquoted; anything
       * else ("1 OR 1=1", "1}...") is an escaped JSON string, so a
       * hostile where_val cannot alter the instruction syntax. */
      bool is_num = where_val[0] >= '0' && where_val[0] <= '9';

      for (const char *p = where_val + 1; is_num && *p != '\0'; p++)
        if (*p < '0' || *p > '9')
          is_num = false;

      /* where_col/where_val are data, never syntax: the column goes
         through the same JSON string escaper as the values, and a
         non-numeric value is emitted as an escaped JSON string — a
         quote in where_val can no longer break out of the instruction. */
      if (!appendf (line, sizeof line, &n, ", \"where\": {"))
        goto out;
      n = put_json_str (line, n, sizeof line, where_col);
      if (n == 0)
        goto out;
      if (!appendf (line, sizeof line, &n, ": "))
        goto out;
      if (is_num)
        {
          if (!appendf (line, sizeof line, &n, "%s", where_val))
            goto out;
        }
      else
        {
          n = put_json_str (line, n, sizeof line, where_val);
          if (n == 0)
            goto out;
        }
      if (!appendf (line, sizeof line, &n, "}"))
        goto out;
    }
  if (!appendf (line, sizeof line, &n, ", \"limit\": %ld", limit))
    goto out;
  if (!appendf (line, sizeof line, &n, order_desc
                ? ", \"order\": \"id DESC\"}" : "}"))
    goto out;

  if (db_roundtrip (db, line, resp, sizeof resp) < 0)
    {
      st = ORC_ST_TRANSPORT;
      goto out;
    }

  /* Response: {"count": N, "rows": [ ... ]} — extract the array
   * body.  An {"invalid": ...} or {"empty": true} answer maps to
   * INVALID / EMPTY. */
  {
    const char *p = strstr (resp, "\"rows\": [");

    if (p == NULL)
      {
        if (strstr (resp, "\"empty\"") != NULL)
          {
            *count = 0;
            if (cap > 0)
              out[0] = '\0';
            st = ORC_ST_EMPTY;
          }
        goto out;
      }
    p += strlen ("\"rows\": [");
    {
      const char *e = strrchr (resp, ']');

      if (e == NULL || e < p)
        goto out;
      size_t body = (size_t) (e - p);

      if (body >= cap)
        body = cap - 1;
      memcpy (out, p, body);
      out[body] = '\0';
    }
    {
      const char *c = strstr (resp, "\"count\": ");

      *count = c != NULL ? atol (c + strlen ("\"count\": ")) : 0;
    }
    st = *count > 0 ? ORC_ST_OK : ORC_ST_EMPTY;
  }
out:
  pthread_mutex_unlock (&db->lock);
  return st;
}

/* Phase A4: one aggregator_state row (learned weight, versioned). */
enum orc_storage_status
orc_db_write_aggregator (struct orc_db *db,
                         const struct orc_aggregator_row *row,
                         long long *id)
{
  char line[1024];
  size_t n = 0;

  if (!appendf (line, sizeof line, &n,
                "{\"table\": \"aggregator_state\", \"row\": "
                "{\"topology\": "))
    return ORC_ST_INVALID;
  n = put_json_str (line, n, sizeof line, row->topology);
  if (n == 0)
    return ORC_ST_INVALID;
  if (!appendf (line, sizeof line, &n,
                ", \"weight\": %.6f, \"version\": %lld}}",
                row->weight, row->version))
    return ORC_ST_INVALID;
  return db_submit (db, line, id);
}
