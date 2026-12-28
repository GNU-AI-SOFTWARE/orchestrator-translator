/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * instio.c — Instance transport of the scheduler.
 *
 * node mode: the scheduler allocates the mount point, starts the
 * neuron translator with settrans (fork + exec + wait), then
 * speaks plain POSIX to the node: one write RPC per command line,
 * one full read for the state text.  dir mode: a file that
 * behaves like /llm<N> (PLAN.md section 7) — commands append to
 * llm<N>.in, the state text is read from llm<N>.out.
 *
 * No allocation in the conversation path: the caller owns the
 * buffers.
 */

#ifndef _GNU_SOURCE
# define _GNU_SOURCE 1        /* clock_gettime, usleep, kill */
#endif

#include "instio.h"
#include "contract.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Read timeout on a /llm<N> node (ms).  A dead or wedged neuron
 * translator must not block the command thread forever — that is
 * what used to wedge /orchestrate under QEMU load (chaos report
 * 2026-12-08): canary/scheduler reads hung with no timeout and every
 * later command queued behind them. */
#define ORC_INST_READ_TIMEOUT_MS 30000

/* Deadline for one settrans helper (mount/unmount/query) (ms).  The
 * scale/autoscale path runs under the engine lock; a hung settrans
 * must be killed, not waited on forever. */
#define ORC_SETTRANS_TIMEOUT_MS 10000

