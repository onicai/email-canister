#include "mime_extract.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "charconv.h"
#include "clist.h"
#include "html_reference.h"
#include "mailimf.h"
#include "mailmime.h"
#include "mailmime_content.h"
#include "mailmime_decode.h"
#include "mmapstring.h"

#define MAX_TEXT (256 * 1024)
#define MAX_DEPTH 32
// Of a subject, and of a sender's name: a page of the list has up to 100
#define MAX_HEADER_TEXT 2048
// Of an address: a local part of 64, '@' and a domain of 255 (RFC 5321 4.5.3.1)
#define MAX_ADDRESS 320
// What the parser may do for one message (mailimf_work_start). A mail with 50
// attachments and 200 recipients takes about 55,000 steps, and all of them
// stay far below the instruction limit of a call.
#define MAX_WORK 5000000

typedef struct Text {
  char *data;
  size_t length;
  int truncated;
} Text;

static void text_append(Text *text, const char *data, size_t length) {
  if (text->data == NULL) {
    text->data = malloc(MAX_TEXT + 1);
    if (text->data == NULL) return;
  }
  size_t room = MAX_TEXT - text->length;
  if (length > room) {
    length = room;
    text->truncated = 1;
  }
  memcpy(text->data + text->length, data, length);
  text->length += length;
}

// The length of UTF-8 cut at `length`, without a character cut in half
static size_t whole_characters(const char *data, size_t length) {
  size_t start = length;
  while (start > 0 && ((unsigned char)data[start - 1] & 0xC0) == 0x80)
    start--;
  if (start == 0) return 0;
  const unsigned char lead = (unsigned char)data[--start];
  const size_t size = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
  return start + size <= length ? start + size : start;
}

// Ends the text with a NUL. Its soft hyphens go: a reader sees the word whole,
// and the search index would split it at each
static char *text_finish(Text *text) {
  if (text->data == NULL) return NULL;
  if (text->truncated)
    text->length = whole_characters(text->data, text->length);
  size_t kept = 0;
  for (size_t i = 0; i < text->length; i++) {
    if (i + 1 < text->length && memcmp(text->data + i, "\xC2\xAD", 2) == 0) i++;
    else text->data[kept++] = text->data[i];
  }
  text->length = kept;
  text->data[text->length] = '\0';
  return text->data;
}

static int is_html_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static int is_letter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// Where the tag or declaration that ends at the first '>' from `i` on ends
static size_t after_bracket(const char *html, size_t i, size_t length) {
  while (i < length && html[i] != '>')
    i++;
  return i < length ? i + 1 : length;
}

// Where the comment ends whose "<!--" ends at `i`, as a browser reads it: at
// "-->" or "--!>", at once for "<!-->" and "<!--->", and with the mail when it
// has no end
static size_t after_comment(const char *html, size_t i, size_t length) {
  if (i < length && html[i] == '>') return i + 1;
  if (i + 1 < length && html[i] == '-' && html[i + 1] == '>') return i + 2;
  for (; i + 2 < length; i++) {
    if (html[i] != '-' || html[i + 1] != '-') continue;
    if (html[i + 2] == '>') return i + 3;
    if (html[i + 2] == '!' && i + 3 < length && html[i + 3] == '>')
      return i + 4;
  }
  return length;
}

// Where the tag ends whose name ends at `i`: at the first '>' that is not in
// a quoted attribute value. A quote elsewhere, as in a name, quotes nothing
static size_t after_tag(const char *html, size_t i, size_t length) {
  while (i < length) {
    if (html[i] == '>') return i + 1;
    if (is_html_space(html[i]) || html[i] == '/') {
      i++;
      continue;
    }
    i++; // a name's first character, which may be any, '=' too
    while (i < length && !is_html_space(html[i]) && html[i] != '/' &&
           html[i] != '>' && html[i] != '=')
      i++;
    while (i < length && is_html_space(html[i]))
      i++;
    if (i == length || html[i] != '=') continue;
    i++;
    while (i < length && is_html_space(html[i]))
      i++;
    if (i < length && (html[i] == '"' || html[i] == '\'')) {
      const char quote = html[i++];
      while (i < length && html[i] != quote)
        i++;
      if (i < length) i++;
    } else {
      while (i < length && !is_html_space(html[i]) && html[i] != '>')
        i++;
    }
  }
  return length;
}

