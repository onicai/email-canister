// What a hostile message may cost the parser, and what it may put into the
// list of mail: src/ingest/mime_extract.c.

#include <string>
#include <sys/resource.h>

#include "mime_extract.h"
#include "support.h"

using namespace native;

namespace {

const std::string k_from = "From: Ann <ann@sender.example>\r\n";

// `item` again and again, folded
std::string folded(const std::string &item, int times) {
  std::string out;
  for (int i = 0; i < times; ++i)
    out += (i % 8 == 0 ? "\r\n " : "") + item;
  return out;
}

// A message with one part, which has `header`
std::string part(const std::string &header) {
  return k_from + "Content-Type: multipart/mixed; boundary=b\r\n\r\n--b\r\n" +
         header + "\r\n\r\nhello\r\n--b--\r\n";
}

// A message with one attached, which has `header`
std::string attached(const std::string &header) {
  return k_from + "Content-Type: message/rfc822\r\n\r\n" + header +
         "\r\n\r\nhello\r\n";
}

struct Parsed {
  bool ok;
  std::string subject, sender, address, text;
};

Parsed parse(const std::string &raw) {
  const auto string = [](const char *s) {
    return std::string(s == nullptr ? "" : s);
  };
  MimeSummary summary;
  if (mime_extract(raw.data(), raw.size(), &summary) != 0)
    return {false, "", "", "", ""};
  const Parsed parsed = {true, string(summary.subject), string(summary.sender),
                         string(summary.sender_address), string(summary.text)};
  mime_summary_free(&summary);
  return parsed;
}

// The text of a mail with this HTML body, its white space collapsed as in the
// list's preview
std::string html_text(const std::string &html) {
  const Parsed parsed =
      parse(k_from + "Content-Type: text/html; charset=utf-8\r\n\r\n" + html);
  std::string out;
  bool space = false;
  for (const char c : parsed.text) {
    if (c == ' ' || c == '\r' || c == '\n') {
      space = !out.empty();
      continue;
    }
    if (space) out += ' ';
    space = false;
    out += c;
  }
  return out;
}

// The most memory the process has had, in the unit of the system
long peak_memory() {
  rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  return usage.ru_maxrss;
}

} // namespace

