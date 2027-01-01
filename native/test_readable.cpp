// A mail as an agent reads it: the text that a reader of the webmail sees, and
// nothing that a sender hides from them (src/ingest/readable.h).

#include <cstdint>
#include <string>
#include <vector>

#include "readable.h"
#include "support.h"

using namespace native;

namespace {

// The cases that failed, of all groups: test_readable ends the run with them
std::string g_failed;

class Cases {
public:
  explicit Cases(std::string test) : test_(std::move(test)) {}
  void equal(const std::string &what, const std::string &got,
             const std::string &wanted) {
    if (got != wanted)
      g_failed += "\n--- " + test_ + ": " + what + "\ngot:    [" + got +
                  "]\nwanted: [" + wanted + "]";
  }

private:
  std::string test_;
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
  for (
      const auto &[html, text] : std::vector<Case>{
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
          {"<a href=\"https://a.example \">Here</a>",
           "Here <https://a.example>"},
          {"<a href=\"javascript:x\">Here</a>", "Here"},
          {"<a href=\"https://a.example\"></a>x", "x"},
          {"<img src=x alt=\"A cat\"><img width=1 height=1 alt=spy>",
           "[Image: A cat]"},
          {"<pre>a\n  b\n\nc</pre>", "a\n  b\n\nc"},
          {"<h1>Title</h1>Text<hr>More", "Title\n\nText\n\n---\n\nMore"},
          {"<textarea><b>x</b></textarea>", "<b>x</b>"},
          {"<textarea>a</b", "a</b"},
          {"<div style=\"white-space:pre-wrap\">Hi\n\n- milk\n  eggs</div>",
           "Hi\n\n- milk\n  eggs"},
          {"<pre>a <b style=\"white-space:normal\">b  c\nd</b></pre>",
           "a b c d"},
          {"<p><a href=\"https://evil.example\"></p><p>https://bank.example</p>"
           "</a>",
           "https://bank.example <https://evil.example>"},
          {"<a href=\"ht&#10;tps://evil.example\">https://bank.example</a>",
           "https://bank.example <https://evil.example>"},
          {"<a href=\"https://evil%2Eexample\">https://bank.example</a>",
           "https://bank.example <https://evil%2Eexample>"},
          {"<td style=\"height:1px\"><img src=x alt=\"Code 1\"></td>",
           "[Image: Code 1]"},
          {"<img alt=a width=1e5 height=\"100%\">", ""},
          {"<img alt=a width=\"1%\" height=200>", "[Image: a]"},
          {"<img alt=a/><img alt='b>'/>", "[Image: a/][Image: b>]"},
          {"<ul><li hidden>secret<li>seen</ul>", "- seen"},
          {"", ""},
          {"<p>", ""},
          {"<", "<"},
          {"a</", "a</"},
          {"a<b", "a"},
      })
    cases.equal(html, text_of(html), text);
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
      // An image of no size
      "<img src=x alt=secret style=\"width:1px;height:1px\">seen",
      "<img src=x alt=secret width=1px>seen",
      "<img src=x alt=secret width=\" 01\">seen",
      // A box without a height, in one that cuts
      "<div style=\"overflow:hidden\"><div style=\"height:0\">secret</div>"
      "</div>seen",
      "<p style=\"height:0;background:#000;color:#fff\">secret</p>seen",
      "<p style=\"height:4px;overflow:hidden\">secret</p>seen",
      // Old names
      "<p style=\"-webkit-opacity:0\">secret</p>seen",
      "<p style=\"-webkit-margin-start:-9999px\">secret</p>seen",
      "<p style=\"-webkit-logical-height:0;overflow:hidden\">secret</p>seen",
      // Escapes and comments in a word
      "<p style=\"color:#f\\39 f9f9\">secret</p>seen",
      "<p style=\"font-size:0;font-size:16\\65 0px\">secret</p>seen",
      "<p style=\"lin\\65-height:0;overflow:hidden\">secret</p>seen",
      "<p style=\"color:#fff;color:rgb/**/(0,0,0)\">secret</p>seen",
      "<p style=\"font-size:0;font-size:16/**/\\70x\">secret</p>seen",
      "<p style=\"color:#fff;x:#url(a ');color:#000;y:')\">secret</p>seen",
      "<p style=\"font-size:0;font:oblique 10deg/16px a\">secret</p>seen",
      "<p style=\"font-size:0;font:oblique 0 16px a\">secret</p>seen",
      "<p style=\"font-size:0;font:oblique 100deg 16px a\">secret</p>seen",
      // Many small steps
      "<p style=\"transform:translateX(-199px) translateX(-199px)\">secret</p>"
      "seen",
      "<p style=\"transform:translateX(-199px) matrix(1,0,0,1,-199,0)\">secret"
      "</p>seen",
      "<p style=\"transform:skew(0,89deg)\">secret</p>seen",
      "<p style=\"color:#999;filter:brightness(1.2) brightness(1.2) "
      "brightness(1.2)\">secret</p>seen",
      "<p style=\"transform:translateX(-199px) rotate(180deg) translateX(250px) "
      "rotate(180deg) translateX(-199px) rotate(180deg) translateX(250px) "
      "rotate(180deg)\">secret</p>seen",
      "<p style=\"filter:brightness(calc(0)) brightness(calc(0))\">secret</p>"
      "seen",
      "<p style=\"filter:brightness(1000) brightness(.001)\">secret</p>seen",
      "<p style=\"opacity:0;-webkit-opacity:1\">secret</p>seen",
      "<p style=\"font:0/0 \\31 a\">secret</p>seen",
      "<div style=\"background:#0000ee;color:#fff\"><a "
      "href=\"https:///a.example\">secret</a></div>seen",
      "<p style=\"opacity:-1e999\">secret</p>seen",
      "<div style=\"font-size:0\"><p style=\"font-size:calc(1em)\">secret</p>"
      "<p style=\"font-size:max(100%,0px)\">secret</p></div>seen",
      "<div style=\"font-size:0\"><p style=\"font-size:max(0rem,1em)\">secret"
      "</p></div>seen",
      "<div style=\"font-size:160px\"><p style=\"font-size:min(1px,100%)\">"
      "secret</p></div>seen",
      "<p style=\"font-size:calc(16px*1e9/1e11)\">secret</p>seen",
      "<p style=\"transform:matrix(1e200,1e200,1e200,1e200,0,0)\">secret</p>"
      "seen",
      "<p style=\"font-size:min(20px,1e308in - 1e308in)\">secret</p>seen",
      "<div style=\"font-size:1e308em\"><p style=\"font-size:0em\">secret</p>"
      "</div>seen",
      // What only seems to be a link
      "<div style=\"color:#fff\"><a href=\"https://a b/\">secret</a></div>seen",
      "<div style=\"color:#fff\"><a href=\"https://a%20b/\">secret</a></div>"
      "seen",
      "<div style=\"color:#fff\"><a href=\"https://@/\">secret</a></div>seen",
      // The first of a name counts, also when it is left out
      "<div style=\"color:#fff\"><font color=\"a:0\" color=\"#000\">secret"
      "</font></div>seen",
      "<details open=\"a:b\" open>secret</details>seen",
      "<details open=\"data:x\">secret</details>seen",
      "<details open=\"&nbsp;a:b\">secret</details>seen",
      // Both pale and nearly transparent
      "<p style=\"color:#e0e0e0;opacity:.2\">secret</p>seen",
      "<p style=\"color:#aaa;filter:brightness(1.5)\">secret</p>seen",
      // Just off the page
      "<p style=\"position:absolute;left:100vw\">secret</p>seen",
      "<p style=\"font-size:40px;position:absolute;left:-12em\">secret</p>seen",
      "<p style=\"float:right;margin-right:-9999px\">secret</p>seen",
      "<p style=\"float:right;margin:0 -9999px 0 0\">secret</p>seen",
      "<p style=\"position:absolute;left:-9999vi\">secret</p>seen",
      "<p style=\"font-size:0dvmin\">secret</p>seen",
      "<p style=\"font-size:0cqw\">secret</p>seen",
      // A comment and an escape are no part of a word
      "<p style=\"color:#fff;color:#/**/000\">secret</p>seen",
      "<p style=\"opacity:0;opacity:1/**/.0\">secret</p>seen",
      "<p style=\"font-size:0;font-size:\\31 6px\">secret</p>seen",
      "<p style=\"color:#fff;x:'\\\r\n;color:#000;y:'\">secret</p>seen",
      "<p style=\"color:#fff;x:xurl(a ');color:#000;y:')\">secret</p>seen",
      "<p style=\"overflow:hidden;line-height:calc(0)\">secret</p>seen",
      "<p style=\"font:0/calc(1) a\">secret</p>seen",
      "<p style=\"font:oblique 10deg 0px a\">secret</p>seen",
      "<p style=\"font-size:0;font:16px inherit\">secret</p>seen",
      "<p style=\"transform:matrix(100,0,0,.01,0,0)\">secret</p>seen",
      "<p style=\"transform:rotateX(45deg) rotateX(45deg)\">secret</p>seen",
      // An attribute that the sanitizer leaves out
      "<div style=\"color:#fff\"><font color=\"a:0\">secret</font></div>seen",
      "<details open=\"a:b\">secret</details>seen",
      // What a browser takes none of undoes nothing
      "<p style=\"display:none;display:block-->\">secret</p>seen",
      "<p style=\"color:#fff;color:rgb(0/0/0)\">secret</p>seen",
      "<p style=\"color:#fff;background:#000,none\">secret</p>seen",
      "<p style=\"color:#fff;background:#000 top top\">secret</p>seen",
      "<p style=\"color:#fff;background:#000 url(a b)\">secret</p>seen",
      "<p style=\"font-size:0;font:16px 5\">secret</p>seen",
      "<p style=\"font-size:0;font:bold 700 16px a\">secret</p>seen",
      "<p style=\"margin-left:-9999px;margin:0/0\">secret</p>seen",
      "<p style=\"width:0;overflow:hidden;width:calc(5)\">secret</p>seen",
      "<p style='display:none;background:url(\");display:block;x:y\")'>secret"
      "</p>seen",
      // A property does not undo another
      "<p style=\"scale:0;transform:none\">secret</p>seen",
      "<p style=\"translate:-9999px;transform:none\">secret</p>seen",
      "<p style=\"transform:scale(0);transform:scale(1) x\">secret</p>seen",
      // Less known ways to hide
      "<p style=\"background-color:currentcolor\">secret</p>seen",
      "<p style=\"background:linear-gradient(currentcolor,currentcolor)\">"
      "secret</p>seen",
      "<p style=\"color:infobackground\">secret</p>seen",
      "<p style=\"zoom:0.01\">secret</p>seen",
      "<p style=\"zoom:.4\"><b style=\"scale:.4\">secret</b></p>seen",
      "<p style=\"transform:rotateY(90deg)\">secret</p>seen",
      "<p style=\"transform:matrix3d(0)\">secret</p>seen",
      "<p style=\"transform:matrix(1,0,0,0,0,0)\">secret</p>seen",
      "<p style=\"rotate:x 90deg\">secret</p>seen",
      "<p style=\"filter:invert(1)\">secret</p>seen",
      "<p style=\"filter:blur(20px)\">secret</p>seen",
      "<p style=\"filter:opacity(.3)\"><b style=\"opacity:.3\">secret</b></p>"
      "seen",
      "<p style=\"-webkit-mask:linear-gradient(transparent,transparent)\">"
      "secret</p>seen",
      "<p style=\"mix-blend-mode:screen\">secret</p>seen",
      "<p style=\"-webkit-text-security:disc\">secret</p>seen",
      "<p style=\"letter-spacing:-1em\">secret</p>seen",
      "<p style=\"font-size-adjust:0.01\">secret</p>seen",
      "<p style=\"all:unset\">secret</p>seen",
      "<p style=\"color:#fff;color:revert\">secret</p>seen",
      "<p style=\"margin:var(--x)\">secret</p>seen",
      "<p style=\"font:var(--x)\">secret</p>seen",
      "<p style=\"font-size:min(16px,0px)\">secret</p>seen",
      "<p style=\"font-size:calc(1px*(2 - 1))\">secret</p>seen",
      "<p style=\"height:calc(10px - 10px);overflow:hidden\">secret</p>seen",
      "<div style=\"overflow:hidden;line-height:0\">secret"
      "<p style=\"line-height:1.5\">seen</p></div>",
      "<div style=\"overflow:hidden\"><p style=\"overflow:inherit;height:0\">"
      "secret</p></div>seen",
      // A background that is not behind the text
      "<p style=\"color:#fff;background:linear-gradient(#000,#000) 0 0/1px 1px "
      "no-repeat\">secret</p>seen",
      "<p style=\"color:#fff;background-image:linear-gradient(#000,#000);"
      "background-size:1px\">secret</p>seen",
      "<p style=\"color:#fff;background:#000;-webkit-background-clip:text\">"
      "secret</p>seen",
      "<p style=\"color:#fff;background:#000;display:contents\">secret</p>seen",
      "<div style=\"visibility:hidden;background:#000\">"
      "<p style=\"visibility:visible;color:#fff\">secret</p></div>seen",
      // The colors of a browser's own style
      "<div style=\"color:#fff\"><a href=\"javascript:x\">secret</a></div>"
      "seen",
      "<body link=\"#ffffff\"><a href=\"https://a.example\">secret</a>seen",
      "<mark style=\"color:#ff0\">secret</mark>seen",
      "<button style=\"color:#eee\">secret</button>seen",
      // What the webmail leaves out whole
      "<mtext>secret</mtext>seen",
      "<selectedcontent>secret</selectedcontent>seen",
      "<form>secret<input name=attributes>secret</form>seen",
      "<script><!--<script></script>secret--></script>seen",
      "<script><!--></script>seen<script>--><script></script>",
      "<details>secret<summary>seen</summary>secret<p>secret</p></details>",
      "<details><summary style=\"display:none\"></summary><details>secret"
      "<summary>secret</summary></details></details>seen",
      // Around a table, and in a drawing
      "<div style=\"visibility:hidden\"><table style=\"visibility:visible\">"
      "secret</table></div>seen",
      "<div style=\"visibility:hidden\"><table style=\"visibility:visible\">"
      "<tr><b>secret</b></table></div>seen",
      "<div hidden><svg><desc></div>secret</svg></div>seen",
      "<div hidden><svg><foreignobject></div>secret</svg></div>seen",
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
      ".a:first-child{display:none}",
      "x-y + .a{display:none}",
      "@media screen{@media all{.a{display:none}}}",
      "body{.a{display:none}}",
      ".a{&{display:none}}",
      ".a{color:red;background:url(}.a{x);display:none}",
      "p{color:#fff}p.z{color:#fff}p{color:#000}.a{color:#fff}",
      // One unsure rule does not undo another
      ".a:first-child{display:none}.a:nth-child(99){display:block}",
      ".a:first-child{color:#fff}.a:nth-child(99){color:#000}",
      ".a:first-child{color:#fff}.a:nth-child(99){background:#000}",
      ".a:not(#x){display:none}p.a.b{display:block}",
      "@layer x{.a{display:none!important}}p.a.b{display:block!important}",
      "@namespace url(x);.a{display:none}",
      ".a{display:none}@nam\\65space url(x);.a{display:block}",

