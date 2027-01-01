// Where the pieces of an HTML document begin and end, as a browser reads them
// (the HTML standard, 13.2.5): for the search index (mime_extract.c) and for a
// mail as text (readable.cpp). C and C++. Each byte is read a fixed number of
// times.

#pragma once

#include <stddef.h>
#include <strings.h>

static inline int is_html_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static inline int is_letter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// Where the tag or declaration that ends at the first '>' from `i` on ends
static inline size_t after_bracket(const char *html, size_t i, size_t length) {
  while (i < length && html[i] != '>')
    i++;
  return i < length ? i + 1 : length;
}

// Where the comment ends whose "<!--" ends at `i`, as a browser reads it: at
// "-->" or "--!>", at once for "<!-->" and "<!--->", and with the mail when it
// has no end
static inline size_t after_comment(const char *html, size_t i, size_t length) {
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

// An attribute, by where its name and its value are; without a value, both
// ends of it are the same
struct HtmlAttribute {
  size_t name, name_end;
  size_t value, value_end;
};

// Reads the next attribute of the tag from `*i` on and moves `*i` past it, or
// returns 0 and moves `*i` past the tag's end: the first '>' that is not in a
// quoted value. A quote elsewhere, as in a name, quotes nothing. `*slash` is
// whether the last thing before the end was a "/", as in "<br/>".
static inline int next_attribute(const char *html, size_t *i, size_t length,
                                 struct HtmlAttribute *out, int *slash) {
  size_t at = *i;
  while (at < length && (is_html_space(html[at]) || html[at] == '/'))
    *slash = html[at++] == '/';
  if (at == length || html[at] == '>') {
    *i = at < length ? at + 1 : length;
    return 0;
  }
  *slash = 0;
  out->name = at++; // its first character may be any, '=' too
  while (at < length && !is_html_space(html[at]) && html[at] != '/' &&
         html[at] != '>' && html[at] != '=')
    at++;
  out->name_end = at;
  while (at < length && is_html_space(html[at]))
    at++;
  out->value = out->value_end = at;
  if (at < length && html[at] == '=') {
    at++;
    while (at < length && is_html_space(html[at]))
      at++;
    const char quote = at < length ? html[at] : '\0';
    if (quote == '"' || quote == '\'') {
      out->value = ++at;
      while (at < length && html[at] != quote)
        at++;
      out->value_end = at;
      if (at < length) at++;
    } else {
      out->value = at;
      while (at < length && !is_html_space(html[at]) && html[at] != '>')
        at++;
      out->value_end = at;
    }
  }
  *i = at;
  return 1;
}

// Where the tag ends whose name ends at `i`
static inline size_t after_tag(const char *html, size_t i, size_t length) {
  struct HtmlAttribute attribute;
  int slash = 0;
  while (next_attribute(html, &i, length, &attribute, &slash)) {
  }
  return i;
}

static inline size_t tag_name_length(const char *html, size_t i,
                                     size_t length) {
  const size_t start = i;
  while (i < length && !is_html_space(html[i]) && html[i] != '/' &&
         html[i] != '>')
    i++;
  return i - start;
}

// Whether the tag at `i`, or the end tag with `slash`, is of the element `name`
static inline int is_tag(const char *html, size_t i, size_t length,
                         const char *name, size_t name_length, size_t slash) {
  const size_t at = i + 1 + slash;
  if (at + name_length >= length || html[i] != '<' ||
      (slash && html[i + 1] != '/') ||
      strncasecmp(html + at, name, name_length) != 0)
    return 0;
  const char next = html[at + name_length];
  return is_html_space(next) || next == '/' || next == '>';
}

// Where the end tag of the element `name` begins, from `i` on, or the length.
// Its content is text, in which only that tag means anything: no comment and no
// other tag. In a script, one in a "<!--" is the end of a script in the text
// when there is the start of one before it (the HTML standard, 13.2.5.15 on)
static inline size_t end_of_content(const char *html, size_t i, size_t length,
                                    const char *name, size_t name_length) {
  const int script = name_length == 6 && strncasecmp(name, "script", 6) == 0;
  int comment = 0;
  int inner = 0;
  for (; i < length; i++) {
    if (script && comment && i + 2 < length && html[i] == '-' &&
        html[i + 1] == '-' && html[i + 2] == '>') {
      comment = inner = 0;
    } else if (html[i] != '<') {
      continue;
    } else if (is_tag(html, i, length, name, name_length, 1)) {
      if (!inner) return i;
      inner = 0;
    } else if (script && !comment && i + 3 < length && html[i + 1] == '!' &&
               html[i + 2] == '-' && html[i + 3] == '-') {
      comment = 1;
      i++; // its dashes may be those of the end too
    } else if (comment && is_tag(html, i, length, name, name_length, 0)) {
      inner = 1;
    }
  }
  return length;
}

// Where that end tag ends
static inline size_t after_element(const char *html, size_t i, size_t length,
                                   const char *name, size_t name_length) {
  const size_t end = end_of_content(html, i, length, name, name_length);
  return end == length ? length
                       : after_tag(html, end + 2 + name_length, length);
}
