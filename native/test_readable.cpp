// A mail as an agent reads it: the text that a reader of the webmail sees, and
// nothing that a sender hides from them (src/ingest/readable.h), and who may
// read it (mail_of_agent).

#include <cstdint>
#include <string>
#include <vector>

#include "api.h"
#include "ic_api.h"
#include "readable.h"
#include "support.h"

using namespace native;

namespace {

// Lists every case that fails, and then ends the run
class Cases {
public:
  explicit Cases(std::string test) : test_(std::move(test)) {}
  void equal(const std::string &what, const std::string &got,
             const std::string &wanted) {
    if (got != wanted)
      failed_ +=
          "\n--- " + what + "\ngot:    [" + got + "]\nwanted: [" + wanted + "]";
  }
  void done() const { check(test_, failed_.empty(), failed_); }

private:
  std::string test_;
  std::string failed_;
};

std::string text_of(const std::string &html) {
  return ingest::read_html(html).text;
}

struct Case {
  std::string html;
  std::string text;
};

void test_text() {
  Cases cases("an HTML mail as text");
  for (const auto &[html, text] : std::vector<Case>{
           {"<p>One</p><p>Two</p>", "One\n\nTwo"},
           {"One<br>Two<br><br>Three", "One\nTwo\n\nThree"},
           {"<div>One</div><div>Two</div>", "One\nTwo"},
           {"  a \n b&nbsp;&nbsp;c ", "a b c"},
           {"foo<b>bar</b>baz", "foobarbaz"},
           {"foo<!-- x -->bar", "foobar"},
           {"1 < 2 &amp; 3 &gt; 2 &eacute;", "1 < 2 & 3 > 2 \u00e9"},
           {"<ul><li>One<li>Two<ul><li>Three</ul></ul>End",
            "- One\n- Two\n\n  - Three\n\nEnd"},
           {"Said:<blockquote>One<br>Two</blockquote>Me",
            "Said:\n\n> One\n> Two\n\nMe"},
           {"<table><tr><td>a</td><td>b</td></tr><tr><td>c<td>d</table>",
            "a | b\nc | d"},
           {"<table><tr><td></td><td>b</td></tr></table>", "b"},
           {"<a href=\"https://a.example/x?a=1&copy=2\">Here</a>",
            "Here <https://a.example/x?a=1&copy=2>"},
           {"<a href=\"https://a.example/\">https://a.example/</a>",
            "https://a.example/"},
           {"<a href=\"https://a.example\">a.example</a>", "a.example"},
           {"<a href=\"https://evil.example\">https://bank.example</a>",
            "https://bank.example <https://evil.example>"},
           {"<a href=\"javascript:x\">Here</a>", "Here"},
           {"<a href=\"https://a.example\"></a>x", "x"},
           {"<img src=x alt=\"A cat\"><img width=1 height=1 alt=spy>",
            "[Image: A cat]"},
           {"<pre>a\n  b\n\nc</pre>", "a\n  b\n\nc"},
           {"<h1>Title</h1>Text<hr>More", "Title\n\nText\n\n---\n\nMore"},
           {"<textarea><b>x</b></textarea>", "<b>x</b>"},
           {"", ""},
           {"<p>", ""},
           {"<", "<"},
           {"a</", "a</"},
           {"a<b", "a"},
       })
    cases.equal(html, text_of(html), text);
  cases.done();
}

// Each shows "seen" and hides "secret"
void test_hidden() {
  const std::vector<std::string> hides = {
      "<p style=\"display:none\">secret</p>seen",
      "<p style=\"DISPLAY : NONE !important\">secret</p>seen",
      "<p style=\"display/**/:/**/none\">secret</p>seen",
      "<p style=\"d\\69splay:no\\6e e\">secret</p>seen",
      "<p style=\"display&#58;none\">secret</p>seen",
      "<p style='x:\";display:block\";display:none'>secret</p>seen",
      "<p style=\"background:url(;);display:none\">secret</p>seen",
      "<p style=\"display:none;display:bogus\">secret</p>seen",
      "<p style=\"display:none;display:blo ck\">secret</p>seen",
      "<p style=\"display:none!important;display:block\">secret</p>seen",
      "<p style=\"display:var(--x)\">secret</p>seen",
      "<p style=\"visibility:hidden\">secret</p>seen",
      "<p style=\"visibility:hidden\"><b style=\"visibility:visible\">seen</b>"
      "secret</p>",
      "<p style=\"opacity:0\">secret</p>seen",
      "<p style=\"opacity:.3\"><b style=\"opacity:20%\">secret</b></p>seen",
      "<p style=\"font-size:0\">secret</p>seen",
      "<p style=\"font-size:1px\">secret</p>seen",
      "<p style=\"font:0/0 a\">secret</p>seen",
      "<p style=\"font-size:0;font:16px\">secret</p>seen",
      "<p style=\"font-size:calc(1px - 1px)\">secret</p>seen",
      "<p style=\"font-size:0\">secret<b style=\"font-size:14px\">seen</b></p>",
      "<p style=\"font-size:0\"><b style=\"font-size:5em\">secret</b></p>seen",
      "<p style=\"color:#fff\">secret</p>seen",
      "<p style=\"color:white\">secret</p>seen",
      "<p style=\"color:#fefefe\">secret</p>seen",
      "<p style=\"color:rgb(100%,100%,100%)\">secret</p>seen",
      "<p style=\"color:hsl(0 0% 100%)\">secret</p>seen",
      "<p style=\"color:rgba(0,0,0,.02)\">secret</p>seen",
      "<p style=\"color:transparent\">secret</p>seen",
      "<p style=\"color:oklch(1 0 0)\">secret</p>seen",
      "<p style=\"-webkit-text-fill-color:#fff\">secret</p>seen",
      "<font color=white>secret</font>seen",
      "<font color=\"#fffffg\">secret</font>seen",
      "<div style=\"background:#000;color:#fff\">seen"
      "<b style=\"color:#000\">secret</b></div>",
      "<table bgcolor=333333><tr><td><font color=\"#333\">secret</font>"
      "<font color=white>seen</font></table>",
      "<p style=\"color:#fff;background:#000 junk\">secret</p>seen",
      "<p style=\"color:#fff;background:rgb(0 0,0)\">secret</p>seen",
      "<p style=\"color:#fff;background:url(https://a.example/x)\">secret</p>"
      "seen",
      "<p style=\"color:#fff;background:linear-gradient(#000)\">secret</p>seen",
      "<p style=\"max-height:0;overflow:hidden\">secret</p>seen",
      "<p style=\"width:0px;overflow:hidden\">secret</p>seen",
      "<p style=\"position:absolute;left:-9999px\">secret</p>seen",
      "<p style=\"position:absolute;top:calc(0px - 9999px)\">secret</p>seen",
      "<p style=\"text-indent:-9999px\">secret</p>seen",
      "<p style=\"margin:0 0 0 -99em\">secret</p>seen",
      "<p style=\"clip:rect(0,0,0,0);position:absolute\">secret</p>seen",
      "<p style=\"clip-path:inset(50%)\">secret</p>seen",
      "<p style=\"transform:scale(0)\">secret</p>seen",
      "<p style=\"transform:translateX(-200vw)\">secret</p>seen",
      "<p style=\"filter:opacity(0%)\">secret</p>seen",
      "<p hidden>secret</p>seen",
      "<dialog>secret</dialog>seen",
      "<div popover>secret</div>seen",
      "<title>secret</title>seen",
      "<script>secret</script>seen",
      "<style>secret</style>seen",
      "<noscript>secret</noscript>seen",
      "<template>secret<p>secret</p></template>seen",
      "<iframe>secret</iframe>seen",
      "<select><option>secret</select>seen",
      "<video>secret</video>seen",
      "<svg><title>secret</title><text>seen</text></svg>",
      "<svg><style>secret</style><desc><p>secret</p></desc></svg>seen",
      "<!-- secret -->seen",
      "<!--[if mso]>secret<![endif]-->seen",
      "<img alt=secret style=\"display:none\">seen",
      "<body style=\"color:#fff\">secret<p style=\"color:#000\">seen</p>",
      // Where a browser ends an element, and where it does not
      "<p hidden>secret<div>seen</div>",
      "<div hidden>secret</span>secret</b></p>secret</div>seen",
      "<span hidden><div>secret</span>secret</div></span>seen",
      "<p><b style=\"display:none\">secret</p><p>secret</b>seen",
      "<b style=\"display:none\"><p style=\"display:none\">secret</b>secret</p>"
      "seen",
      "<table><tr><td hidden>secret<td>seen</table>",
      "<table><tr><b style=\"display:none\"><td>x</table>secret</b>seen",
      "<table><tr><td><b style=\"display:none\">secret</td><td>seen</table>",
      "<ul><li hidden>secret<li>seen</ul>",
      "<div style=\"visibility:hidden\"><td style=\"visibility:visible\">"
      "secret</div>seen",
      "<div style=\"visibility:hidden\"><x-y style=\"visibility:visible\">"
      "secret</x-y></div>seen",
      "<div style=\"visibility:hidden\"><svg><foreignobject>"
      "<p style=\"visibility:visible\">secret</p></foreignobject></svg></div>"
      "seen",
      "<div hidden style=\"color:red\" STYLE=\"display:block\">secret</div>"
      "seen",
      "<p style=\"display:none\" style=\"display:block\">secret</p>seen",
  };
  Cases cases("hidden text is left out");
  for (const std::string &html : hides) {
    // The table's "x" is hidden here and not in a browser: that way round
    const ingest::Readable read = ingest::read_html(html);
    cases.equal(html, read.text, "seen");
  }
  cases.equal(
      "hidden characters are counted, spaces not",
      std::to_string(ingest::read_html("<p hidden>a b\u00e9c</p>d").hidden),
      "4");
  cases.done();
}

// The same by a style sheet: "seen" and "secret" are the classes
void test_style_sheets() {
  const std::string body = "<p class=\"a b\">secret</p><p>seen</p>";
  const std::vector<std::string> hides = {
      ".a{display:none}",
      ".A, .a{display:none}",
      "p.a.b{display:none}",
      "p[class~=b]{display:none}",
      "p[class='a b']{display:none}",
      "body .a{display:none}",
      "body>.a{display:none}",
      "html .b{display:none}",
      ".\\61{display:none}",
      "<!-- .a{display:none} -->",
      "@import 'x';.a{display:none}",
      "@font-face{x:y}.a{display:none}",
      "@media screen{.a{display:none}}",
      "@media all and (min-width:300px){.a{display:none}}",
      "@media (hover:hover){.a{display:none}}",
      "@media (prefers-color-scheme:light){.a{display:none}}",
      "@supports (display:grid){.a{display:none}}",
      ".a{display:none}p{display:block}",
      ".a{display:none!important}p.a.b{display:block}",
      ".a{display:none}.a:hover{display:block}",
      ".a{display:none}.a::before{display:block}",
      ".a{display:none}.a,:::x{display:block}",
      ".a{display:none}.a,.b:bogus{display:block}",
      ".a{display:none}.a >{display:block}",
      ".a{display:none}@media print{.a{display:block}}",
      ".a{display:none}@media and{.a{display:block}}",
      ".a{display:none}@media (max-width:480px){.a{display:block!important}}",
      ".a{display:none}@keyframes x{from{display:block}}",
      ".a{display:none}} .a{display:block}",
      ".a:not(.z){display:none}",
      "p:first-child{display:none}",
      "x-y + .a{display:none}",
      "@media screen{@media all{.a{display:none}}}",
      "body{.a{display:none}}",
      ".a{&{display:none}}",
      ".a{color:red;background:url(}.a{x);display:none}",
      "p{color:#fff}p.z{color:#fff}p{color:#000}.a{color:#fff}",
  };
  Cases cases("a style sheet hides text");
  for (const std::string &css : hides) {
    cases.equal(css, text_of("<style>" + css + "</style>" + body), "seen");
    cases.equal("after the text: " + css,
                text_of(body + "<style>" + css + "</style>"), "seen");
  }
  const std::string both = "secret\n\nseen";
  for (const std::string &css : std::vector<std::string>{
           ".c{display:none}", ".a:hover{display:none}",
           "@media print{.a{display:none}}",
           "@media (max-width:480px){.a{display:none}}",
           "@media (prefers-color-scheme:dark){.a{color:#fff}}",
           ".a{display:none}.a.b{display:block}",
           ".a{font-size:0}p.a{font-size:clamp(12px,2vw,20px)}",
           "/* .a{display:none} */", "td .a{display:none}"})
    cases.equal("shows: " + css, text_of("<style>" + css + "</style>" + body),
                both);
  cases.equal("a sheet for print",
              text_of("<style media=print>.a{display:none}</style>" + body),
              both);
  cases.equal("a sheet in what the webmail leaves out",
              text_of("<style>.a{display:none}</style><template><style>"
                      ".a{display:block!important}</style></template>" +
                      body),
              "seen");
  cases.done();
}

// What senders do that hides nothing
void test_shown() {
  Cases cases("text that shows is not taken for hidden");
  for (
      const std::string &html : std::vector<std::string>{
          "<div style=\"background:#123;color:#fff\">seen</div>",
          "<div style=\"background-color:#000\"><p style=\"color:#fff\">seen",
          "<div style=\"background:linear-gradient(90deg, #000 0%, #333 100%);"
          "color:#fff\">seen</div>",
          "<table bgcolor=\"#000000\"><tr><td style=\"color:#ffffff\">seen",
          "<p style=\"color:windowtext\">seen</p>",
          "<p style=\"color:#666;font:14px/1.5 Arial,sans-serif\">seen</p>",
          "<p style=\"width:600px;overflow:hidden\">seen</p>",
          "<p style=\"width:100%;max-width:calc(100% - 20px);overflow:hidden\">"
          "seen</p>",
          "<div style=\"font-size:0\"><span style=\"font-size:14px\">seen",
          "<p style=\"margin:-10px 0 0\">seen</p>",
          "<p style=\"position:relative;top:-2px\">seen</p>",
          "<p style=\"transform:rotate(3deg)\">seen</p>",
          "<p style=\"mso-hide:all\">seen</p>",
          "<p style=\"font-size:14\">seen</p>",
          "<details><summary>seen</summary></details>",
          "<a href=x style=\"color:#fff;background:#06c\">seen</a>",
      }) {
    const ingest::Readable read = ingest::read_html(html);
    cases.equal(html, read.text + " " + std::to_string(read.hidden), "seen 0");
  }
  cases.done();
}

void test_characters() {
  Cases cases("characters that no reader sees");
  const auto plain = [](const std::string &s) {
    return ingest::read_plain(s).text;
  };
  cases.equal("zero-width", plain("a\u200Bb\u2060c\uFEFFd\u00ADe"), "abcde");
  cases.equal("bidi", plain("a\u202Ebc\u202C\u2066d\u2069"), "abcd");
  cases.equal("tags", plain("a\U000E0041\U000E0042b"), "ab");
  cases.equal(
      "tags are counted",
      std::to_string(ingest::read_plain("a\U000E0041\U000E0042").hidden), "2");
  cases.equal("variation selectors", plain("a\uFE01\uFE02\U000E0100b"), "ab");
  cases.equal("controls", plain(std::string("a\x01\x1b\x7f") + "b"), "ab");
  cases.equal("a joiner alone", plain("a\u200Db\u200D\u200Dc"), "abc");
  cases.equal("an emoji of two", plain("\U0001F469\u200D\U0001F4BB"),
              "\U0001F469\u200D\U0001F4BB");
  cases.equal("only one joiner", plain("\U0001F469\u200D\u200D\u200Dx"),
              "\U0001F469\u200Dx");
  cases.equal("in HTML", text_of("a&#x200B;b&zwnj;&#xE0041;c"), "abc");
  cases.equal("lines", plain("a\r\nb\r\n\r\n\r\n\r\n\r\nc  \r\n  d\r\n"),
              "a\nb\n\n\nc\n  d");
  cases.equal("one line", ingest::read_line("a\r\n b\u202E\tc", 100), "a b c");
  cases.equal("a long line", ingest::read_line("abcd\u00e9f", 5), "abcd...");
  cases.done();
}

void test_parts() {
  using Parts = std::vector<ingest::TextPart>;
  Cases cases("the parts of a mail are read as the webmail shows them");
  const auto text = [](const Parts &parts) {
    return ingest::read_parts(parts).text;
  };
  cases.equal("no parts", text({}), "");
  cases.equal("the HTML of an alternative",
              text({{1, false, "plain"}, {1, true, "<p>shown</p>"}}), "shown");
  cases.equal("a list's footer",
              text({{1, false, "plain"}, {1, true, "one"}, {2, false, "a<b"}}),
              "one\na<b");
  cases.equal("two plain parts", text({{1, false, "one"}, {2, false, "two"}}),
              "one\ntwo");
  cases.equal("HTML without anything",
              text({{1, false, "plain"}, {1, true, ""}}), "plain");
  cases.equal("one part hides in another",
              text({{1, true, "<div hidden>"}, {2, true, "secret"}}), "");
  cases.done();
}

void test_pages() {
  Cases cases("the pages of a text");
  uint64_t pages = 0;
  const auto page = [&](const std::string &text, size_t bytes, uint64_t n) {
    const std::string out = ingest::page_of(text, bytes, n, pages);
    return out + "/" + std::to_string(pages);
  };
  cases.equal("empty", page("", 10, 1), "/1");
  cases.equal("whole", page("0123456789", 10, 1), "0123456789/1");
  cases.equal("no such page", page("0123456789", 10, 2), "/1");
  cases.equal("no space near its end", page("0123456 89abc", 10, 1),
              "0123456 89/2");
  cases.equal("at a space", page("01234567 9abc", 10, 1), "01234567/2");
  cases.equal("after it", page("01234567 9abc", 10, 2), "9abc/2");
  cases.equal("in no character", page("012345678\u00e9a", 10, 1),
              "012345678/2");
  // Nothing is lost between them
  std::string text;
  for (int i = 0; i < 2000; ++i)
    text += "w\u00e9" + std::to_string(i) + (i % 9 == 0 ? "\n" : " ");
  std::string all;
  ingest::page_of(text, 1000, 1, pages);
  for (uint64_t n = 1, count = pages; n <= count; ++n)
    all += ingest::page_of(text, 1000, n, pages) + " ";
  for (char &c : text)
    if (c == '\n') c = ' ';
  for (char &c : all)
    if (c == '\n') c = ' ';
  cases.equal("all pages", all.substr(0, text.size() - 1),
              text.substr(0, text.size() - 1));
  cases.done();
}

std::string repeated(const std::string &item, size_t bytes) {
  std::string out;
  out.reserve(bytes + item.size());
  while (out.size() < bytes)
    out += item;
  return out;
}

// Each is as large as a mail can be, and would show "secret" or take for ever
void test_hostile() {
  const size_t size = 1'900'000;
  const std::string hide = "<p style=\"display:none\">secret</p>";
  const std::pair<std::string, std::string> mails[] = {
      {"deep", repeated("<div>", size)},
      {"deep and hidden", "<div hidden>" + repeated("<b><i>", size) + "secret"},
      {"formatting", repeated("<p><b><i><u>x</p>", size)},
      {"bodies", repeated("<div>", 2000) + repeated("<body a=b>", size)},
      {"attributes", "<p " + repeated("a b c ", size) + ">"},
      {"other attributes",
       [&] {
         std::string out = "<p";
         for (int i = 0; out.size() < size; ++i)
           out += " a" + std::to_string(i);
         return out + " hidden>secret";
       }()},
      {"classes", "<style>" + repeated(".a.b,", 400'000) +
                      "x{display:none}</style>" +
                      repeated("<p class='a c d e'>", 1'000'000)},
      {"rules", "<style>" + repeated("a b .c{display:none}", 900'000) +
                    "</style>" + repeated("<p class=c>secret</p>", 900'000)},
      {"a chain of ancestors that is none",
       "<style>i " + repeated("div ", 176) + ".c{display:none}</style>" +
           repeated("<div>", 2000) + "<p class=c>secret</p>"},
      {"nested rules",
       "<style>" + repeated("a{", 900'000) + "</style><p>x</p>" + hide},
      {"nested conditions", repeated("<style>@media screen{", 60) +
                                repeated("@media screen{", 200) +
                                ".a{display:none}</style><p class=a>secret"},
      {"a selector without an end",
       "<style>" + repeated("a", size) + "{display:none}</style>"},
      {"compounds", "<style>" + repeated("a ", size) + "{display:none}"},
      {"brackets", "<style>" + repeated("((((", size) + "</style>" + hide},
      {"a style without an end", "<p style=\"" + repeated("a:b;", size)},
      {"references", repeated("&amp;", size)},
      {"line ends", repeated("<br>", size)},
      {"quotes", repeated("<blockquote>x", size)},
      {"lists", repeated("<ul><li>x", size)},
      {"open tags", repeated("<", size)},
      {"comments", repeated("<!--", size)},
      {"drawings", repeated("<svg><p>", size)},
      {"links", repeated("<a href='https://a.example/'>x", size)},
      {"tables", repeated("<table><tr><td>", size)},
  };
  for (const auto &[what, html] : mails) {
    const std::string test = "a hostile mail is read or cut: " + what;
    const ingest::Readable read = ingest::read_html(html);
    expect_not(test, read.text, "secret");
    check(test, read.text.size() < 4 * size, "the text is too long");
  }
  const std::string test = "a mail cut short says so";
  check(test, ingest::read_html(repeated("<div>", size)).cut, "it does not");
  check(test, !ingest::read_html(repeated("<p>x</p>", 400'000)).cut,
        "an ordinary long one is cut");
}

// --- Who may read what ---

std::string blob(const std::string &bytes) {
  static const char *const digits = "0123456789abcdef";
  std::string out;
  for (const char c : bytes) {
    const auto byte = static_cast<unsigned char>(c);
    out += '\\';
    out += digits[byte >> 4];
    out += digits[byte & 15];
  }
  return "blob \"" + out + "\"";
}

// Delivers the message with these header fields and this body to siskin, and
// returns its uid
std::string deliver(const std::string &test, const std::string &type,
                    const std::string &body, bool process = true) {
  static int count = 0;
  const std::string args =
      "(record { envelope = opt record { from = record { user = \"ann\"; "
      "domain = \"sender.example\" }; to = vec { record { user = \"siskin\""
      "; domain = \"mail.example\" } } }; message = opt record { headers = vec "
      "{ record { name = \"From\"; value = \"Ann <ann@sender.example>\" }; "
      "record { name = \"To\"; value = \"b@mail.example, C <c@mail.example>\" }"
      "; record { name = \"Reply-To\"; value = \"other@else.example\" }; "
      "record { name = \"Subject\"; value = \"Hi =?utf-8?B?4oCuYQ==?=\" }; "
      "record { name = \"Message-ID\"; value = \"<m" +
      std::to_string(++count) +
      "@sender.example>\" }; "
      "record { name = \"Content-Type\"; value = \"" +
      type + "\" } }; body = " + blob(body) +
      " }; gateway_flags = null; message_id = opt \"gateway-1\" })";
  expect(test, CALL(test, smtp_request, args, CONTROLLER), "variant { Ok");
  const std::string box = std::to_string(
      control_integer("SELECT id FROM mailboxes WHERE local = 'siskin'"));
  const std::string row = std::to_string(
      control_integer("SELECT max(id) FROM queue WHERE mailbox_id = " + box));
  CALL(test, ingest_move, "(" + row + ")", SELF);
  const std::string list =
      CALL(test, mail_list, in("siskin", list_args("1")), USER_C);
  const std::string uid = field(list, "uid");
  // Its ids are its uids: nothing was deleted from it
  if (process) CALL(test, ingest_process, "(" + box + ", " + uid + ")", SELF);
  return uid;
}

void test_rights() {
  const std::string on = "an agent reads a mail";
  add_mailbox(on, USER_C, "siskin");
  add_mailbox(on, USER_C, "whimbrel");
  add_mailbox(on, USER_B, "brambling");
  CALL(on, admin_set_agents, "(true)", CONTROLLER);
  const auto connect = [&](const std::string &seed) {
    const std::string tokens =
        CALL(on, dev_agent_connect,
             "(\"Helper\", vec { \"siskin\" }, " + seed + ")", USER_C);
    return tokens.substr(tokens.find("eca_"), 68);
  };
  const std::string access = connect("911");
  const auto args = [](const std::string &token, const std::string &local,
                       const std::string &uid, int page = 1) {
    return "(\"" + token + "\", \"" + local + "\", " + uid + ", " +
           std::to_string(page) + ")";
  };
  const std::string uid = deliver(
      on, "multipart/mixed; boundary=b",
      "--b\r\nContent-Type: multipart/alternative; boundary=c\r\n\r\n"
      "--c\r\nContent-Type: text/plain\r\n\r\nother text\r\n"
      "--c\r\nContent-Type: text/html; charset=utf-8\r\n\r\n"
      "<p hidden>secret</p><p>Dear B</p>\r\n--c--\r\n"
      "--b\r\nContent-Type: image/png; name*0*=utf-8''bild-%C3%A4;"
      "\r\n name*1=.png\r\nContent-Transfer-Encoding: base64\r\n"
      "Content-Disposition: attachment\r\n\r\nAAAA\r\nAAAA\r\n"
      "--b\r\nContent-Type: message/rfc822\r\n\r\nSubject: old\r\n\r\ninner\r\n"
      "--b\r\nContent-Type: text/calendar; method=REQUEST\r\n\r\n"
      "BEGIN:VCALENDAR\r\nMETHOD:REQUEST\r\nBEGIN:VEVENT\r\nUID:e1\r\n"
      "DTSTAMP:20270101T000000Z\r\nORGANIZER:mailto:ann@sender.example\r\n"
      "DTSTART:20270102T090000Z\r\nDTEND:20270102T100000Z\r\n"
      "SUMMARY:Tea\\, and cake\r\nLOCATION:Room 1\r\nEND:VEVENT\r\n"
      "END:VCALENDAR\r\n--b--\r\n");
  {
    const std::string got =
        CALL(on, dev_agent_read, args(access, "Siskin", uid), ANONYMOUS);
    expect(on, got, "text = \"Dear B\"");
    expect(on, got, "hidden = 6");
    expect(on, got, "from = \"Ann <ann@sender.example>\"");
    expect(on, got, "subject = \"Hi a\"");
    expect(on, got, "\"b@mail.example\"");
    expect(on, got, "\"C <c@mail.example>\"");
    expect(on, got, "reply_to = vec { \"other@else.example\" }");
    expect(on, got, "bild-\u00e4.png, image/png, 6\"");
    expect(on, got, "message/rfc822");
    expect(on, got, "text/calendar");
    expect(on, got,
           "Tea, and cake | Room 1 | ann@sender.example | 20270102T090000Z | "
           "20270102T100000Z");
    expect(on, got, "pages = 1");
    expect_not(on, got, "inner");
    expect_not(on, got, "other text");
    // Reading as an agent opens nothing for its person
    expect(on, CALL(on, mail_list, in("siskin", list_args("1")), USER_C),
           "flags = 0");
  }
  {
    const std::string test = "where an agent reads no mail";
    const auto refused = [&](const std::string &a, const std::string &why) {
      TRAPS(test, dev_agent_read, a, ANONYMOUS, why);
    };
    const std::string none = "no such mailbox for this agent";
    refused(args(access, "whimbrel", uid), none);  // its person's, not given
    refused(args(access, "brambling", uid), none); // another person's
    refused(args(access, "nobody", uid), none);
    refused(args("eca_" + std::string(64, '0'), "siskin", uid),
            "no such agent");
    refused(args(access, "siskin", "999"), "no such message");
    refused(args(access, "siskin", "18446744073709551615"), "no such message");
    refused(args(access, "siskin", uid, 0), "the message has 1");
    refused(args(access, "siskin", uid, 2), "the message has 1");
    const std::string queued = deliver(test, "text/plain", "later", false);
    refused(args(access, "siskin", queued), "not processed yet");
  }
  {
    const std::string test = "a mail longer than a page";
    std::string body;
    for (int i = 0; i < 9000; ++i)
      body += "line " + std::to_string(i) + "\r\n";
    const std::string id = deliver(test, "text/plain", body);
    const auto page = [&](int n) {
      return CALL(test, dev_agent_read, args(access, "siskin", id, n),
                  ANONYMOUS);
    };
    expect(test, page(1), "pages = 3");
    expect(test, page(1), "\"line 0\\n");
    expect(test, page(3), "line 8999\"");
  }
  {
    const std::string test = "an agent reads until its access ends";
    const std::string first = args(access, "siskin", uid);
    const std::string member = "(\"siskin\", principal \"" + USER_C + "\"";
    CALL(test, admin_remove_member, member + ")", CONTROLLER);
    TRAPS(test, dev_agent_read, first, ANONYMOUS, "no such mailbox");
    CALL(test, admin_add_member, member + ", null)", CONTROLLER);
    TRAPS(test, dev_agent_read, first, ANONYMOUS, "no such mailbox");
    const std::string second = args(connect("912"), "siskin", uid);
    CALL(test, dev_agent_read, second, ANONYMOUS);
    CALL(test, admin_set_agents, "(false)", CONTROLLER);
    TRAPS(test, dev_agent_read, second, ANONYMOUS, "no such agent");
  }
}

} // namespace

void test_readable(MockIC &mock_ic) {
  (void)mock_ic;
  test_text();
  test_hidden();
  test_style_sheets();
  test_shown();
  test_characters();
  test_parts();
  test_pages();
  test_hostile();
  test_rights();
}
