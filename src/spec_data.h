/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/* spec_data.h — embedded table of responses for the command
 * {"command": "spec", "name": ...} (reference standards, development
 * version).  Content generated from docs/standards/common-lisp/ of the
 * GNU AI repo (sources: the ANSI Common Lisp HyperSpec
 * https://www.lispworks.com/documentation/HyperSpec/Front/ and CLtL2
 * https://www.cs.cmu.edu/Groups/AI/html/cltl/cltl2.html). */

#ifndef ORC_SPEC_DATA_H
#define ORC_SPEC_DATA_H

#include <stddef.h>

/* Embedded JSON response for spec NAME; NULL if unknown.
 * LEN receives the length in bytes (without the final NUL). */
const char *orc_spec_response (const char *name, size_t *len);

#endif /* ORC_SPEC_DATA_H */