static long long
instio_now_ms (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* wait_bounded — waitpid(pid) with a wall-clock deadline: polls with
 * WNOHANG, SIGKILLs the child on expiry.  Returns the wait status,
 * or -1 with errno == ETIMEDOUT when the deadline fired. */
static int
wait_bounded (pid_t pid, int timeout_ms)
{
  long long deadline = instio_now_ms () + timeout_ms;

  for (;;)
    {
      int status;
      pid_t r = waitpid (pid, &status, WNOHANG);

      if (r == pid)
        return status;
      if (r < 0)
        {
          if (errno == EINTR)
            continue;
          return -1;
        }
      if (instio_now_ms () >= deadline)
        {
          kill (pid, SIGKILL);
          while (waitpid (pid, &status, 0) < 0 && errno == EINTR)
            ;
          errno = ETIMEDOUT;
          return -1;
        }
      usleep (20000);
    }
}

int
orc_instio_open (struct orc_instio *io, const char *spec,
                 const char *neuron_bin, bool mount)
{
  memset (io, 0, sizeof *io);
  io->mount = mount;
  io->nodes = 1;
  io->fleet = ORC_MAX_INSTANCES;

  if (spec == NULL)
    spec = "node:/llm";
  if (neuron_bin == NULL)
    neuron_bin = "/hurd/sigmoid-neuron-translator";

  if (strncmp (spec, "node:", 5) == 0)
    {
      io->mode = 0;
      spec += 5;
    }
  else if (strncmp (spec, "dir:", 4) == 0)
    {
      io->mode = 1;
      spec += 4;
    }
  else
    {
      errno = EINVAL;
      return -1;
    }

  if (*spec == '\0')
    {
      errno = EINVAL;
      return -1;
    }
  if (strlen (spec) >= sizeof io->base - 8)
    {
      errno = ENAMETOOLONG;
      return -1;
    }
  strcpy (io->base, spec);
  if (io->mode == 1)
    {
      /* dir mode: the base always ends with '/', so the instance
       * prefix is a plain concatenation. */
      size_t n = strlen (io->base);

      if (n > 0 && io->base[n - 1] != '/')
        {
          io->base[n] = '/';
          io->base[n + 1] = '\0';
        }
    }
  if (strlen (neuron_bin) >= sizeof io->neuron_bin)
    {
      errno = ENAMETOOLONG;
      return -1;
    }
  strcpy (io->neuron_bin, neuron_bin);
  return 0;
}

/* node mode: check whether PATH already has an active translator
 * (settrans <path> fails with EBUSY when one is serving). */
static int
node_already_served (const char *path)
{
  pid_t pid = fork ();
  if (pid < 0)
    return 0;
  if (pid == 0)
    {
      /* Redirect stderr to /dev/null, query the translator */
      int devnull = open ("/dev/null", O_WRONLY);
      if (devnull >= 0)
        {
          dup2 (devnull, STDERR_FILENO);
          close (devnull);
        }
      execlp ("settrans", "settrans", path, (char *) NULL);
      _exit (127);
    }
  int status = wait_bounded (pid, ORC_SETTRANS_TIMEOUT_MS);

  if (status < 0)
    return 0;
  /* settrans query exits 0 when a translator is active (EBUSY) */
  return WIFEXITED (status) && WEXITSTATUS (status) == 0;
}

/* node mode: make sure the mount point exists, then attach the
 * neuron translator.  settrans replies when the translator is up,
 * so the wait is bounded by the translator itself. */
static int
mount_instance (struct orc_instio *io, const char *path)
{
  pid_t pid;
  int status;

  /* Allocate the node if missing: a plain file is a valid mount
   * point for a trivfs translator. */
  int fd = open (path, O_CREAT | O_WRONLY | O_EXCL, 0666);

  if (fd >= 0)
    close (fd);
  else if (errno != EEXIST)
    return -1;

  pid = fork ();
  if (pid < 0)
    return -1;
  if (pid == 0)
    {
      /* The child becomes settrans; -a starts the translator
       * now, so the mount returns when the node is served. */
      execlp ("settrans", "settrans", "-a", path, io->neuron_bin,
              (char *) NULL);
      _exit (127);
    }
  status = wait_bounded (pid, ORC_SETTRANS_TIMEOUT_MS);
  if (status < 0)
    return -1;
  if (!WIFEXITED (status) || WEXITSTATUS (status) != 0)
    {
      /* Phase 4.3: a query `settrans <path>` FAILS with EBUSY when
       * a translator is already active on the node — that is not a
       * failure, the node is served. */
      pid = fork ();
      if (pid < 0)
        {
          errno = ENOENT;
          return -1;
        }
      if (pid == 0)
        {
          execlp ("settrans", "settrans", path, (char *) NULL);
          _exit (127);
        }
      status = wait_bounded (pid, ORC_SETTRANS_TIMEOUT_MS);
      if (status < 0 || !WIFEXITED (status) || WEXITSTATUS (status) != 0)
        {
          errno = ENOENT;                   /* the mount failed */
          return -1;
        }
    }
  return 0;
}

/* node mode: detach the translator of PATH (settrans -fg), leaving a
 * plain file as the mount point.  Returns 0 when no translator is
 * active anymore. */
static int
unmount_instance (const char *path)
{
  pid_t pid;

  pid = fork ();
  if (pid < 0)
    return -1;
  if (pid == 0)
    {
      execlp ("settrans", "settrans", "-fg", path, (char *) NULL);
      _exit (127);
    }
  if (wait_bounded (pid, ORC_SETTRANS_TIMEOUT_MS) < 0)
    return -1;
  return 0;
}

int
orc_inst_begin (struct orc_instio *io, int id, struct orc_inst *inst)
{
  memset (inst, 0, sizeof *inst);
  inst->io = io;
  inst->id = id;

  if (id < 1 || (size_t) id >= sizeof inst->path)
    {
      errno = EINVAL;
      return -1;
    }

  if (io->mode == 0)
    {
      snprintf (inst->path, sizeof inst->path, "%s%d", io->base, id);
      if (io->mount && mount_instance (io, inst->path) < 0)
        return -1;
    }
  else
    {
      snprintf (inst->path, sizeof inst->path, "%sllm%d", io->base,
                id);
    }
  return 0;
}

int
orc_inst_write (struct orc_inst *inst, const char *line)
{
  size_t len = strlen (line);
  const char *suffix = "\n";
  char stackbuf[128];
  char *heapbuf = NULL;
  char *wbuf;
  int fd;
  int rc = 0;

  if (len + 1 >= sizeof stackbuf)
    {
      heapbuf = malloc (len + 2);
      if (heapbuf == NULL)
        return -1;
      wbuf = heapbuf;
    }
  else
    wbuf = stackbuf;
  memcpy (wbuf, line, len);
  memcpy (wbuf + len, suffix, 2);

  if (inst->io->mode == 0)
    {
      /* One write RPC is one command on the neuron side.  O_NONBLOCK
       * + poll: a wedged translator must not block the command thread
       * on write either (same chaos-report wedge as the read side). */
      fd = open (inst->path, O_WRONLY | O_NONBLOCK);
      if (fd < 0)
        rc = -1;
      else
        {
          int waited = 0;
          ssize_t w = -1;
          for (;;)
            {
              struct pollfd pfd = { fd, POLLOUT, 0 };
              int pr = poll (&pfd, 1, 100);
              if (pr < 0 && errno == EINTR)
                continue;
              if (pr <= 0)
                {
                  waited += 100;
                  if (pr < 0 || waited >= ORC_INST_READ_TIMEOUT_MS)
                    break;
                  continue;
                }
              w = write (fd, wbuf, len + 1);
              if (w >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
                break;
            }

          if (w != (ssize_t) (len + 1))
            rc = -1;
          close (fd);
          if (rc == 0)
            {
              /* The instance answers EINVAL on its standard error
               * when it does not understand a command; the write
               * itself succeeds, the failure shows up as an empty
               * or unchanged state text — the scheduler marks the
               * instance failed on a missing output (SPEC.md 2).
               */
            }
        }
    }
  else
    {
      char inpath[560];

      snprintf (inpath, sizeof inpath, "%s.in", inst->path);
      fd = open (inpath, O_WRONLY | O_APPEND | O_CREAT, 0666);
      if (fd < 0)
        rc = -1;
      else
        {
          ssize_t w = write (fd, wbuf, len + 1);

          if (w != (ssize_t) (len + 1))
            rc = -1;
          close (fd);
        }
    }

  free (heapbuf);
  return rc;
}

long
orc_inst_read (struct orc_inst *inst, char *buf, size_t cap)
{
  char pathbuf[560];
  const char *rpath;
  int fd;
  size_t total = 0;

  if (inst->io->mode == 0)
    rpath = inst->path;
  else
    {
      snprintf (pathbuf, sizeof pathbuf, "%s.out", inst->path);
      rpath = pathbuf;
    }

  fd = open (rpath, O_RDONLY | O_NONBLOCK);
  if (fd < 0)
    return -1;

  int waited = 0;
  for (;;)
    {
      struct pollfd pfd = { fd, POLLIN, 0 };
      int pr = poll (&pfd, 1, 100);
      if (pr < 0)
        {
          if (errno == EINTR)
            continue;
          close (fd);
          return -1;
        }
      waited += 100;
      if (pr == 0)
        {
          /* no answer within the timeout: the node is dead or wedged */
          if (waited >= ORC_INST_READ_TIMEOUT_MS)
            {
              close (fd);
              errno = ETIMEDOUT;
              return -1;
            }
          continue;
        }
      ssize_t r = read (fd, buf + total, cap - total);

      if (r < 0)
        {
          if (errno == EAGAIN || errno == EWOULDBLOCK)
            continue;
          close (fd);
          return -1;
        }
      if (r == 0)
        break;
      total += (size_t) r;
      if (total >= cap)
        {
          /* Keep room for the NUL the caller may want. */
          total = cap - 1;
          break;
        }
    }
  close (fd);
  if (total < cap)
    buf[total] = '\0';
  return (long) total;
}

void
orc_inst_end (struct orc_inst *inst)
{
  /* Phase 1 leaves the instances mounted for the next run; the
   * supervisor of phase 2 decides when to stop them. */
  (void) inst;
}

void
orc_instio_set_nodes (struct orc_instio *io, int nodes)
{
  if (nodes < 1)
    nodes = 1;
  if (nodes > ORC_MAX_INSTANCES)
    nodes = ORC_MAX_INSTANCES;
  io->nodes = nodes;
}

int
orc_inst_node_of (const struct orc_instio *io, int id)
{
  int per_node;

  if (id < 1)
    return 0;
  if (io->nodes <= 1)
    return 0;
  per_node = ORC_MAX_INSTANCES / io->nodes;
  if (per_node < 1)
    per_node = 1;
  return (id - 1) / per_node;
}

void
orc_instio_set_fleet (struct orc_instio *io, int fleet)
{
  if (fleet < 1)
    fleet = 1;
  if (fleet > ORC_MAX_INSTANCES)
    fleet = ORC_MAX_INSTANCES;
  io->fleet = fleet;
  /* online is NOT set here — it starts at 0 and grows only via
   * orc_instio_scale_to (which actually mounts the nodes). */
  if (atomic_load (&io->online) > fleet)
    atomic_store (&io->online, fleet);
}

int
orc_instio_per_node (const struct orc_instio *io)
{
  /* phase 4.3: partition the ONLINE fleet, not the max one */
  int online = atomic_load (&io->online);
  if (online < 1)
    online = io->fleet;
  int per_node = online / (io->nodes > 0 ? io->nodes : 1);

  return per_node < 1 ? 1 : per_node;
}

/* Phase 4.3: autoscaling.  TARGET is clamped to [1, fleet]; returns
 * the new online count (may be lower than TARGET when a mount
 * fails). */
int
orc_instio_scale_to (struct orc_instio *io, int target)
{
  if (target < 1)
    target = 1;
  if (target > io->fleet)
    target = io->fleet;

  /* scale up: mount the missing instances, lowest id first.
   * Skip nodes that already have a translator active (e.g. mounted
   * externally by install.sh): settrans <path> fails with EBUSY
   * when a translator is serving the node. */
  while (atomic_load (&io->online) < target)
    {
      int id = atomic_load (&io->online) + 1;
      char path[512];

      snprintf (path, sizeof path, "%s%d", io->base, id);
      if (io->mode == 0 && io->mount)
        {
          if (node_already_served (path))
            {
              /* already mounted externally — just count it */
              atomic_store (&io->online, id);
              continue;
            }
          if (mount_instance (io, path) < 0)
            break;                  /* mount failed: stop here */
        }
      atomic_store (&io->online, id);
    }

  /* scale down: detach the highest instances */
  while (atomic_load (&io->online) > target)
    {
      int id = atomic_load (&io->online);
      char path[512];

      if (io->mode == 0 && io->mount)
        {
          snprintf (path, sizeof path, "%s%d", io->base, id);
          unmount_instance (path);
        }
      atomic_store (&io->online, id - 1);
    }

  return atomic_load (&io->online);
}
