/* search.h - Gmail-style search queries compiled to IMAP SEARCH
 *
 *   word "exact phrase"      full text (headers + body)
 *   from: to: cc: bcc: subject: body: list: filename:
 *   is:unread is:read is:starred is:flagged is:answered is:replied
 *   is:draft is:deleted is:important
 *   has:attachment has:invite has:nouserlabels(ignored)
 *   after:/since: before:/until: on: date:   (YYYY-MM-DD, DD.MM.YYYY, today ...)
 *   newer_than:7d older_than:2w             (d, w, m, y)
 *   larger:5M smaller:100k                  (k, M, G)
 *   in:FOLDER  in:anywhere / in:all         search scope
 *   -term / NOT term, a OR b, ( ... ) grouping, AND is implicit
 */
#ifndef HOOPOE_SEARCH_H
#define HOOPOE_SEARCH_H

#include "util.h"

typedef struct {
    char *criteria;    /* IMAP SEARCH key (without CHARSET), e.g. "FROM {5}..." */
    char *gmail_raw;   /* original query minus in: terms, for X-GM-RAW */
    char *folder;      /* in:FOLDER scope, or NULL for the current folder */
    int all_folders;   /* in:anywhere */
    strlist terms;     /* plain words/phrases for highlighting */
    char *error;
} search_query;

int search_parse(const char *q, search_query *out); /* 0 ok, -1 error */
void search_query_free(search_query *q);

#endif
