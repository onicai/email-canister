// The text of a mail as a reader of the webmail sees it, for a program that
// reads it in their place. It is hostile input: a sender can write a text that
// no reader sees and a program would take for theirs, so hidden text is left
// out, and counted. docs/design.md says what cannot be told. Nothing traps.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ingest {

struct Readable {
  std::string text; // valid UTF-8, with "\n" between its lines
  // The characters that were left out as no reader sees them, without spaces
  int64_t hidden{0};
  // The mail is too complex to be read to its end, or at all
  bool cut{false};
};

// The text of an HTML document as the webmail shows it: "- " before the items
// of a list, "> " before each line of a quote, " | " between the cells of a
// row, a link's address in <> after its text, and [Image: ...] for a picture
// that has a text. `html` is valid UTF-8.
Readable read_html(std::string_view html);

// The text of a mail that is plain text
Readable read_plain(std::string_view text);

// A text part of a mail, as MimeReader tells it
struct TextPart {
  int group{0};
  bool html{false};
  std::string text;
};

// The text of a mail's parts, put together as the webmail does: in their order,
// of each alternative the HTML when it has any. With any HTML, all is one HTML
// document.
Readable read_parts(const std::vector<TextPart> &parts);

// One line of at most `bytes`, and "..." where it goes on, without the
// characters no reader sees, as for a subject or a file's name
std::string read_line(std::string_view text, size_t bytes);

// The page `number`, from 1, of a text that is cut in pages of at most `bytes`,
// at the end of a line or a word where there is one. Sets `pages`, 1 for an
// empty text. Empty when there is no such page.
std::string page_of(const std::string &text, size_t bytes, uint64_t number,
                    uint64_t &pages);

} // namespace ingest