static size_t tag_name_length(const char *html, size_t i, size_t length) {
  const size_t start = i;
  while (i < length && !is_html_space(html[i]) && html[i] != '/' &&
         html[i] != '>')
    i++;
  return i - start;
}

static int is_named(const char *name, size_t length, const char *word) {
  return strlen(word) == length && strncasecmp(name, word, length) == 0;
}

// Whether the content of this element is text that a reader does not see, up to
// its end tag. A title is not here: see strip_html
static int is_unseen(const char *name, size_t length) {
  return is_named(name, length, "script") || is_named(name, length, "style") ||
         is_named(name, length, "iframe") ||
         is_named(name, length, "noembed") ||
         is_named(name, length, "noframes");
}

// Where the end tag of the element `name` ends, from `i` on. Its content is
// text, in which only that tag means anything: no comment and no other tag
static size_t after_element(const char *html, size_t i, size_t length,
                            const char *name, size_t name_length) {
  for (; i + 2 + name_length < length; i++) {
    if (html[i] != '<' || html[i + 1] != '/' ||
        strncasecmp(html + i + 2, name, name_length) != 0)
      continue;
    const size_t end = i + 2 + name_length;
    if (is_html_space(html[end]) || html[end] == '/' || html[end] == '>')
      return after_tag(html, end, length);
  }
  return length;
}

// Appends the text between two tags, its character references decoded, once.
// Each step appends something, so that it ends soon after the text is full
static void append_decoded(Text *out, const char *html, size_t length) {
  size_t i = 0;
  while (i < length && !out->truncated) {
    const size_t start = i;
    while (i < length && html[i] != '&')
      i++;
    text_append(out, html + start, i - start);
    if (i == length) return;
    char decoded[HTML_REFERENCE_SIZE];
    const size_t reference = html_reference(html + i, length - i, decoded);
    if (reference > 0) {
      text_append(out, decoded, strlen(decoded));
      i += reference;
    } else {
      text_append(out, "&", 1); // as in "R&D"
      i++;
    }
  }
}

// Keeps what a reader sees: no tags, no comments, no title and no content of
// the elements in is_unseen. What is a tag and where it ends is as in a browser
// (the HTML standard, 13.2.5), but for a script in a comment in a script, which
// ends the outer one. Each byte is read a fixed number of times, whatever the
// mail holds
static void strip_html(Text *out, const char *html, size_t length) {
  size_t i = 0;
  while (i < length) {
    const size_t start = i;
    while (i < length && html[i] != '<')
      i++;
    append_decoded(out, html + start, i - start);
    if (i == length) return;
    const char next = i + 1 < length ? html[i + 1] : '\0';
    if (next == '!' || next == '?') {
      // Conditional comments too: "<!--[if mso]> ... <![endif]-->" is one
      // comment, and "<![if !mso]>" hides only itself
      if (length - i >= 4 && memcmp(html + i, "<!--", 4) == 0)
        i = after_comment(html, i + 4, length);
      else i = after_bracket(html, i, length);
      continue; // the words on both sides are one word
    }
    const size_t name = i + (next == '/' ? 2 : 1);
    if (name < length && is_letter(html[name])) {
      const size_t name_length = tag_name_length(html, name, length);
      i = after_tag(html, name + name_length, length);
      if (next != '/' && is_unseen(html + name, name_length)) {
        i = after_element(html, i, length, html + name, name_length);
      } else if (next != '/' && is_named(html + name, name_length, "title")) {
        // Only the text up to the next tag, not up to "</title>": in a drawing,
        // a formula or a text box that may never come, and the mail be lost
        while (i < length && html[i] != '<')
          i++;
      }
      text_append(out, " ", 1);
    } else if (next == '/' && name < length) {
      i = after_bracket(html, i, length);
    } else {
      text_append(out, "<", 1); // as in "1 < 2"
      i++;
    }
  }
}

