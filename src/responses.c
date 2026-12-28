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
#include "contract_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
const char *
orc_invalid_reason (enum orc_invalid reason)
{
  switch (reason)
    {
    case ORC_INVALID_LINE:   return "line";
    case ORC_INVALID_JSON:   return "json";
    case ORC_INVALID_FIELD:  return "field";
    case ORC_INVALID_TYPE:   return "type";
    case ORC_INVALID_VALUE:  return "value";
    case ORC_INVALID_KEY:    return "key";
    case ORC_INVALID_TOOLONG: return "toolong";
    }
  return "line";
}
/* ---------------------------------------------------------------------
 *  Response builders
 * ------------------------------------------------------------------- */

size_t
orc_response_invalid (char *buf, size_t cap,
                      enum orc_invalid reason, const char *detail)
{
  const char *r = detail != NULL && detail[0] != '\0'
                    ? detail : orc_invalid_reason (reason);
  /* SECURITY: the detail is an input-derived key name and may contain
   * a quote — escape it so the response stays one valid JSON line.
   * The detail is bounded to 31 chars by set_detail, so 192 bytes
   * cover the worst case (every char as \u00XX).  Bytes that do not
   * form a valid UTF-8 sequence are replaced by \uFFFD: echoing
   * them raw would make the response line invalid UTF-8. */
  char esc[192];
  size_t n = 0;

  for (const unsigned char *p = (const unsigned char *) r;
       *p != '\0' && n + 7 < sizeof esc; p++)
    {
      unsigned char c = *p;

      switch (c)
        {
        case '"':  esc[n++] = '\\'; esc[n++] = '"';  break;
        case '\\': esc[n++] = '\\'; esc[n++] = '\\'; break;
        default:
          if (c < 0x20)
            n += (size_t) snprintf (esc + n, sizeof esc - n, "\\u%04x", c);
          else if (c < 0x80)
            esc[n++] = (char) c;
          else
            {
              /* validate the UTF-8 sequence starting at p */
              int sl = 0;

              if (c >= 0xC2 && c <= 0xDF)
                sl = (p[1] & 0xC0) == 0x80 ? 2 : 0;
              else if (c == 0xE0)
                sl = (p[1] >= 0xA0 && p[1] <= 0xBF
                      && (p[2] & 0xC0) == 0x80) ? 3 : 0;
              else if (c >= 0xE1 && c <= 0xEC)
                sl = ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) ? 3 : 0;
              else if (c == 0xED)
                sl = (p[1] >= 0x80 && p[1] <= 0x9F
                      && (p[2] & 0xC0) == 0x80) ? 3 : 0;
              else if (c >= 0xEE && c <= 0xEF)
                sl = ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) ? 3 : 0;
              else if (c == 0xF0)
                sl = (p[1] >= 0x90 && p[1] <= 0xBF && (p[2] & 0xC0) == 0x80
                      && (p[3] & 0xC0) == 0x80) ? 4 : 0;
              else if (c >= 0xF1 && c <= 0xF3)
                sl = ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80
                      && (p[3] & 0xC0) == 0x80) ? 4 : 0;
              else if (c == 0xF4)
                sl = (p[1] >= 0x80 && p[1] <= 0x8F && (p[2] & 0xC0) == 0x80
                      && (p[3] & 0xC0) == 0x80) ? 4 : 0;
              if (sl > 0)
                {
                  memcpy (esc + n, p, (size_t) sl);
                  n += (size_t) sl;
                  p += sl - 1;
                }
              else
                n += (size_t) snprintf (esc + n, sizeof esc - n, "\\uFFFD");
            }
          break;
        }
    }
  esc[n] = '\0';
  {
    int m = snprintf (buf, cap, "{\"invalid\": \"%s\"}", esc);

    return m < 0 || (size_t) m >= cap ? 0 : (size_t) m;
  }
}

size_t
orc_response_empty (char *buf, size_t cap)
{
  int n = snprintf (buf, cap, "{\"empty\": true}");

  return n < 0 || (size_t) n >= cap ? 0 : (size_t) n;
}
