#include "html_reference.h"

#include <string.h>

#define REPLACEMENT 0xFFFD
#define MAX_NAME 32        // "CounterClockwiseContourIntegral;"
#define MAX_UNTERMINATED 6 // of the names that need no ';', as "middot"
#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

// Sorted by name. A name that needs no ';' is here with and without it
static const struct Name {
  const char *name, *text;
} names[] = {
#include "html_names.inc"
};

// 0x80 to 0x9F are read as windows-1252; 0 where that has no character
static const unsigned short windows_1252[32] = {
    0x20AC, 0,      0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0,      0x017D, 0,
    0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0,      0x017E, 0x0178};

static const char *text_of(const char *name, size_t length) {
  size_t low = 0, high = COUNT(names);
  while (low < high) {
    const size_t middle = low + (high - low) / 2;
    const char *candidate = names[middle].name;
    const int order = strncmp(name, candidate, length);
    if (order == 0 && candidate[length] == '\0') return names[middle].text;
    if (order > 0) low = middle + 1;
    else high = middle;
  }
  return NULL;
}

static void put_utf8(char *out, unsigned int cp) {
  const size_t size = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
  out[size] = '\0';
  for (size_t i = size - 1; i > 0; i--) {
    out[i] = (char)(0x80 | (cp & 0x3F));
    cp >>= 6;
  }
  out[0] = (char)(size == 1 ? cp : (0xF00 >> size) | cp);
}

// The value of a digit, 16 or more when it is none
static unsigned int digit(char c) {
  if (c >= '0' && c <= '9') return (unsigned int)(c - '0');
  if (c >= 'a' && c <= 'f') return (unsigned int)(c - 'a') + 10;
  if (c >= 'A' && c <= 'F') return (unsigned int)(c - 'A') + 10;
  return 16;
}

static size_t numeric(const char *text, size_t length, char *out) {
  size_t i = 2; // after "&#"
  const int hex = i < length && (text[i] == 'x' || text[i] == 'X');
  const unsigned int base = hex ? 16 : 10;
  if (hex) i++;
  const size_t first = i;
  unsigned int cp = 0;
  for (; i < length && digit(text[i]) < base; i++)
    if (cp <= 0x10FFFF) cp = cp * base + digit(text[i]);
  if (i == first) return 0;
  if (i < length && text[i] == ';') i++;

  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
    cp = REPLACEMENT;
  else if (cp >= 0x80 && cp <= 0x9F && windows_1252[cp - 0x80] != 0)
    cp = windows_1252[cp - 0x80];
  put_utf8(out, cp);
  return i;
}

static int is_name_character(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9');
}

size_t html_reference(const char *text, size_t length,
                      char out[HTML_REFERENCE_SIZE]) {
  if (length > 1 && text[1] == '#') return numeric(text, length, out);
  const char *name = text + 1;
  size_t size = 0;
  while (size + 1 < length && size < MAX_NAME && is_name_character(name[size]))
    size++;
  const char *found = NULL;
  if (size + 1 < length && name[size] == ';') found = text_of(name, ++size);
  // Else the longest name that needs none: "&notit;" is "&not" and "it;"
  if (found == NULL) {
    if (size > MAX_UNTERMINATED) size = MAX_UNTERMINATED;
    while (size > 1 && (found = text_of(name, size)) == NULL)
      size--;
  }
  if (found == NULL) return 0;
  strcpy(out, found);
  return 1 + size;
}