static char *copy_text(const char *text) {
  const size_t size = strlen(text) + 1;
  char *out = malloc(size);
  if (out != NULL) memcpy(out, text, size);
  return out;
}

static char *decode_header(const char *value) {
  size_t index = 0;
  char *decoded = NULL;
  if (mailmime_encoded_phrase_parse("utf-8", value, strlen(value), &index,
                                    "utf-8", &decoded) == MAILIMF_NO_ERROR) {
    if (strlen(decoded) > MAX_HEADER_TEXT)
      decoded[whole_characters(decoded, MAX_HEADER_TEXT)] = '\0';
    return decoded;
  }
  return NULL;
}

// The mailbox's address as UTF-8, which the parser does not check, or NULL
// when it has none or one too long to be an address
static char *read_address(const struct mailimf_mailbox *mailbox) {
  const char *raw = mailbox->mb_addr_spec;
  if (raw == NULL || strlen(raw) > MAX_ADDRESS) return NULL;
  char *utf8 = NULL;
  size_t length = 0;
  if (charconv_buffer("utf-8", "utf-8", raw, strlen(raw), &utf8, &length) !=
      MAIL_CHARCONV_NO_ERROR)
    return NULL;
  char *out = copy_text(utf8);
  charconv_buffer_free(utf8);
  return out;
}

// "Name <address>", or just the address. A name without an address keeps its
// "<>", so that an address in the name is not read as the sender's
static char *format_sender(const struct mailimf_mailbox *mailbox,
                           const char *address) {
  char *name =
      mailbox->mb_display_name ? decode_header(mailbox->mb_display_name) : NULL;
  if (address == NULL) address = "";
  size_t size = strlen(address) + (name ? strlen(name) : 0) + 4;
  char *out = malloc(size);
  if (out != NULL) {
    if (name != NULL && name[0] != '\0') {
      strcpy(out, name);
      strcat(out, " <");
      strcat(out, address);
      strcat(out, ">");
    } else {
      strcpy(out, address);
    }
  }
  free(name);
  return out;
}

