/* SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org> */

/*
 * scheme.h — Commandes de /orchestrate en syntaxe Scheme (R7RS).
 *
 * Une ligne qui commence par '(' est une S-expression, pas du JSON :
 *   (status)                          — les commandes sans argument
 *   (spec "r7rs")  (spec #:name "r7rs")
 *   (fetch "https://…")  (fetch #:url "…")
 *   (replay 1)  (replay #:run_id 1)
 *   (run #:instances 1 #:topologies ("2,4,1") #:input (0.5 0.3)
 *        #:aggregate mean)
 *
 * Mêmes commandes, mêmes mots-clés que le JSON (avec le préfixe '#:'
 * des keywords R7RS), mêmes bornes : une violation reste une réponse
 * "invalid" lisible, jamais un crash.
 */

#ifndef ORC_SCHEME_H
#define ORC_SCHEME_H

#include "contract.h"

#include <stddef.h>

/* Parse une commande Scheme.  Retourne :
 *   1  si la ligne est une S-expression valide (req rempli),
 *   0  si la ligne ne commence pas par '(' (laisser lire le JSON),
 *  -1  si la S-expression est invalide (req->command = ORC_CMD_INVALID,
 *      req->invalid et req->invalid_detail positionnés). */
int orc_parse_scheme (const char *line, size_t len,
                      char *scratch, size_t scratch_cap,
                      struct orc_request *req);

#endif /* ORC_SCHEME_H */
