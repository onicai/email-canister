// Who may read a mail as an agent, and what of it (mail_of_agent in
// src/api/agent_mail.cpp).

#include <string>

#include "api.h"
#include "db.h"
#include "ic_api.h"
#include "support.h"

using namespace native;

namespace {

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
      "--b\r\nContent-Type: message/rfc822\r\n"
      "Content-Disposition: attachment\r\n\r\nSubject: old\r\n\r\ninner\r\n"
      "--b\r\nContent-Type: text/calendar; method=REQUEST\r\n\r\n"
      "BEGIN:VCALENDAR\r\nMETHOD:REQUEST\r\nBEGIN:VEVENT\r\nUID:e1\r\n"
      "DTSTAMP:20270101T000000Z\r\nORGANIZER:mailto:ann@sender.example\r\n"
      "DTSTART:20270102T090000Z\r\nDTEND:20270102T100000Z\r\n"
      "SUMMARY:Tea\\, and cake\r\nLOCATION:Room 1\r\nEND:VEVENT\r\n"
      "END:VCALENDAR\r\n--b--\r\n");
  {
    const std::string got =
        CALL(on, dev_agent_read, args(access, "Siskin", uid), ANONYMOUS);
    expect(on, got, "\"text\" = \"Dear B\"");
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
    for (const char *const read :
         {"FROM messages WHERE uid", "SELECT raw FROM bodies"}) {
      db::fail_statements(read);
      refused(args(access, "siskin", uid), "cannot be read now, try again");
      check(test, db::fail_statements("") > 0, "the read was not tried");
    }
    refused(args(access, "siskin", uid, 0), "the message has 1");
    refused(args(access, "siskin", uid, 2), "the message has 1");
    const std::string queued = deliver(test, "text/plain", "later", false);
    refused(args(access, "siskin", queued), "not processed yet");
  }
  {
    const std::string test = "a forwarded mail is read as the webmail shows it";
    const auto forwarded = [&](const std::string &fields,
                               const std::string &more) {
      const std::string id = deliver(
          test, "multipart/mixed; boundary=b",
          "--b\r\nContent-Type: text/html\r\n\r\n<p class=a>secret</p>See:\r\n"
          "--b\r\nContent-Type: message/rfc822\r\n" +
              fields +
              "\r\nFrom: Zoe <zoe@old.example>\r\nSubject: Old\r\n"
              "Content-Type: text/html\r\n\r\n"
              "<style>.a{display:none}</style>inner\r\n" +
              more + "--b--\r\n");
      return CALL(test, dev_agent_read, args(access, "siskin", id), ANONYMOUS);
    };
    const std::string shown = forwarded("", "");
    expect(test, shown,
           "\"See:\\nFrom: Zoe <zoe@old.example>\\nSubject: Old\\n\\ninner\"");
    expect_not(test, shown, "message/rfc822");
    for (const auto &[fields, more] :
         std::vector<std::pair<std::string, std::string>>{
             {"Content-Disposition: attachment\r\n", ""},
             {"Content-Disposition: other\r\n", ""},
             {"Content-Transfer-Encoding: base64\r\n", ""},
             {"", "--b\r\nContent-Type: message/delivery-status\r\n\r\n"
                  "Action: failed\r\n"}}) {
      const std::string got = forwarded(fields, more);
      expect_not(test, got, "inner");
      expect(test, got, "message/rfc822");
    }
    // A file with such a name is no report
    expect(test,
           forwarded("", "--b\r\nContent-Type: application/delivery-status\r\n"
                         "\r\nAction: failed\r\n"),
           "inner");
    // In ten others at most
    const auto nested = [&](int times) {
      std::string mail = "Content-Type: text/plain\r\n\r\nbottom\r\n";
      for (int i = 0; i < times; ++i)
        mail.insert(0, "Content-Type: message/rfc822\r\n\r\n");
      const std::string id = deliver(test, "multipart/mixed; boundary=b",
                                     "--b\r\n" + mail + "--b--\r\n");
      return CALL(test, dev_agent_read, args(access, "siskin", id), ANONYMOUS);
    };
    expect(test, nested(10), "bottom");
    const std::string deeper = nested(11);
    expect_not(test, deeper, "bottom");
    expect(test, deeper, "message/rfc822");
  }
  {
    const std::string test = "a part is read as the webmail reads it";
    const auto read = [&](const std::string &type, const std::string &body) {
      return CALL(test, dev_agent_read,
                  args(access, "siskin", deliver(test, type, body)), ANONYMOUS);
    };
    const auto wide = [](const std::string &text, bool big) {
      std::string out;
      for (const char c : text)
        out += big ? std::string{'\0', c} : std::string{c, '\0'};
      return out;
    };
    const auto choice = [](const std::string &fields, const std::string &html) {
      return "--b\r\nContent-Type: text/plain\r\n\r\nplain\r\n"
             "--b\r\nContent-Type: text/html\r\n" +
             fields + "\r\n" + html + "\r\n--b--\r\n";
    };
    const std::string none = read("multipart/mixed", "It moved to 3 pm\r\n");
    expect(test, none, "\"text\" = \"It moved to 3 pm\"");
    expect(test, none, "attachments = vec {}");
    expect(test,
           read("multipart/alternative; boundary=b",
                choice("Content-Disposition: x\r\n", "<p>Hello</p>")),
           "\"text\" = \"Hello\"");
    // An empty HTML counts as one, when there is another
    expect(
        test,
        read("multipart/mixed; boundary=a",
             "--a\r\nContent-Type: multipart/alternative; boundary=b\r\n\r\n" +
                 choice("", "") +
                 "--a\r\nContent-Type: text/html\r\n\r\n<p>Hello</p>\r\n"
                 "--a--\r\n"),
        "\"text\" = \"Hello\"");
    expect(test, read("multipart/alternative; boundary=b", choice("", "")),
           "\"text\" = \"plain\"");
    const std::string html = "<p hidden>secret</p>Hi";
    for (const auto &[charset, body] :
         std::vector<std::pair<std::string, std::string>>{
             {"utf-16le", wide(html, false)},
             {"UTF-16BE", wide(html, true)},
             {"utf-16", wide(html, false)},
             {"utf-16", "\xFE\xFF" + wide(html, true)},
             {"utf-16", "\xFF\xFE" + wide(html, false)}}) {
      const std::string got = read("text/html; charset=" + charset, body);
      expect(test, got, "\"text\" = \"Hi\"");
      expect(test, got, "hidden = 6");
    }
    expect(test,
           read("text/plain; charset=utf-16be",
                std::string("\xD8\x3D\xDE\x00\xD8\x3D\0A", 8)),
           "\"text\" = \"\u{1F600}\uFFFDA\"");
    for (const std::string charset : {"iso-2022-kr", R"(\" iso-2022-kr \")"})
      expect_not(test, read("text/plain; charset=" + charset, "secret"),
                 "secret");
    // HTML can name its charset itself, when its header names none
    const std::string cyrillic = "\xCF\xF0\xE8\xE2\xE5\xF2";
    for (const std::string meta :
         {"<meta charset=windows-1251>",
          "<META name=a><meta charset = 'CP1251'>",
          "<meta http-equiv=Content-Type content=\"text/html; "
          "charset=windows-1251\">"})
      expect(test, read("text/html", meta + cyrillic), "\"\u041F\u0440\u0438");
    // The header's counts first
    expect(test,
           read("text/html; charset=iso-8859-1",
                "<meta charset=windows-1251>" + cyrillic),
           "\u00CF\u00F0\u00E8\u00E2\u00E5\u00F2");
    for (const std::string meta :
         {"<meta charset=utf-16>", "<meta charset=UTF_16>",
          "<meta charset=nonsense>", "<meta charset=>", "<meta charset=gbk)>",
          "<p title=charset=windows-1251>"})
      expect(test, read("text/html", meta + "<p>Gr\u00fc\u00dfe"),
             "Gr\u00fc\u00dfe");
    // Latin-1 is read as Windows-1252, as is a text that is in no known charset
    // and not in UTF-8
    const std::string windows = "\x93Gr\xFC\xDF"
                                "e\x94 \x80"
                                "5";
    for (const std::string type :
         {"text/plain", "text/plain; charset=us-ascii",
          "text/plain; charset=iso-8859-1",
          R"(text/plain; charset=\" Latin1 \")", "text/plain; charset=nonsense",
          "text/html", "text/html; charset=ISO-8859-1"})
      expect(test, read(type, windows), "\u201CGr\u00FC\u00DFe\u201D \u20AC5");
    for (const std::string type : {"text/plain", "text/plain; charset=us-ascii",
                                   "text/plain; charset=nonsense"})
      expect(test, read(type, "Gr\u00FC\u00DFe \u20AC5"),
             "Gr\u00FC\u00DFe \u20AC5");
    expect(test, read("text/plain; charset=iso-8859-9", "\xFE\x80"),
           "\u015F\u20AC");
    // A long one is read to its end, by pages
    const std::string rows = "<p class=a>secret</p>" +
                             std::string(300'000, 'x') +
                             "<style>.a{display:none}</style>";
    const std::string id =
        deliver(test, "text/html; charset=utf-16le", wide(rows, false));
    expect_not(
        test, CALL(test, dev_agent_read, args(access, "siskin", id), ANONYMOUS),
        "secret");
    std::string han;
    for (int i = 0; i < 100'000; ++i)
      han += "N\x2D"; // U+4E2D
    const std::string last = deliver(test, "text/plain; charset=utf-16be", han);
    expect(test,
           CALL(test, dev_agent_read, args(access, "siskin", last), ANONYMOUS),
           "pages = 8");
    // An empty HTML counts beside a plain part
    expect(
        test,
        read("multipart/mixed; boundary=a",
             "--a\r\nContent-Type: multipart/alternative; boundary=b\r\n\r\n" +
                 choice("", "") +
                 "--a\r\nContent-Type: text/plain\r\n\r\nHello\r\n--a--\r\n"),
        "\"text\" = \"Hello\"");
  }
  {
    const std::string test = "what an invitation says";
    const auto says = [&](const std::string &method, const std::string &lines) {
      const std::string id =
          deliver(test, "text/calendar; method=" + method,
                  "BEGIN:VCALENDAR\r\nMETHOD:" + method +
                      "\r\nBEGIN:VEVENT\r\nUID:e2\r\n"
                      "DTSTAMP:20270101T000000Z\r\n"
                      "ORGANIZER:mailto:ann@sender.example\r\n" +
                      lines + "END:VEVENT\r\nEND:VCALENDAR\r\n");
      return CALL(test, dev_agent_read, args(access, "siskin", id), ANONYMOUS);
    };
    expect(test,
           says("REQUEST", "DTSTART:20270102T090000Z\r\nDURATION:PT1H\r\n"
                           "SUMMARY:Tea\r\n"),
           "\"Tea |  | ann@sender.example | 20270102T090000Z |  | "
           "lasts PT3600S\"");
    expect(test,
           says("CANCEL", "RECURRENCE-ID:20270109T090000Z\r\n"
                          "DTSTART:20270109T090000Z\r\nSUMMARY:Tea\r\n"
                          "LOCATION:Room 1\r\nSTATUS:CANCELLED\r\n"),
           "\"Tea | Room 1 | ann@sender.example | 20270109T090000Z |  | "
           "canceled for all | only 20270109T090000Z\"");
    expect(test, says("CANCEL", "SUMMARY:Tea\r\n"),
           "\"Tea |  | ann@sender.example |  |  | canceled\"");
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

void test_agent_mail(MockIC &mock_ic) {
  (void)mock_ic;
  test_rights();
}