int64_t days_from_civil(int64_t y, int m, int d) {
  y -= m <= 2;
  int64_t era = (y >= 0 ? y : y - 399) / 400;
  int64_t yoe = y - era * 400;
  int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

static int64_t epoch_seconds(const struct mailimf_date_time *date) {
  if (date->dt_month < 1 || date->dt_month > 12 || date->dt_day < 1 ||
      date->dt_day > 31 || date->dt_year < 1970 || date->dt_year > 9999) {
    return 0;
  }
  int zone = date->dt_zone; // +hhmm as a decimal number
  int zone_abs = zone < 0 ? -zone : zone;
  int64_t offset = (zone_abs / 100) * 3600 + (zone_abs % 100) * 60;
  int64_t seconds =
      days_from_civil(date->dt_year, date->dt_month, date->dt_day) * 86400 +
      date->dt_hour * 3600 + date->dt_min * 60 + date->dt_sec;
  seconds = zone < 0 ? seconds + offset : seconds - offset;
  // Before the epoch, as early on 1970-01-01 east of UTC, it is unknown too
  return seconds < 0 ? 0 : seconds;
}

static void read_fields(const struct mailimf_fields *fields, MimeSummary *out) {
  if (fields == NULL) return;
  for (clistiter *it = clist_begin(fields->fld_list); it != NULL;
       it = clist_next(it)) {
    const struct mailimf_field *field = clist_content(it);
    switch (field->fld_type) {
    case MAILIMF_FIELD_SUBJECT:
      if (out->subject == NULL) {
        out->subject = decode_header(field->fld_data.fld_subject->sbj_value);
      }
      break;
    case MAILIMF_FIELD_FROM: {
      const struct mailimf_mailbox_list *list =
          field->fld_data.fld_from->frm_mb_list;
      if (out->sender == NULL && list != NULL &&
          !clist_isempty(list->mb_list)) {
        const struct mailimf_mailbox *first =
            clist_content(clist_begin(list->mb_list));
        out->sender_address = read_address(first);
        out->sender = format_sender(first, out->sender_address);
      }
      break;
    }
    case MAILIMF_FIELD_ORIG_DATE:
      out->sent_at_seconds =
          epoch_seconds(field->fld_data.fld_orig_date->dt_date_time);
      break;
    default:
      break;
    }
  }
}

static int is_attachment(const struct mailmime *mime) {
  if (mime->mm_mime_fields == NULL) return 0;
  for (clistiter *it = clist_begin(mime->mm_mime_fields->fld_list); it != NULL;
       it = clist_next(it)) {
    const struct mailmime_field *field = clist_content(it);
    if (field->fld_type == MAILMIME_FIELD_DISPOSITION &&
        field->fld_data.fld_disposition->dsp_type->dsp_type ==
            MAILMIME_DISPOSITION_TYPE_ATTACHMENT) {
      return 1;
    }
  }
  return 0;
}

// The part's charset, or `absent` when it names none
static const char *charset_of(const struct mailmime_content *content,
                              const char *absent) {
  if (content != NULL && content->ct_parameters != NULL) {
    for (clistiter *it = clist_begin(content->ct_parameters); it != NULL;
         it = clist_next(it)) {
      const struct mailmime_parameter *parameter = clist_content(it);
      if (strcasecmp(parameter->pa_name, "charset") == 0) {
        return parameter->pa_value;
      }
    }
  }
  return absent;
}

// 0: neither. 1: text/plain. 2: text/html. 3: text/calendar, which carries an
// invitation by mail (RFC 6047 2.4) in any multipart, whatever its method=.
static int text_kind(const struct mailmime_content *content) {
  if (content == NULL) return 1; // RFC 2045 default
  if (content->ct_type->tp_type != MAILMIME_TYPE_DISCRETE_TYPE ||
      content->ct_type->tp_data.tp_discrete_type->dt_type !=
          MAILMIME_DISCRETE_TYPE_TEXT) {
    return 0;
  }
  if (strcasecmp(content->ct_subtype, "plain") == 0) return 1;
  if (strcasecmp(content->ct_subtype, "html") == 0) return 2;
  if (strcasecmp(content->ct_subtype, "calendar") == 0) return 3;
  return 0;
}

// A calendar unfolded in place, byte by byte, before its charset is read: a
// line break and the space or tab after it go (RFC 5545 3.1). A writer may
// fold inside a UTF-8 character, which the reader must restore; read as
// UTF-8 first, each half would become U+FFFD (docs/protocols.md, D32).
// Returns the new length.
static size_t unfold(char *s, size_t length) {
  size_t out = 0;
  for (size_t i = 0; i < length; ++i) {
    const size_t eol = s[i] == '\n'                                         ? 1
                       : s[i] == '\r' && i + 1 < length && s[i + 1] == '\n' ? 2
                                                                            : 0;
    if (eol > 0 && i + eol < length &&
        (s[i + eol] == ' ' || s[i + eol] == '\t')) {
      i += eol; // and the loop steps over the space
      continue;
    }
    s[out++] = s[i];
  }
  return out;
}

static void read_single(const struct mailmime *mime, Text *plain, Text *html,
                        MimeSummary *out) {
  int kind = text_kind(mime->mm_content_type);
  if (is_attachment(mime)) {
    out->attachments++;
    if (kind != 3) return; // an invitation is one also as an attachment
  }
  if (kind == 3 && out->calendar != NULL) return; // the first counts
  const struct mailmime_data *body = mime->mm_data.mm_single;
  if (kind == 0 || body == NULL || body->dt_type != MAILMIME_DATA_TEXT) return;

  // Encoded, a part is at most a little over three times its size
  if (kind == 3 && body->dt_data.dt_text.dt_length > 4 * MAX_CALENDAR) return;

  size_t index = 0;
  char *decoded = NULL;
  size_t decoded_length = 0;
  if (body->dt_encoded) {
    if (mailmime_part_parse(body->dt_data.dt_text.dt_data,
                            body->dt_data.dt_text.dt_length, &index,
                            body->dt_encoding, &decoded,
                            &decoded_length) != MAILIMF_NO_ERROR) {
      return;
    }
  }
  const char *bytes = decoded ? decoded : body->dt_data.dt_text.dt_data;
  size_t length = decoded ? decoded_length : body->dt_data.dt_text.dt_length;
  char *calendar = NULL;
  if (kind == 3) {
    calendar = malloc(length + 1);
    if (calendar == NULL) {
      if (decoded != NULL) mmap_string_unref(decoded);
      return;
    }
    memcpy(calendar, bytes, length);
    length = unfold(calendar, length);
    bytes = calendar;
  }

  char *utf8 = NULL;
  size_t utf8_length = 0;
  // iCalendar is in UTF-8 unless it says otherwise (RFC 5545 3.1.4, RFC 6047
  // 2.4)
  const char *charset =
      charset_of(mime->mm_content_type, kind == 3 ? "utf-8" : "us-ascii");
  if (charconv_buffer("utf-8", charset, bytes, length, &utf8, &utf8_length) ==
          MAIL_CHARCONV_NO_ERROR ||
      charconv_buffer("utf-8", "iso-8859-1", bytes, length, &utf8,
                      &utf8_length) == MAIL_CHARCONV_NO_ERROR) {
    if (kind == 3) {
      // Nothing after a NUL is read: no calendar has one
      if (utf8_length <= MAX_CALENDAR) out->calendar = copy_text(utf8);
    } else if (kind == 1) {
      text_append(plain, utf8, utf8_length);
      text_append(plain, "\n", 1);
    } else {
      strip_html(html, utf8, utf8_length);
    }
    charconv_buffer_free(utf8);
  }
  free(calendar);
  if (decoded != NULL) mmap_string_unref(decoded);
}

static void walk(const struct mailmime *mime, int depth, Text *plain,
                 Text *html, MimeSummary *out) {
  if (depth > MAX_DEPTH) return;
  switch (mime->mm_type) {
  case MAILMIME_SINGLE:
    read_single(mime, plain, html, out);
    break;
  case MAILMIME_MULTIPLE:
    for (clistiter *it = clist_begin(mime->mm_data.mm_multipart.mm_mp_list);
         it != NULL; it = clist_next(it)) {
      walk(clist_content(it), depth + 1, plain, html, out);
    }
    break;
  case MAILMIME_MESSAGE:
    if (depth == 0) {
      read_fields(mime->mm_data.mm_message.mm_fields, out);
      if (mime->mm_data.mm_message.mm_msg_mime != NULL) {
        walk(mime->mm_data.mm_message.mm_msg_mime, depth + 1, plain, html, out);
      }
    } else {
      out->attachments++; // an attached message is not part of this one's text
    }
    break;
  default:
    break;
  }
}

int mime_extract(const char *data, size_t length, MimeSummary *out) {
  memset(out, 0, sizeof *out);
  size_t index = 0;
  struct mailmime *mime = NULL;
  mailimf_work_start(MAX_WORK);
  int result = mailmime_parse(data, length, &index, &mime);
  if (result != MAILIMF_NO_ERROR) {
    mailimf_work_start(SIZE_MAX);
    return result;
  }

  Text plain = {NULL, 0, 0};
  Text html = {NULL, 0, 0};
  walk(mime, 0, &plain, &html, out);
  mailmime_free(mime);

  if (plain.length > 0) {
    out->text = text_finish(&plain);
    free(html.data);
  } else {
    out->text = text_finish(&html);
    free(plain.data);
  }
  // Without the work a header is not read, and the summary would lack it
  result = mailimf_work(0);
  mailimf_work_start(SIZE_MAX);
  if (result != MAILIMF_NO_ERROR) mime_summary_free(out);
  return result;
}

void mime_summary_free(MimeSummary *summary) {
  free(summary->subject);
  free(summary->sender);
  free(summary->sender_address);
  free(summary->text);
  free(summary->calendar);
  memset(summary, 0, sizeof *summary);
}
