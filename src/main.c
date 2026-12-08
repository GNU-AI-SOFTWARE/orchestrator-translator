/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * main.c — Entry point of the verification build (non-Hurd POSIX).
 *
 * USAGE
 * -----
 *      orchestrator-translator --version
 *      orchestrator-translator --help
 *      orchestrator-translator [OPTIONS] < commands.jsonl
 *
 * On GNU/Hurd the binary is the trivfs translator mounted by
 * settrans (see main-hurd.c); everywhere else the same engine
 * runs over standard streams: one command line in, one response
 * line out.  This is how the whole orchestration is tested on
 * any POSIX system — the instances and the storage come from the
 * test transports (dir:, mem/dbexec), the code is the same.
 *
 * OPTIONS
 * -------
 *      --instances SPEC    node:/llm (default) or dir:<path>
 *      --neuron PATH       neuron translator binary (node mode)
 *      --no-mount          reuse already mounted instances
 *      --storage SPEC      db:/db (default), dbexec:<bin>, mem
 *      --conninfo STRING   passed to the dbexec child
 *
 * Transport failures are reported on stderr with the EIO they
 * stand for, and make the exit status 1; the loop itself never
 * stops (the engine retries on the next command).
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "orchestrate.h"
#include "storage.h"

static void
print_version (void)
{
    printf ("orchestrator-translator (GNU AI) %s\n", VERSION);
    printf ("License GPLv3+: GNU GPL version 3 or later"
            " <https://gnu.org/licenses/gpl.html>.\n");
    printf ("This is free software: you are free to change"
            " and redistribute it.\n");
    printf ("There is NO WARRANTY, to the extent permitted by law.\n");
}

static void
print_help (void)
{
    printf ("Usage: orchestrator-translator [OPTION]...\n");
    printf ("Coordination layer of the GNU AI stack.\n");
    printf ("\n");
    printf ("  -h, --help          display this help and exit\n");
    printf ("  -V, --version       output version information"
            " and exit\n");
    printf ("      --instances S   instance transport:"
            " node:/llm (default) | dir:<path>\n");
    printf ("      --nodes N       partition the fleet into N logical"
            " nodes (phase 4.1, default 1)\n");
    printf ("      --fleet M       fleet size in /llm nodes (phase 4.1,"
            " default 64)\n");
    printf ("      --min-instances N  autoscaling floor (phase 4.3, default 1)\n");
    printf ("      --max-instances N  autoscaling ceiling (phase 4.3,"
            " default fleet)\n");
    printf ("      --idle-timeout S   idle seconds before scale-down"
            " (phase 4.3, default 30)\n");
    printf ("      --no-autoscale     disable the idle scale-down"
            " (phase 4.3)\n");
    printf ("      --neuron PATH   neuron translator binary"
            " (node mode)\n");
    printf ("      --no-mount      do not settrans;"
            " reuse mounted instances\n");
    printf ("      --storage S     db:/db (default) | dbexec:<bin>"
            " | mem\n");
    printf ("      --conninfo STR  libpq string handed to the"
            " dbexec child\n");
    printf ("      --httpfs PATH   httpfs binary used by the"
            " fetch command\n");
    printf ("\n");
    printf ("On GNU/Hurd, the binary is the /orchestrate"
            " translator:\n");
    printf ("  settrans -a /orchestrate orchestrator-translator\n");
    printf ("Elsewhere it reads command lines on stdin and answers\n");
    printf ("one response line per command on stdout.\n");
    printf ("\n");
    printf ("Report bugs at"
        " <https://github.com/gnu-ai/orchestrator-translator/issues>.\n");
}

/* Parse a strictly numeric option value in [lo, hi]; anything else is
 * a hard error (atoi () would silently turn garbage into 0). */
static long long
opt_ll (const char *s, const char *opt, long long lo, long long hi)
{
    char *end;
    errno = 0;
    long long v = strtoll (s, &end, 10);

    if (errno != 0 || end == s || *end != '\0' || v < lo || v > hi)
        {
            fprintf (stderr, "orchestrator-translator: %s: invalid value"
                     " '%s' (want integer in [%lld, %lld])\n",
                     opt, s, lo, hi);
            exit (EXIT_FAILURE);
        }
    return v;
}

static int
opt_int (const char *s, const char *opt, int lo, int hi)
{
    return (int) opt_ll (s, opt, lo, hi);
}

/* Hand written option parsing, shared in spirit with the Hurd
 * entry point: no argp dependency, the same GNU answers. */
