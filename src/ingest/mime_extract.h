// Reads what the mailbox needs from a raw RFC 5322 message, with libetpan.
// C, so that it builds with the rest of the vendored parser.

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// All text is valid UTF-8 and owned by the summary
// A longer text/calendar part is not read
#define MAX_CALENDAR (64 * 1024)

typedef struct MimeSummary {
  char *subject;
  // "Name <address>", "Name <>" without a usable address, just the address,
  // or empty
  char *sender;
  char *sender_address;    // the address alone, or NULL without a usable one
  char *text;              // the readable body, capped for the search index
  char *calendar;          // the first text/calendar part, up to MAX_CALENDAR
  int64_t sent_at_seconds; // the Date header, 0 if absent or malformed
  uint32_t attachments;
} MimeSummary;

// Returns 0, or non-zero when the message cannot be parsed at all
int mime_extract(const char *data, size_t length, MimeSummary *out);

enum MimeField { MimeTo, MimeCc, MimeReplyTo };

// What is told of a message besides its summary, in the order of its parts. All
// text is valid UTF-8, and lives for the call only.
typedef struct MimeReader {
  void *context;
  // One text part, whole. Parts of one multipart/alternative have the same
  // `group`, and any other a group of its own. A message that is forwarded in
  // the text comes with a part before its own that names its sender and subject.
  void (*text)(void *context, int group, int html, const char *data,
               size_t length);
  // A part that is not text to read, attached messages among them. `name` is
  // NULL when it has none.
  void (*attachment)(void *context, const char *name, const char *type,
                     const char *subtype, size_t size);
  // "Name <address>", as MimeSummary's sender. NULL for each address after the
  // 50th of a field.
  void (*address)(void *context, enum MimeField field, const char *text);
} MimeReader;

// The same, with the parts and addresses for `reader`; the summary has no
// `text` then. What was told counts only when this returns 0.
int mime_read(const char *data, size_t length, MimeSummary *out,
              const MimeReader *reader);

// The days from 1970-01-01 to a date of the Gregorian calendar
int64_t days_from_civil(int64_t y, int m, int d);
void mime_summary_free(MimeSummary *summary);

#ifdef __cplusplus
}
#endif
