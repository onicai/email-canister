#include "mime_extract.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "charconv.h"
#include "clist.h"
#include "html_reference.h"
#include "html_scan.h"
#include "mailimf.h"
#include "mailmime.h"
#include "mailmime_content.h"
#include "mailmime_decode.h"
#include "mmapstring.h"

#define MAX_TEXT (256 * 1024)
#define MAX_DEPTH 32
#define MAX_FORWARDED 10 // in one another, as in the webmail
// Of a subject, and of a sender's name: a page of the list has up to 100
#define MAX_HEADER_TEXT 2048
// Of an address: a local part of 64, '@' and a domain of 255 (RFC 5321 4.5.3.1)
#define MAX_ADDRESS 320
// What the parser may do for one message (mailimf_work_start). A mail with 50
// attachments and 200 recipients takes about 55,000 steps, and all of them
// stay far below the instruction limit of a call.
#define MAX_WORK 5000000
// Of each of To, Cc and Reply-To, that a reader is told in full
#define MAX_ADDRESSES 50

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

// Ends the text with a NUL
static char *text_finish(Text *text) {
  if (text->data == NULL) return NULL;
  if (text->truncated)
    text->length = whole_characters(text->data, text->length);
  text->data[text->length] = '\0';
  return text->data;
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

// The field of an address list, as its reader is told it
typedef struct Addresses {
  const MimeReader *reader; // or NULL
  enum MimeField field;
  int told;
} Addresses;

static void tell_mailbox(const struct mailimf_mailbox *mailbox,
                         Addresses *out) {
  if (mailbox == NULL) return;
  if (++out->told > MAX_ADDRESSES) {
    out->reader->address(out->reader->context, out->field, NULL);
    return;
  }
  char *address = read_address(mailbox);
  char *text = format_sender(mailbox, address);
  if (text != NULL)
    out->reader->address(out->reader->context, out->field, text);
  free(text);
  free(address);
}

// The addresses of a list, and those in its groups
static void tell_addresses(const struct mailimf_address_list *list,
                           Addresses *out) {
  if (out->reader == NULL || list == NULL) return;
  for (clistiter *it = clist_begin(list->ad_list); it != NULL;
       it = clist_next(it)) {
    const struct mailimf_address *address = clist_content(it);
    if (address->ad_type == MAILIMF_ADDRESS_MAILBOX) {
      tell_mailbox(address->ad_data.ad_mailbox, out);
      continue;
    }
    const struct mailimf_group *group = address->ad_data.ad_group;
    if (group == NULL || group->grp_mb_list == NULL) continue;
    for (clistiter *member = clist_begin(group->grp_mb_list->mb_list);
         member != NULL; member = clist_next(member))
      tell_mailbox(clist_content(member), out);
  }
}

static void read_fields(const struct mailimf_fields *fields, MimeSummary *out,
                        const MimeReader *reader) {
  if (fields == NULL) return;
  Addresses to = {reader, MimeTo, 0}, cc = {reader, MimeCc, 0},
            reply_to = {reader, MimeReplyTo, 0};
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
    case MAILIMF_FIELD_TO:
      tell_addresses(field->fld_data.fld_to->to_addr_list, &to);
      break;
    case MAILIMF_FIELD_CC:
      tell_addresses(field->fld_data.fld_cc->cc_addr_list, &cc);
      break;
    case MAILIMF_FIELD_REPLY_TO:
      tell_addresses(field->fld_data.fld_reply_to->rt_addr_list, &reply_to);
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

// Whether it is inline, or nothing is said of it
static int is_inline(const struct mailmime *mime) {
  if (mime->mm_mime_fields == NULL) return 1;
  for (clistiter *it = clist_begin(mime->mm_mime_fields->fld_list); it != NULL;
       it = clist_next(it)) {
    const struct mailmime_field *field = clist_content(it);
    if (field->fld_type == MAILMIME_FIELD_DISPOSITION)
      return field->fld_data.fld_disposition->dsp_type->dsp_type ==
             MAILMIME_DISPOSITION_TYPE_INLINE;
  }
  return 1;
}

// A parameter of the part's type, or `absent` when it has none by that name
static const char *type_parameter(const struct mailmime_content *content,
                                  const char *name, const char *absent) {
  if (content != NULL && content->ct_parameters != NULL) {
    for (clistiter *it = clist_begin(content->ct_parameters); it != NULL;
         it = clist_next(it)) {
      const struct mailmime_parameter *parameter = clist_content(it);
      if (strcasecmp(parameter->pa_name, name) == 0) {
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

// What the walk over a message's parts fills
typedef struct Walk {
  Text plain, html;
  MimeSummary *out;
  const MimeReader *reader; // or NULL
  int groups;               // the text parts and alternatives seen
  int forwarded;            // in how many messages in this one the part is
  int report;               // the message reports on another, which it has
} Walk;

// A multipart that names no boundary has no parts, and is a text
static int is_multipart(const struct mailmime_type *type) {
  return type->tp_type == MAILMIME_TYPE_COMPOSITE_TYPE &&
         type->tp_data.tp_composite_type->ct_type ==
             MAILMIME_COMPOSITE_TYPE_MULTIPART;
}

static const char *type_name(const struct mailmime_type *type) {
  if (is_multipart(type)) return "multipart";
  if (type->tp_type != MAILMIME_TYPE_DISCRETE_TYPE) return "message";
  switch (type->tp_data.tp_discrete_type->dt_type) {
  case MAILMIME_DISCRETE_TYPE_TEXT:
    return "text";
  case MAILMIME_DISCRETE_TYPE_IMAGE:
    return "image";
  case MAILMIME_DISCRETE_TYPE_AUDIO:
    return "audio";
  case MAILMIME_DISCRETE_TYPE_VIDEO:
    return "video";
  case MAILMIME_DISCRETE_TYPE_APPLICATION:
    return "application";
  default:
    return type->tp_data.tp_discrete_type->dt_extension;
  }
}

// The size of a part's content: exact but for quoted-printable, which is
// counted as it was sent
static size_t content_size(const struct mailmime_data *body) {
  if (body == NULL || body->dt_type != MAILMIME_DATA_TEXT) return 0;
  const char *data = body->dt_data.dt_text.dt_data;
  const size_t length = body->dt_data.dt_text.dt_length;
  if (!body->dt_encoded || body->dt_encoding != MAILMIME_MECHANISM_BASE64)
    return length;
  size_t digits = 0;
  for (size_t i = 0; i < length; i++)
    if (is_letter(data[i]) || (data[i] >= '0' && data[i] <= '9') ||
        data[i] == '+' || data[i] == '/')
      digits++;
  return digits * 3 / 4;
}

// The file name in the part's Content-Disposition, or `absent`
static const char *disposition_filename(const struct mailmime_fields *fields,
                                        const char *absent) {
  if (fields == NULL) return absent;
  for (clistiter *it = clist_begin(fields->fld_list); it != NULL;
       it = clist_next(it)) {
    const struct mailmime_field *field = clist_content(it);
    if (field->fld_type != MAILMIME_FIELD_DISPOSITION) continue;
    const clist *parameters = field->fld_data.fld_disposition->dsp_parms;
    for (clistiter *p = clist_begin(parameters); p != NULL; p = clist_next(p)) {
      const struct mailmime_disposition_parm *parameter = clist_content(p);
      if (parameter->pa_type == MAILMIME_DISPOSITION_PARM_FILENAME)
        return parameter->pa_data.pa_filename;
    }
  }
  return absent;
}

// Tells the reader of a part that is not read as text
static void read_attachment(struct mailmime *mime, const Walk *walk) {
  if (walk->reader == NULL) return;
  const char *raw =
      disposition_filename(mime->mm_mime_fields,
                           type_parameter(mime->mm_content_type, "name", NULL));
  char *name = raw != NULL ? decode_header(raw) : NULL;
  const struct mailmime_content *content = mime->mm_content_type;
  const int message = mime->mm_type == MAILMIME_MESSAGE;
  const char *type =
      message || content == NULL ? "message" : type_name(content->ct_type);
  const char *subtype =
      message || content == NULL ? "rfc822" : content->ct_subtype;
  walk->reader->attachment(walk->reader->context, name, type, subtype,
                           message ? mime->mm_length
                                   : content_size(mime->mm_data.mm_single));
  free(name);
}

// Writes the character at `out`, and returns its length
static size_t put_utf8(char *out, unsigned int cp) {
  size_t n = 0;
  if (cp < 0x80) {
    out[n++] = (char)cp;
    return n;
  }
  if (cp < 0x800) {
    out[n++] = (char)(0xC0 | (cp >> 6));
  } else if (cp < 0x10000) {
    out[n++] = (char)(0xE0 | (cp >> 12));
    out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
  } else {
    out[n++] = (char)(0xF0 | (cp >> 18));
    out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
  }
  out[n++] = (char)(0x80 | (cp & 0x3F));
  return n;
}

// Decodes, for the reader, the charsets that charconv_buffer() lacks and the
// webmail has: UTF-16, and those that browsers refuse and show as one U+FFFD.
// Returns the text, or NULL when it is none of them or there is no memory
static char *decode_other(const char *charset, const char *bytes, size_t length,
                          size_t *decoded) {
  static const char *const refused[] = {"iso-2022-kr", "csiso2022kr",
                                        "iso-2022-cn", "iso-2022-cn-ext",
                                        "hz-gb-2312",  "replacement"};
  for (size_t i = 0; i < sizeof refused / sizeof *refused; i++)
    if (strcasecmp(charset, refused[i]) == 0) {
      char *out = malloc(4);
      *decoded = out != NULL && length > 0 ? put_utf8(out, 0xFFFD) : 0;
      return out;
    }
  const int any = strcasecmp(charset, "utf-16") == 0 ||
                  strcasecmp(charset, "utf16") == 0 ||
                  strcasecmp(charset, "utf_16") == 0;
  int big = strcasecmp(charset, "utf-16be") == 0;
  if (!any && !big && strcasecmp(charset, "utf-16le") != 0) return NULL;
  // Two bytes become three at most, and one may be left
  char *out = malloc(length / 2 * 3 + 4);
  if (out == NULL) return NULL;
  size_t n = 0;
  const unsigned char *s = (const unsigned char *)bytes;
  if (any) big = length >= 2 && s[0] == 0xFE && s[1] == 0xFF;
  unsigned int high = 0; // the first half of a pair
  for (size_t i = 0; i + 1 < length; i += 2) {
    const unsigned int unit = (unsigned int)s[i + !big] << 8 | s[i + big];
    if (i == 0 && unit == 0xFEFF) continue; // it tells the order of the bytes
    if (high != 0 && unit >= 0xDC00 && unit < 0xE000) {
      n += put_utf8(out + n,
                    0x10000 + ((high - 0xD800) << 10) + (unit - 0xDC00));
      high = 0;
      continue;
    }
    if (high != 0) n += put_utf8(out + n, 0xFFFD);
    high = unit >= 0xD800 && unit < 0xDC00 ? unit : 0;
    if (high == 0)
      n += put_utf8(out + n, unit >= 0xDC00 && unit < 0xE000 ? 0xFFFD : unit);
  }
  if (high != 0 || length % 2 != 0) n += put_utf8(out + n, 0xFFFD);
  *decoded = n;
  return out;
}

// The charset that an HTML text names in a <meta> tag among its first 1024
// bytes, as the webmail looks for it. Empty when there is none or it is no name,
// and for UTF-16, in which the tag could not be read.
static void html_charset(const char *html, size_t length, char *out,
                         size_t size) {
  static const char word[] = "charset";
  const size_t word_length = sizeof word - 1;
  out[0] = '\0';
  if (length > 1024) length = 1024;
  int in_meta = 0;
  for (size_t i = 0; i < length; i++) {
    if (html[i] == '>') in_meta = 0;
    if (length - i >= 5 && strncasecmp(html + i, "<meta", 5) == 0) in_meta = 1;
    if (!in_meta || length - i < word_length ||
        strncasecmp(html + i, word, word_length) != 0)
      continue;
    size_t at = i + word_length;
    while (at < length && is_html_space(html[at]))
      at++;
    if (at == length || html[at] != '=') continue;
    at++;
    while (at < length && is_html_space(html[at]))
      at++;
    if (at < length && (html[at] == '"' || html[at] == '\'')) at++;
    while (at < length && is_html_space(html[at]))
      at++;
    const size_t from = at;
    int is_name = 1;
    while (at < length && !is_html_space(html[at]) &&
           (html[at] == '\0' || strchr("\"';>", html[at]) == NULL)) {
      if (!isalnum((unsigned char)html[at]) &&
          (html[at] == '\0' || strchr("-_.:", html[at]) == NULL))
        is_name = 0;
      at++;
    }
    if (at == from) continue;
    if (!is_name || at - from >= size) return;
    memcpy(out, html + from, at - from);
    out[at - from] = '\0';
    if (strncasecmp(out, "utf-16", 6) == 0 ||
        strncasecmp(out, "utf_16", 6) == 0 || strncasecmp(out, "utf16", 5) == 0)
      out[0] = '\0';
    return;
  }
}

// Converts a text to UTF-8 for the reader, as browsers and the webmail do:
// Latin-1 is Windows-1252, and a text in no known charset is UTF-8, or
// Windows-1252 when it is not valid as UTF-8. Returns whether it did.
static int convert_for_reader(const char *charset, const char *bytes,
                              size_t length, char **utf8, size_t *utf8_length) {
  static const char *const wider[][2] = {
      {"iso-8859-1", "windows-1252"}, {"iso8859-1", "windows-1252"},
      {"iso_8859-1", "windows-1252"}, {"latin1", "windows-1252"},
      {"iso-8859-9", "windows-1254"}, {"iso8859-9", "windows-1254"},
      {"iso_8859-9", "windows-1254"}, {"latin5", "windows-1254"}};
  for (size_t i = 0; i < sizeof wider / sizeof *wider; i++)
    if (strcasecmp(charset, wider[i][0]) == 0) charset = wider[i][1];
  if (strcasecmp(charset, "us-ascii") != 0 && strcasecmp(charset, "ascii") != 0)
    if (charconv_buffer("utf-8", charset, bytes, length, utf8, utf8_length) ==
        MAIL_CHARCONV_NO_ERROR)
      return 1;
  if (charconv_buffer("utf-8", "utf-8", bytes, length, utf8, utf8_length) !=
      MAIL_CHARCONV_NO_ERROR)
    return 0;
  // Only what is valid stays as it is
  if (*utf8_length == length && memcmp(*utf8, bytes, length) == 0) return 1;
  charconv_buffer_free(*utf8);
  return charconv_buffer("utf-8", "windows-1252", bytes, length, utf8,
                         utf8_length) == MAIL_CHARCONV_NO_ERROR;
}

// `group` is the alternative that the part is in, or 0
static void read_single(struct mailmime *mime, int group, Walk *walk) {
  Text *plain = &walk->plain, *html = &walk->html;
  MimeSummary *out = walk->out;
  int kind = text_kind(mime->mm_content_type);
  if (walk->reader != NULL && mime->mm_content_type != NULL &&
      is_multipart(mime->mm_content_type->ct_type))
    kind = 1;
  const int file = is_attachment(mime);
  if (file || kind == 0 || kind == 3) read_attachment(mime, walk);
  if (kind == 3 && walk->forwarded) return; // not to this one's reader
  if (file) {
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
  const char *charset = type_parameter(mime->mm_content_type, "charset",
                                       kind == 3 ? "utf-8" : "us-ascii");
  char named[32] = ""; // by the HTML itself
  if (walk->reader != NULL && kind == 2 &&
      type_parameter(mime->mm_content_type, "charset", "")[0] == '\0')
    html_charset(bytes, length, named, sizeof named);
  if (named[0] != '\0') charset = named;
  // A label may have spaces around it
  char label[32] = "";
  const size_t from = strspn(charset, " \t");
  size_t to = strlen(charset);
  while (to > from && (charset[to - 1] == ' ' || charset[to - 1] == '\t'))
    to--;
  if (to - from < sizeof label) memcpy(label, charset + from, to - from);
  size_t other_length = 0;
  char *other = walk->reader != NULL && kind != 3
                    ? decode_other(label, bytes, length, &other_length)
                    : NULL;
  if (other != NULL) {
    walk->reader->text(walk->reader->context,
                       group != 0 ? group : ++walk->groups, kind == 2, other,
                       other_length);
    free(other);
  } else if (walk->reader != NULL && kind != 3
                 ? convert_for_reader(label, bytes, length, &utf8, &utf8_length)
                 : charconv_buffer("utf-8", charset, bytes, length, &utf8,
                                   &utf8_length) == MAIL_CHARCONV_NO_ERROR ||
                       charconv_buffer("utf-8", "iso-8859-1", bytes, length,
                                       &utf8, &utf8_length) ==
                           MAIL_CHARCONV_NO_ERROR) {
    if (kind == 3) {
      // Nothing after a NUL is read: no calendar has one
      if (utf8_length <= MAX_CALENDAR) out->calendar = copy_text(utf8);
    } else if (walk->reader != NULL) {
      walk->reader->text(walk->reader->context,
                         group != 0 ? group : ++walk->groups, kind == 2, utf8,
                         utf8_length);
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

static int is_alternative(const struct mailmime *mime) {
  return mime->mm_content_type != NULL &&
         strcasecmp(mime->mm_content_type->ct_subtype, "alternative") == 0;
}

// Whether a part of it, at any depth but in no other message, is a report of a
// delivery or of abuse. The message in such a one is evidence, and not text
static int has_report(const struct mailmime *mime, int depth) {
  if (depth > MAX_DEPTH) return 0;
  const struct mailmime_content *content = mime->mm_content_type;
  if (content != NULL && content->ct_subtype != NULL &&
      strcmp(type_name(content->ct_type), "message") == 0 &&
      (strcasecmp(content->ct_subtype, "delivery-status") == 0 ||
       strcasecmp(content->ct_subtype, "feedback-report") == 0))
    return 1;
  if (mime->mm_type == MAILMIME_MESSAGE && depth == 0 &&
      mime->mm_data.mm_message.mm_msg_mime != NULL)
    return has_report(mime->mm_data.mm_message.mm_msg_mime, depth + 1);
  if (mime->mm_type != MAILMIME_MULTIPLE) return 0;
  for (clistiter *it = clist_begin(mime->mm_data.mm_multipart.mm_mp_list);
       it != NULL; it = clist_next(it))
    if (has_report(clist_content(it), depth + 1)) return 1;
  return 0;
}

// Whether the webmail shows the message in this one with its text
static int is_forwarded(const struct mailmime *mime, const Walk *walk) {
  if (walk->reader == NULL || walk->report || !is_inline(mime) ||
      walk->forwarded == MAX_FORWARDED ||
      mime->mm_data.mm_message.mm_msg_mime == NULL)
    return 0;
  if (mime->mm_mime_fields == NULL) return 1;
  for (clistiter *it = clist_begin(mime->mm_mime_fields->fld_list); it != NULL;
       it = clist_next(it)) {
    const struct mailmime_field *field = clist_content(it);
    if (field->fld_type != MAILMIME_FIELD_TRANSFER_ENCODING) continue;
    const int encoding = field->fld_data.fld_encoding->enc_type;
    if (encoding == MAILMIME_MECHANISM_BASE64 ||
        encoding == MAILMIME_MECHANISM_QUOTED_PRINTABLE)
      return 0;
  }
  return 1;
}

static void walk_parts(struct mailmime *mime, int depth, int group, Walk *walk);

// Tells the reader who wrote the message in this one, and then of its parts
static void read_forwarded(struct mailmime *mime, int depth, Walk *walk) {
  MimeSummary summary;
  memset(&summary, 0, sizeof summary);
  read_fields(mime->mm_data.mm_message.mm_fields, &summary, NULL);
  Text head = {NULL, 0, 0};
  const char *lines[] = {"From: ", summary.sender,
                         "\nSubject: ", summary.subject, "\n"};
  for (size_t i = 0; i < sizeof lines / sizeof *lines; i++)
    if (lines[i] != NULL) text_append(&head, lines[i], strlen(lines[i]));
  if (head.data != NULL)
    walk->reader->text(walk->reader->context, ++walk->groups, 0, head.data,
                       head.length);
  free(head.data);
  mime_summary_free(&summary);
  const int report = walk->report;
  walk->report = has_report(mime, 0);
  walk->forwarded++;
  walk_parts(mime->mm_data.mm_message.mm_msg_mime, depth + 1, 0, walk);
  walk->forwarded--;
  walk->report = report;
}

static void walk_parts(struct mailmime *mime, int depth, int group,
                       Walk *walk) {
  if (depth > MAX_DEPTH) return;
  switch (mime->mm_type) {
  case MAILMIME_SINGLE:
    read_single(mime, group, walk);
    break;
  case MAILMIME_MULTIPLE:
    if (is_alternative(mime)) group = ++walk->groups;
    for (clistiter *it = clist_begin(mime->mm_data.mm_multipart.mm_mp_list);
         it != NULL; it = clist_next(it)) {
      walk_parts(clist_content(it), depth + 1, group, walk);
    }
    break;
  case MAILMIME_MESSAGE:
    if (depth == 0) {
      read_fields(mime->mm_data.mm_message.mm_fields, walk->out, walk->reader);
      if (mime->mm_data.mm_message.mm_msg_mime != NULL) {
        walk_parts(mime->mm_data.mm_message.mm_msg_mime, depth + 1, group,
                   walk);
      }
    } else if (is_forwarded(mime, walk)) {
      read_forwarded(mime, depth, walk);
    } else {
      // An attached message is not part of this one's text
      walk->out->attachments++;
      read_attachment(mime, walk);
    }
    break;
  default:
    break;
  }
}

int mime_extract(const char *data, size_t length, MimeSummary *out) {
  return mime_read(data, length, out, NULL);
}

int mime_read(const char *data, size_t length, MimeSummary *out,
              const MimeReader *reader) {
  memset(out, 0, sizeof *out);
  size_t index = 0;
  struct mailmime *mime = NULL;
  mailimf_work_start(MAX_WORK);
  int result = mailmime_parse(data, length, &index, &mime);
  if (result != MAILIMF_NO_ERROR) {
    mailimf_work_start(SIZE_MAX);
    return result;
  }

  Walk walk = {{NULL, 0, 0}, {NULL, 0, 0}, out, reader, 0, 0, 0};
  walk.report = reader != NULL && has_report(mime, 0);
  walk_parts(mime, 0, 0, &walk);
  mailmime_free(mime);

  if (walk.plain.length > 0) {
    out->text = text_finish(&walk.plain);
    free(walk.html.data);
  } else {
    out->text = text_finish(&walk.html);
    free(walk.plain.data);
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