static bool
handle_options (int argc, char *argv[], struct orc_config *cfg)
{
    cfg->autoscale = true;      /* phase 4.3: on unless --no-autoscale */
    for (int i = 1; i < argc; i++)
        {
            if (strcmp (argv[i], "--version") == 0
                || strcmp (argv[i], "-V") == 0)
                {
                    print_version ();
                    return true;
                }
            if (strcmp (argv[i], "--help") == 0
                || strcmp (argv[i], "-h") == 0)
                {
                    print_help ();
                    return true;
                }
            if (strcmp (argv[i], "--no-mount") == 0)
                {
                    cfg->mount = false;
                    continue;
                }
            if (strcmp (argv[i], "--no-autoscale") == 0)
                {
                    /* no argument: must be tested BEFORE the
                     * "requires an argument" check below, otherwise a
                     * trailing --no-autoscale is rejected */
                    cfg->autoscale = false;
                    continue;
                }
            if (i + 1 >= argc)
                {
                    fprintf (stderr, "orchestrator-translator:"
                             " %s requires an argument\n", argv[i]);
                    exit (EXIT_FAILURE);
                }
            if (strcmp (argv[i], "--instances") == 0)
                cfg->instio = argv[++i];
            else if (strcmp (argv[i], "--nodes") == 0)
                cfg->nodes = opt_int (argv[++i], "--nodes", 1, 1024);
            else if (strcmp (argv[i], "--fleet") == 0)
                cfg->fleet = opt_int (argv[++i], "--fleet", 1, 4096);
            else if (strcmp (argv[i], "--min-instances") == 0)
                cfg->min_online = opt_int (argv[++i], "--min-instances",
                                           0, 4096);
            else if (strcmp (argv[i], "--max-instances") == 0)
                cfg->max_online = opt_int (argv[++i], "--max-instances",
                                           1, 4096);
            else if (strcmp (argv[i], "--idle-timeout") == 0)
                {
                    long long v = opt_ll (argv[++i], "--idle-timeout",
                                          0, 31536000LL);
                    cfg->idle_timeout = v;
                }
            else if (strcmp (argv[i], "--neuron") == 0)
                cfg->neuron_bin = argv[++i];
            else if (strcmp (argv[i], "--storage") == 0)
                cfg->storage = argv[++i];
            else if (strcmp (argv[i], "--conninfo") == 0)
                cfg->conninfo = argv[++i];
            else if (strcmp (argv[i], "--httpfs") == 0)
                cfg->httpfs = argv[++i];
            else
                {
                    fprintf (stderr, "orchestrator-translator:"
                             " unknown option %s\n", argv[i]);
                    exit (EXIT_FAILURE);
                }
        }
    return false;
}

int
main (int argc, char *argv[])
{
    struct orc_config cfg = { 0 };
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    int transport_failures = 0;

    cfg.mount = true;                        /* node mode default */
    cfg.nodes = 1;                           /* phase 4.1 default */
    cfg.fleet = 64;

    if (handle_options (argc, argv, &cfg))
        return EXIT_SUCCESS;

    if (orc_engine_init (&cfg) < 0)
        {
            fprintf (stderr, "orchestrator-translator: %s\n",
                     strerror (errno));
            return EXIT_FAILURE;
        }

    /* One command line in, one response line out: the same
     * engine the trivfs hooks run. */
    while ((n = getline (&line, &cap, stdin)) >= 0)
        {
            size_t len = (size_t) n;

            if (len > 0 && line[len - 1] == '\n')
                len--;
            if (orc_engine_process_line (line, len) < 0)
                {
                    fprintf (stderr,
                             "orchestrator-translator:"
                             " transport failure (EIO)\n");
                    transport_failures++;
                }
            else
                {
                    /* Phase 2 runs are asynchronous: the write of a
                     * descriptor answers "submitted".  The REPL is
                     * the verification face of the engine, so it
                     * waits for the run to finish and serves the
                     * final result line — the same contract the
                     * phase 1 tests assert. */
                    const char *resp = orc_engine_response ();

                    if (strstr (resp, "\"state\": \"submitted\"") != NULL)
                        {
                            for (int tries = 0; tries < 500; tries++)
                                {
                                    orc_engine_process_line (
                                        "{\"command\": \"result\"}",
                                        strlen ("{\"command\": \"result\"}"));
                                    resp = orc_engine_response ();
                                    if (strstr (resp, "\"state\": \"done\"")
                                        || strstr (resp,
                                                   "\"state\": \"failed\""))
                                        break;
                                    usleep (10000);
                                }
                        }
                    fwrite (resp, 1, orc_engine_response_len (), stdout);
                    fputc ('\n', stdout);
                    fflush (stdout);
                }
        }

    free (line);
    orc_engine_shutdown ();
    return transport_failures > 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}
