# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

# The unit tests run the real engine on any POSIX system:
# test_contract (the frozen contract and the wire formats),
# test_engine (a full run over the dir: instance transport with
# the mem storage twin of /db).  test_cli.sh checks the GNU base
# commands, test_orchestrate.sh runs the protocol end to end over
# the verification binary, and test_pg.sh plays the phase 1
# acceptance scenario (2 and 8 instances) against a disposable
# PostgreSQL cluster through the real data-base-translator,
# skipping (77) when the tools are not available.

AM_CPPFLAGS = -I$(top_srcdir)/src
AM_CFLAGS = $(C23_CFLAGS) -Wall -Wextra

TESTS = test_contract test_engine test_shard test_cli.sh \
        test_orchestrate.sh test_pg.sh fuzz.sh \
        test_agent.sh test_agent_e2e.sh test_scriptable.sh test_scheme.sh test_security.sh test_security2.sh test_shard_big_e2e.sh test_shard_llm_e2e.sh test_multinode_e2e.sh test_queue_e2e.sh test_autoscale_e2e.sh test_canary_e2e.sh test_autolearn_e2e.sh

check_PROGRAMS = test_contract test_engine test_shard fuzz_orc

test_contract_SOURCES = test_contract.c
test_contract_LDADD = $(top_builddir)/src/liborchcore.a -lm

test_engine_SOURCES = test_engine.c
test_engine_LDADD = $(top_builddir)/src/liborchcore.a -lm

test_shard_SOURCES = test_shard.c
test_shard_LDADD = $(top_builddir)/src/liborchcore.a -lm

fuzz_orc_SOURCES = fuzz_orc.c
fuzz_orc_LDADD = $(top_builddir)/src/liborchcore.a -lm

EXTRA_DIST = test_cli.sh test_orchestrate.sh test_pg.sh fuzz.sh \
        test_agent.sh test_agent_e2e.sh test_scriptable.sh test_scheme.sh test_security.sh test_security2.sh test_shard_big_e2e.sh test_shard_llm_e2e.sh test_multinode_e2e.sh llm-stub.sh test_autolearn_e2e.sh