void test_mime() {
  // Each makes the parser read the same text again for each of its items
  const std::string long_boundary(200000, 'b');
  std::string lines;
  for (int i = 0; i < 4000; ++i)
    lines += "\r\n--";
  const std::pair<std::string, std::string> costly[] = {
      {"sections without a first",
       part("Content-Type: text/plain" + folded(";a*1=x", 3000))},
      {"comments in parameters",
       part("Content-Type: text/plain" + folded(";a=(", 5000))},
      {"comments in a disposition",
       part("Content-Disposition: attachment" + folded(";filename=(", 5000))},
      {"comments in references", attached("References: " + folded("( ", 5000))},
      {"quotes in addresses", attached("Cc: a" + folded(",\\\"", 4000))},
      {"a group in addresses", attached("Cc: \"" + folded(",\\\"x", 1500) +
                                        "\":" + folded("a,", 1500))},
      {"a group before a long address",
       attached("Cc: \"" + folded(",\\\"x", 1000) + "\":<" +
                std::string(1900000, 'a'))},
      {"a group in a part of a digest",
       k_from +
           "Content-Type: multipart/digest; boundary=b\r\n\r\n--b\r\n"
           "X-A: b\r\n\r\nCc: \"" +
           folded(",\\\"x", 1500) + "\":<" + std::string(200000, 'a') +
           "\r\n\r\nhello\r\n--b--\r\n"},
      {"encoded words without an end",
       attached("Cc: " + folded("=?a?Q?,", 3000))},
      {"a long boundary",
       part("Content-Type: multipart/mixed; boundary=\"" + long_boundary +
            "\"\r\n\r\n--" + long_boundary + "\r\n\r\n" + lines)},
  };
  for (const auto &[what, raw] : costly) {
    check("a parse that takes too much work ends: " + what, !parse(raw).ok,
          "the message was parsed");
  }
  {
    const std::string test = "the next message has its own work";
    const Parsed next = parse(k_from + "Subject: Next\r\n\r\nhello\r\n");
    check(test, next.ok, "it was not parsed");
    expect_equal(test, next.subject, "Next");
  }
  for (const char *header : {"Content-Language: ", "Content-Type: a/b"}) {
    const std::string test = "a parse that ends early frees its memory";
    const bool language =
        std::string(header).find("Language") != std::string::npos;
    std::string list;
    for (int i = 0; i < 1500000; ++i)
      list += language ? ",aaaa" : ";a=b";
    const std::string raw = part(header + list);
    check(test, !parse(raw).ok, "the message was parsed");
    const long once = peak_memory();
    for (int i = 0; i < 5; ++i)
      parse(raw);
    check(test, peak_memory() < once + once / 2,
          std::string(header) + " leaves memory behind");
  }
  {
    const std::string test = "a large ordinary message is parsed";
    std::string to = "To: a@mail.example";
    for (int i = 0; i < 200; ++i)
      to += ",\r\n \"Person " + std::to_string(i) + "\" <p" +
            std::to_string(i) + "@mail.example>";
    std::string parts;
    for (int i = 0; i < 100; ++i)
      parts += "--b\r\nContent-Type: image/png; name*0*=utf-8''bild-%C3%A4;"
               "\r\n name*1=.png\r\nContent-Disposition: attachment\r\n\r\n" +
               std::string(10000, 'x') + "\r\n";
    const Parsed large = parse(
        k_from + to + "\r\nReferences:" + folded(" <1.abc@mail.example>", 300) +
        "\r\nSubject: Large\r\nContent-Type: multipart/mixed; "
        "boundary=b\r\n\r\n" +
        parts + "--b\r\n\r\n" + folded("------", 20000) + "\r\n--b--\r\n");
    check(test, large.ok, "it was not parsed");
    expect_equal(test, large.subject, "Large");
  }
  {
    const std::string test = "an encoded word ends with its header";
    const Parsed sender = parse("From: =?utf-8?q?Ann <ann@sender.example>\r\n"
                                "To: bob@mail.example\r\n\r\n"
                                "?= <eve@other.example>\r\n\r\nhello\r\n");
    check(test, sender.ok, "it was not parsed");
    expect_equal(test, sender.address, "ann@sender.example");
    const Parsed subject = parse(k_from + "To: =?utf-8?q?x\r\n\r\n"
                                          "?= <b@mail.example>\r\n"
                                          "Subject: from the body\r\n\r\n");
    check(test, subject.ok, "it was not parsed");
    check(test, subject.subject.empty(), "subject " + subject.subject);
    expect(test, subject.text, "from the body");
  }
  {
    const std::string test = "a header ends with its line";
    const Parsed last = parse("From: =?utf-8?q?Ann <ann@sender.example>\r\n");
    check(test, last.ok, "it was not parsed");
    expect_equal(test, last.address, "ann@sender.example");
    const Parsed quoted = parse("To: \"Bob\\\nSubject: Hi\" <b@mail.example>\n"
                                "\nhello\n");
    check(test, quoted.ok, "it was not parsed");
    expect_equal(test, quoted.subject, "Hi\" <b@mail.example>");
  }
  {
    const std::string test = "a folded encoded word is read";
    expect_equal(test,
                 parse(k_from + "Subject: =?utf-8?q?Gr=C3=BC?=\r\n"
                                " =?utf-8?q?=C3=9Fe?=\r\n\r\nhello\r\n")
                     .subject,
                 "Grüße");
  }
  {
    const std::string test = "a sender's address is UTF-8";
    expect_not(test, parse("From: Ann <\xff@sender.example>\r\n\r\nhi").sender,
               "\xff");
    expect_not(test, parse("From: <\xff@sender.example>\r\n\r\nhi").address,
               "\xff");
  }
  {
    const std::string test = "long header text is cut at a whole character";
    std::string umlauts;
    for (int i = 0; i < 2000; ++i)
      umlauts += "ü";
    const Parsed cut = parse("From: \"" + umlauts + "\" <ann@sender.example>" +
                             "\r\nSubject: x" + umlauts + "\r\n\r\nhello\r\n");
    check(test, cut.subject.size() > 2000 && cut.subject.size() <= 2048,
          std::to_string(cut.subject.size()) + " bytes of subject");
    expect_equal(test, cut.subject,
                 "x" + umlauts.substr(0, cut.subject.size() - 1));
    check(test, cut.subject.size() % 2 == 1, "half a character is left");
    check(test, cut.sender.size() <= 2048 + 23,
          std::to_string(cut.sender.size()) + " bytes of sender");
    expect_equal(test, cut.address, "ann@sender.example");
    const Parsed whole =
        parse(k_from + "Subject: " + umlauts + "\r\n\r\nhello\r\n");
    expect_equal(test, whole.subject, umlauts.substr(0, 2048));
    const Parsed no_address =
        parse("From: <" + std::string(400, 'a') + "@sender.example>\r\n\r\nhi");
    check(test, no_address.address.empty(), "an address of 400 bytes is kept");
    expect_equal(test,
                 parse("From: Ann <" + std::string(400, 'a') +
                       "@sender.example>\r\n\r\nhi")
                     .sender,
                 "Ann <>");
  }
  {
    // Each as a browser shows it
    const std::string bare = "<style>p > a { color: red }";
    const std::pair<std::string, std::string> shown[] = {
        // Comments
        {"a<!-- 96 > 95, the <b>base</b> colour -->b", "ab"},
        {"a <!-- one --> b <!-- > two --> c", "a b c"},
        {"a<!-->b", "ab"},
        {"a<!--->b", "ab"},
        {"a<!---->b", "ab"},
        {"a<!-- > --!>b", "ab"},
        {"a<!-- > -- > ->b--->c", "ac"},
        {"a<!-- <!-- > -->b", "ab"},
        {"a<!-- > never ends <p>b</p>", "a"},
        {"a<!--", "a"},
        {"a<!-- --", "a"},
        {"a<!-- --!", "a"},
        // Conditional comments
        {"a<!--[if mso]><p>office > b</p><![endif]-->c", "ac"},
        {"a <![if !mso]><p>others</p><![endif]> c", "a others c"},
        {"a <!--[if !mso]><!--><p>others</p><!--<![endif]--> c", "a others c"},
        // Other declarations
        {"<!DOCTYPE html><?xml version=\"1.0\"?>a</ no tag>b", "ab"},
        // Quoted attribute values
        {"<img alt=\"a > b\" src='c > d'>e", "e"},
        {"<a title = \"x > y\"href=z>e</a title=\">\">f", "e f"},
        {"<a title=x\"y>e", "e"},
        {"<a \"x>e", "e"},
        {"<a =\"x>e", "e"},
        {"<a b=>e", "e"},
        {"<br/>e<a b=\"never ends>f", "e"},
        // Elements whose content is not shown
        {"<head><title>The title &lt;</title></head>a", "a"},
        {"<TITLE>x</Title >a", "a"},
        {bare + "<!-- </style>a", "a"},
        {bare + "</style a=\">\">a", "a"},
        {"<script>if (a > b) '<!--'</script>a", "a"},
        {"<iframe>y</iframe><noembed>z</noembed>"
         "<noframes>w</noframes>a",
         "a"},
        {"<STYLE>x</styles></Style >a", "a"},
        {"a" + bare, "a"},
        {"a" + bare + "</style", "a"},
        {"<style type=\"text/css\"/>p {}</style>a", "a"},
        {"<noscript><p>a</p></noscript>", "a"},
        // A title that has no end tag does not take the mail after it
        {"<svg><title/><path d=\"M0 0\"/></svg>a", "a"},
        {"<svg><title>x</svg>a", "a"},
        {"<svg><svg></svg><title>x</svg><p>a</p>", "a"},
        {"<svg/><title>x</title>a", "a"},
        {"<math><title/></math><p>a</p>", "a"},
        {"<textarea><title>x</textarea><p>a</p>", "a"},
        {"<styled>a</styled><titles>b</titles>", "a b"},
        // No tags
        {"1 < 2 and 3 > 2 <3 <> </>.", "1 < 2 and 3 > 2 <3 <> ."},
        {"a <", "a <"},
        {"a </", "a </"},
        // Character references, decoded once and after the tags
        {"R&amp;D &lt;b&gt; &quot;x&apos;", "R&D <b> \"x'"},
        {"&amp;nbsp; &amp;#8217;", "&nbsp; &#8217;"},
        {"&am<!-- -->p;<b title=\"&gt;\">&l</b>t;", "&amp; &l t;"},
        {"&AElig;&zwnj;&CounterClockwiseContourIntegral;",
         "\u00C6\u200C\u2233"},
        {"&NotEqualTilde;", "\u2242\u0338"}, // two characters
        // Without a ';', where the standard lets it
        {"&copy 5 &ampnbsp; &notit; &notin; &noti", "© 5 &nbsp; ¬it; ∉ ¬i"},
        // No references: an empty text stands for the HTML as it is
        {"R&D & && &; &# &#; &#x; &#xg &nosuch; &hellip &a", ""},
        {"a &amp", "a &"},
        {"a &", "a &"},
        {"a &#", "a &#"},
        {"a &#x", "a &#x"},
        // Numbers
        {"&#8217;&#x2019;&#X2019;&#39;&#8217 &#x1F600;", "’’’'’ 😀"},
        {"&#0;&#x0;&#xD800;&#xDFFF;&#x110000;&#99999999999999999999;",
         "\uFFFD\uFFFD\uFFFD\uFFFD\uFFFD\uFFFD"},
        {"&#4294967361;", "\uFFFD"}, // 'A' in 32 bits
        {"&#" + std::string(5000, '0') + "65;", "A"},
        {"&#128;&#146;&#x9f;&#129;&#160;.", "€’Ÿ\u0081\u00A0."},
        {"&#x10FFFF;", "\U0010FFFF"},
        // A soft hyphen is not part of the word it can break
        {"wo&shy;rd wo\u00ADrd&#173;", "word word"},
    };
    for (const auto &[html, text] : shown)
      expect_equal("a reader's text of " + html, html_text(html),
                   text.empty() ? html : text);
  }
  {
    // The limit on the text counts what is decoded, and cuts no character
    const std::string test = "a long text of references";
    const size_t limit = 256 * 1024;
    std::string html = "a";
    for (size_t i = 0; i < limit; ++i)
      html += "&eacute;";
    std::string text = html_text(html);
    check(test, text.size() == limit - 1, "it is not cut where it is full");
    expect_equal(test, text.substr(text.size() - 2), "é");
    text = html_text(std::string(4 * limit, '&'));
    check(test, text == std::string(limit, '&'), "a bare & is not kept");
  }
}
