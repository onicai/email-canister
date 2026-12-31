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

// Where the tag ends whose name ends at `i`: at the first '>' that is not in
// a quoted attribute value. A quote elsewhere, as in a name, quotes nothing
static inline size_t after_tag(const char *html, size_t i, size_t length) {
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

static inline size_t tag_name_length(const char *html, size_t i,
                                     size_t length) {
  const size_t start = i;
  while (i < length && !is_html_space(html[i]) && html[i] != '/' &&
         html[i] != '>')
    i++;
  return i - start;
}

// Where the end tag of the element `name` ends, from `i` on. Its content is
// text, in which only that tag means anything: no comment and no other tag
static inline size_t after_element(const char *html, size_t i, size_t length,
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
