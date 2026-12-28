/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * scheme.h — /orchestrate commands in Scheme syntax (R7RS).
 *
 * A line starting with '(' is an S-expression, not JSON:
 *   (status)                          — argument-less commands
 *   (spec "lisp")  (spec #:name "lisp")
 *   (fetch "https://…")  (fetch #:url "…")
 *   (replay 1)  (replay #:run_id 1)
 *   (run #:instances 1 #:topologies ("2,4,1") #:input (0.5 0.3)
 *        #:aggregate mean)
 *
 * Same commands, same keywords as JSON (with the '#:' prefix of
 * R7RS keywords), same bounds: a violation stays a readable
 * "invalid" response, never a crash.
 */

#ifndef ORC_SCHEME_H
#define ORC_SCHEME_H

#include "contract.h"

#include <stddef.h>

/* Parse a Scheme command.  Returns:
 *   1  if the line is a valid S-expression (req filled),
 *   0  if the line does not start with '(' (let JSON be read),
 *  -1  if the S-expression is invalid (req->command = ORC_CMD_INVALID,
 *      req->invalid and req->invalid_detail set). */
int orc_parse_scheme (const char *line, size_t len,
                      char *scratch, size_t scratch_cap,
                      struct orc_request *req);

#endif /* ORC_SCHEME_H */
