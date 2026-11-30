/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fuzz_orc.c — phase E6/D4 fuzz driver for the /orchestrate command
 * parser: every line of the input is one orc_parse() call.  Contract:
 * no crash; malformed input must produce ORC_CMD_INVALID, never a
 * signal. */

#define _GNU_SOURCE
#include "contract.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
main (int argc, char *argv[])
{
  if (argc != 2)
    {
      fprintf (stderr, "usage: %s <file>\n", argv[0]);
      return 2;
    }
  FILE *f = fopen (argv[1], "rb");
  if (!f)
    return 2;
  static char scratch[256 * 1024];
  struct orc_request req;
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;
  long parsed = 0, rejected = 0;
  while ((n = getline (&line, &cap, f)) > 0)
    {
      while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
        line[--n] = '\0';
      if (n == 0)
        continue;
      memset (&req, 0, sizeof req);
      orc_parse (line, (size_t) n, scratch, sizeof scratch, &req);
      if (req.command == ORC_CMD_INVALID)
        rejected++;
      else
        parsed++;
    }
  free (line);
  fclose (f);
  printf ("fuzz_orc: %ld parsed, %ld rejected, 0 crash\n", parsed, rejected);
  return 0;
}
