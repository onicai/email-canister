// HTML's character references, such as "&amp;", "&#8217;" and "&#x2019;".

#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Room for the UTF-8 of any reference, two characters at most, and a NUL
#define HTML_REFERENCE_SIZE 9

// Reads the reference at `text`, which starts with its '&', as a browser reads
// it in text (the HTML standard, 13.2.5.72): some names, such as "&nbsp", and
// every number need no ';'. Writes what it stands for, valid UTF-8 and never
// empty, to `out`. Returns the length of the reference, or 0 when it is none
// and the '&' is text.
size_t html_reference(const char *text, size_t length,
                      char out[HTML_REFERENCE_SIZE]);

#ifdef __cplusplus
}
#endif