      ".a{display:none}@namespace url(x);.a{display:block}",
      ".a::first-line{color:#fff}",
      "p.a.b{color:#000}.a::first-letter{display:none}",
      "[class='A B' i]{display:none}",
      ".a{display:none}.a,1{display:block}",
      ".a{display:none}[class]p{display:block}",
      ".a{display:none}.a,:marker{display:block}",
      ".a{display:none}.a,:link(x){display:block}",
      ".a{display:none}.a,[class=]{display:block}",
      ".a{display:none}@media only (min-width:1px){.a{display:block}}",
      ".a{.x + &{display:none}}",

      ".x{& + .a:not(&){display:none}}",
      ".a{&,.y{display:none}}",
      ".y{&,.a{display:none}}",
      ".a{.y &,& .z{display:none}}",
      ".a{display:none}.a,p/**/q{display:block}",
      ".a{display:none}.a,::link{display:block}",
      ".a{background:#fff;color:#000;@media screen{color:#fff}}",

      ".a{display:none}.a,[class=1]{display:block}",
      ".a{color:#000;.x &{color:#fff}}",
      "[class~='b']{display:none}",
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
           "@media only screen and (min-width:1px){.a{color:#000}}",
           ".a/**/.b{color:#000}", "*::-webkit-scrollbar{display:none}",
           "[class='A B']{display:none}",
           ".a{font-size:0}p.a{font-size:clamp(12px,2vw,20px)}",
           "/* .a{display:none} */", "td .a{display:none}"})
    cases.equal("shows: " + css, text_of("<style>" + css + "</style>" + body),
                both);
  cases.equal("a sheet for print",
              text_of("<style media=print>.a{display:none}</style>" + body),
              both);
  for (const std::string attribute : {"type=text/x", "title=x"})
    cases.equal("a sheet with " + attribute,
                text_of("<style>.a{display:none}</style><style " + attribute +
                        ">.a{display:block!important}</style>" + body),
                "seen");
  for (const std::string sheet :
       {".x{body > & > .a{display:none}}", ".x{body & .a{color:#fff}}"})
    cases.equal("a rule around a rule: " + sheet,
                text_of("<style>" + sheet +
                        "</style><div class=x><p class=a>secret</p></div>seen"),
                "seen");
  cases.equal(
      "a paragraph that would be the root",
      text_of("<style>html{color:#fff}p:root{color:#000}</style>secret"), "");
  cases.equal("an attribute in capitals",
              text_of("<style>[align=center]{display:none}</style>"
                      "<p align=CENTER>secret</p>seen"),
              "seen");
  cases.equal("what the webmail sets on a link",
              text_of("<style>a[target=_blank]{display:none}</style>"
                      "<a href=https://a.example>secret</a>seen"),
              "seen");
  cases.equal("classes between tabs",
              text_of("<style>[class~=a]{display:none}</style>"
                      "<p class='x\ta\ty'>secret</p>seen"),
              "seen");
  cases.equal("a sheet in what the webmail leaves out",
              text_of("<style>.a{display:none}</style><template><style>"
                      ".a{display:block!important}</style></template>" +
                      body),
              "seen");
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
          "<details open><summary></summary>seen</details>",
          "<p style=\"color:#fff;background:#06c url(x) no-repeat center/cover\">"
          "seen",
          "<p style=\"color:#fff;background:#06c url(x) repeat-x top left\">seen",
          "<p style=\"color:rgb(0 0 0 / 80%)\">seen</p>",
          "<p style=\"font:italic bold 12px/30px Georgia,'Times New',serif\">"
          "seen</p>",
          "<p style=\"font-size:calc(14px + .5vw)\">seen</p>",
          "<p style=\"transform:translate3d(0,0,0) scale(1.1)\">seen</p>",
          "<p style=\"filter:drop-shadow(0 0 2px #000) brightness(90%)\">seen",
          "<p style=\"line-height:0;font-size:14px\">seen</p>",
          "<p style=\"letter-spacing:-.5px;zoom:1\">seen</p>",
          "<p style=\"text-indent:0;margin:0 auto;padding:0\">seen</p>",
          "<style>.b:not(.x){background:#06c;color:#fff}</style>"
          "<p class=b>seen</p>",
          "<style>:root{color-scheme:light dark}a[x-apple-data-detectors]"
          "{color:inherit!important}</style>seen",
          "<mark>seen</mark>",
          // As newsletters have it
          "<div style=\"overflow:hidden\"><table style=\"height:1px;"
          "background:#06c;color:#fff\"><tr><td>seen</td></tr></table></div>",
          "<style>.card{& h1, & h2{color:red}}</style>seen",
          "<style>.card{&:hover, .dark &{color:red}}</style>seen",
          "<p style=\"font:oblique 10deg 16px a\">seen</p>",
          "<p style=\"font-size:calc(1em + 2px)\">seen</p>",
          "<p style=\"font-size:calc(2000000000/1000000000*3px)\">seen</p>",
          "seen<img alt='a'",
          "seen<img alt='a>",
          "<div style=\"font-size:0\"><p style=\"font-size:max(16px,1em)\">seen"
          "</p></div>",
          "<p style=\"transform:translate(-50%,-50%) scale(1)\">seen</p>",
          "<p style=\"transform:matrix(1,0,0,1,100,100)\">seen</p>",
          "<div style=\"overflow:hidden\"><table><tr><td style=\"height:1px;"
          "background:#06c;color:#fff\">seen</td></tr></table></div>",
          "<td width=1 style=\"width:1px\">seen</td>",
          "<p style=\"opacity:.6;color:#666\">seen</p>",
          "<p style=\"margin:0 -20px;transform:translate(-50%,-50%)\">seen</p>",
          "<p style=\"font:16px/1.5 -apple-system,'Segoe UI',sans-serif\">seen",
          "<p style=\"color:/* brand */#06c/**/;margin:0/**/ auto\">seen</p>",
          "<form><input name=q>seen</form>",
          "<a href=x style=\"color:#fff;background:#06c\">seen</a>",
      }) {
    const ingest::Readable read = ingest::read_html(html);
    cases.equal(html, read.text + " " + std::to_string(read.hidden), "seen 0");
  }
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
  cases.equal("a title is counted without its end",
              std::to_string(ingest::read_html("<title>x</title>seen").hidden),
              "1");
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
}

void test_pages() {
  Cases cases("the pages of a text");
  uint64_t pages = 0;
  const auto page = [&](const std::string &text, size_t bytes, uint64_t n) {
    const std::string out = ingest::page_of(text, bytes, n, pages);
    return out + "/" + std::to_string(pages);
  };
  cases.equal("empty", page("", 10, 1), "/1");
  cases.equal("no room for a character", page("\u00e9\u00e9\u00e9", 1, 2),
              "\u00e9/2");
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
      {"nested rules",
       "<style>" + repeated("a{", 900'000) + "</style><p>x</p>" + hide},
      {"nested rules for many elements", "<style>" + repeated("a,", 10'000) +
                                             "a{" + repeated("&{}", size) +
                                             "}</style>" + hide},
      {"an address at the end of many blocks",
       repeated(repeated("<div>", 500) + "<a href=\"https://a.example/" +
                    std::string(950, 'a') + "\">x" + repeated("</div>", 600),
                size)},
      {"nested rules that each count twice", "<style>" + repeated("&,c{", 20) +
                                                 repeated("x:y;", size) +
                                                 "</style>" + hide},
      {"a long selector for many elements",
       "<style>[lang=\"" + repeated("a", 1'000'000) + "\"]{color:red}</style>" +
           repeated("<p lang>", 800'000) + hide},
      {"a long part of a long attribute",
       "<style>[title*=\"" + repeated("a", 1900) + "b\"]{color:red}</style>" +
           "<p title=\"" + repeated("a", 1'700'000) + "\">" + hide},
      {"a long selector with many rules in it",
       "<style>." + repeated("a", 1'000'000) + "{" +
           repeated("&{color:red}", 800'000) + "}</style>" + hide},
      {"a text whose style takes the last of the work",
       "<style>[title*=\"" + repeated("a", 1900) +
           "\"]{display:none}</style><p>Hi</p><textarea title=\"" +
           repeated("a", 60'000) + "\">secret</textarea>"},
      {"an image whose style takes the last of the work",
       "<style>[title*=\"" + repeated("a", 1900) +
           "\"]{color:red}img{display:none}</style><img alt=secret title=\"" +
           repeated("a", 60'000) + "\">"},
      {"an image with many attributes",
       [&] {
         std::string out = "<img alt=secret";
         for (int i = 0; i < 1800; ++i)
           out += " a" + std::to_string(i);
         return out + " style=\"display:none\">";
       }()},
      {"many bodies with a long class",
       "<body class=\"" + repeated("a", 900'000) + "\">" +
           [&] {
             std::string out;
             for (int i = 0; out.size() < 900'000; ++i)
               out += "<body a" + std::to_string(i) + ">";
             return out;
           }()},
      {"many bodies",
       [&] {
         std::string out;
         for (int i = 0; out.size() < 1'900'000; ++i)
           out += "<body a" + std::to_string(i) + ">";
         return out;
       }()},
      {"long names", "<style>[" + repeated("a", 1900) +
                         "b] b{color:red}"
                         "</style>" +
                         hide},
      {"many unsure colors",
       [&] {
         std::string out = "<style>";
         for (int i = 0; i < 4000; ++i)
           out += "p:not(.x){color:#" + std::to_string(100000 + i) + "}";
         return out + "</style>" + repeated("<p>x</p>", 500'000);
       }()},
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
      {"end tags of nothing in a deep mail",
       repeated("<span>", 480 * 6) + repeated("</i>", size)},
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
  {
    // Each rule asks about every two of the boxes around the text, unless the
    // search ends at the first that cannot do
    const std::string test = "rules about boxes in boxes are read to the end";
    const ingest::Readable read = ingest::read_html(
        "<style>" + repeated("i div div .c{color:#fff}", 2'000) + "</style>" +
        repeated("<div>", 1'000) + "<p class=c>seen</p>");
    check(test, read.text == "seen" && !read.cut, read.text);
  }
  const std::string test = "a mail cut short says so";
  check(test, ingest::read_html(repeated("<div>", size)).cut, "it does not");
  check(test, !ingest::read_html(repeated("<p>x</p>", 400'000)).cut,
        "an ordinary long one is cut");
}

} // namespace

void test_readable() {
  test_text();
  test_hidden();
  test_style_sheets();
  test_shown();
  test_characters();
  test_parts();
  test_pages();
  test_hostile();
  check("a mail as text", g_failed.empty(), g_failed);
}
