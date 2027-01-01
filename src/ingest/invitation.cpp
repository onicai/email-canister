#include "invitation.h"

#include <algorithm>
#include <array>
#include <map>
#include <string_view>
#include <utility>

#include "allowlist.h"
#include "mime_extract.h"

namespace ingest {

namespace {

const size_t k_max_depth = 8;        // components inside components
const size_t k_max_dates = 50;       // of a repeat, that differ
const size_t k_max_exceptions = 100; // dates out of a repeat
const size_t k_max_observances = 8;  // of one time zone
const size_t k_max_zone_name = 32;   // so that no line naming it is folded
const size_t k_max_summary = 1000;   // bytes
const size_t k_max_location = 1000;
const size_t k_max_description = 8000;
const size_t k_max_source_uid = 1000;
const size_t k_max_organizer = 320;
const size_t k_max_conference = 512; // a meeting's link, in bytes
// The lines kept of one event, guests included, so that with its UID, STATUS
// and folding it is within the store's 16,384-byte VEVENT
const size_t k_max_kept_bytes = 14000;
const int64_t k_day = 86400;
const int64_t k_max_length = 366 * k_day; // of an event
// Times in no known offset are within this of the same times in UTC
const int64_t k_margin = 14 * 3600;
// The end of a repeat whose last date is not worked out here
const int64_t k_far_ahead = 253'402'300'799;

struct Line {
  std::string name; // in upper case
  std::vector<std::pair<std::string, std::string>> params;
  std::string value;

  const std::string *param(std::string_view wanted) const {
    for (const auto &p : params) {
      if (p.first == wanted) return &p.second;
    }
    return nullptr;
  }
};

struct Component {
  std::string name;
  std::vector<Line> lines;
  std::vector<Component> children;

  // The first with this name
  const Line *line(std::string_view wanted) const {
    for (const Line &l : lines) {
      if (l.name == wanted) return &l;
    }
    return nullptr;
  }
};

bool digits(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(),
                                   [](char c) { return c >= '0' && c <= '9'; });
}

// Digits only, and few enough to fit
int64_t number(std::string_view s) {
  int64_t n = 0;
  for (char c : s)
    n = n * 10 + (c - '0');
  return n;
}

// NAME;PARAM=value;PARAM="quoted:value":VALUE (RFC 5545 3.1, 3.2): names in
// any case
std::optional<Line> parse_line(const std::string &text) {
  Line out;
  size_t at = text.find_first_of(":;");
  if (at == std::string::npos || at == 0) return std::nullopt;
  out.name = upper_ascii(text.substr(0, at));
  while (text[at] == ';') {
    const size_t equals = text.find_first_of("=:;", at + 1);
    if (equals == std::string::npos || text[equals] != '=') return std::nullopt;
    std::string value;
    size_t i = equals + 1;
    bool quoted = false;
    for (; i < text.size(); ++i) {
      if (text[i] == '"') quoted = !quoted;
      else if (!quoted && (text[i] == ':' || text[i] == ';')) break;
      else value.push_back(text[i]);
    }
    if (i >= text.size()) return std::nullopt;
    out.params.emplace_back(upper_ascii(text.substr(at + 1, equals - at - 1)),
                            std::move(value));
    at = i;
  }
  out.value = text.substr(at + 1);
  return out;
}

// The VCALENDAR, with the components in it, or nullopt when they do not nest
// (RFC 5545 3.4, 3.6)
std::optional<Component> parse(const std::string &ics) {
  // Unfolded: a line that starts with a space or a tab continues the one
  // before (RFC 5545 3.1), byte by byte, so a fold inside a character is
  // undone. Lines end in LF, with or without CR.
  std::vector<std::string> lines;
  size_t start = 0;
  while (start < ics.size()) {
    size_t end = ics.find('\n', start);
    if (end == std::string::npos) end = ics.size();
    size_t length = end - start;
    if (length > 0 && ics[start + length - 1] == '\r') --length;
    if (!lines.empty() && length > 0 &&
        (ics[start] == ' ' || ics[start] == '\t'))
      lines.back().append(ics, start + 1, length - 1);
    else lines.emplace_back(ics, start, length);
    start = end + 1;
  }
  std::vector<Component> open;
  std::optional<Component> calendar;
  for (const std::string &text : lines) {
    if (text.empty()) continue;
    std::optional<Line> line = parse_line(text);
    if (line && line->name == "BEGIN") {
      const std::string name = upper_ascii(line->value);
      // One calendar, and nothing outside it
      if (open.empty() && (calendar || name != "VCALENDAR"))
        return std::nullopt;
      if (open.size() >= k_max_depth) return std::nullopt;
      open.push_back(Component{name, {}, {}});
    } else if (line && line->name == "END") {
      if (open.empty() || open.back().name != upper_ascii(line->value))
        return std::nullopt;
      Component done = std::move(open.back());
      open.pop_back();
      if (open.empty()) calendar = std::move(done);
      else open.back().children.push_back(std::move(done));
    } else if (line && !open.empty()) {
      open.back().lines.push_back(std::move(*line));
    }
    // Any other line says nothing here
  }
  return open.empty() ? calendar : std::nullopt;
}

// A TEXT value as the sender escaped it (RFC 5545 3.3.11), on one line and of
// `max` bytes at most, cut inside no character and no escape
std::string clean_text(const std::string &value, size_t max) {
  std::string out = value.substr(0, max);
  if (value.size() > max) {
    size_t cut = max;
    while (cut > 0 && (static_cast<unsigned char>(value[cut]) & 0xC0) == 0x80)
      --cut;
    out.resize(cut);
  }
  for (char &c : out) {
    const auto byte = static_cast<unsigned char>(c);
    if ((byte < 0x20 && c != '\t') || byte == 0x7f) c = ' ';
  }
  size_t slashes = 0;
  while (slashes < out.size() && out[out.size() - 1 - slashes] == '\\')
    ++slashes;
  if (slashes % 2 == 1) out.pop_back();
  return out;
}

int64_t days_in_month(int64_t year, int month) {
  const int64_t next = month == 12 ? days_from_civil(year + 1, 1, 1)
                                   : days_from_civil(year, month + 1, 1);
  return next - days_from_civil(year, month, 1);
}

enum class Form { Date, Utc, Local };

struct When {
  Form form{Form::Utc};
  int64_t seconds{0}; // as if in UTC
  std::string value;  // as iCalendar writes it
  std::string tzid;   // of a local time, as the sender names it, or empty
};

// YYYYMMDD, or YYYYMMDDTHHMMSS with or without Z, from `min_year` to 2100: a
// DATE, or a DATE-TIME in UTC or local (RFC 5545 3.3.4, 3.3.5)
std::optional<When> parse_time(const std::string &value, int64_t min_year) {
  When out;
  out.value = value;
  const std::string_view s(value);
  if (s.size() != 8 && s.size() != 15 && s.size() != 16) return std::nullopt;
  if (!digits(s.substr(0, 8))) return std::nullopt;
  const int64_t year = number(s.substr(0, 4));
  const int64_t month = number(s.substr(4, 2));
  const int64_t day = number(s.substr(6, 2));
  if (year < min_year || year > 2100 || month < 1 || month > 12)
    return std::nullopt;
  const auto m = static_cast<int>(month);
  if (day < 1 || day > days_in_month(year, m)) return std::nullopt;
  out.seconds = k_day * days_from_civil(year, m, static_cast<int>(day));
  if (s.size() == 8) {
    out.form = Form::Date;
    return out;
  }
  if (s[8] != 'T' || !digits(s.substr(9, 6))) return std::nullopt;
  if (s.size() == 16 && s[15] != 'Z') return std::nullopt;
  const int64_t hour = number(s.substr(9, 2));
  const int64_t minute = number(s.substr(11, 2));
  const int64_t second = number(s.substr(13, 2));
  if (hour > 23 || minute > 59 || second > 59) return std::nullopt;
  out.seconds += hour * 3600 + minute * 60 + second;
  out.form = s.size() == 16 ? Form::Utc : Form::Local;
  return out;
}

// An event's start or end, in the zone its TZID names (RFC 5545 3.2.19)
std::optional<When> when_of(const Line &line, const std::string &value) {
  std::optional<When> out = parse_time(value, 1970);
  if (!out) return std::nullopt;
  const std::string *tzid = line.param("TZID");
  if (tzid != nullptr && out->form == Form::Local) out->tzid = *tzid;
  return out;
}

struct Duration {
  int64_t days{0};    // of the calendar: 23 hours where the clocks go forward
  int64_t seconds{0}; // on top of the days
};

// P1W, P1DT2H, PT30M: of an event no longer than k_max_length (RFC 5545
// 3.3.6)
std::optional<Duration> parse_duration(const std::string &value) {
  size_t at = !value.empty() && value[0] == '+' ? 1 : 0;
  if (at >= value.size() || value[at] != 'P') return std::nullopt;
  Duration out;
  bool time = false;
  bool any = false;
  for (++at; at < value.size(); ++at) {
    if (value[at] == 'T' && !time) {
      time = true;
      continue;
    }
    const size_t start = at;
    while (at < value.size() && value[at] >= '0' && value[at] <= '9')
      ++at;
    if (at == start || at - start > 8 || at >= value.size())
      return std::nullopt;
    int64_t unit = 0;
    if (value[at] == 'W' && !time) unit = 7 * k_day;
    else if (value[at] == 'D' && !time) unit = k_day;
    else if (value[at] == 'H' && time) unit = 3600;
    else if (value[at] == 'M' && time) unit = 60;
    else if (value[at] == 'S' && time) unit = 1;
    else return std::nullopt;
    const int64_t length =
        unit * number(std::string_view(value).substr(start, at - start));
    if (time) out.seconds += length;
    else out.days += length / k_day;
    if (out.days * k_day + out.seconds > k_max_length) return std::nullopt;
    any = true;
  }
  if (!any) return std::nullopt;
  return out;
}

// A zone's name where only letters, digits and /_+- may be, as the calendar
// takes it
std::string zone_name(const std::string &tzid) {
  std::string out = tzid.substr(0, k_max_zone_name);
  for (char &c : out) {
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '/' || c == '+' ||
                       c == '-';
    if (!plain) c = '_';
  }
  return out;
}

// +0100 or -043000, no more than k_margin (RFC 5545 3.3.14)
bool is_offset(const std::string &value) {
  if ((value.size() != 5 && value.size() != 7) ||
      (value[0] != '+' && value[0] != '-'))
    return false;
  const std::string time = value.substr(1) + (value.size() == 5 ? "00" : "");
  const std::string_view t(time);
  return digits(t) && number(t) <= 140000 && number(t.substr(2, 2)) < 60 &&
         number(t.substr(4, 2)) < 60;
}

// A change of the clocks once a year, on the nth of a weekday in a month
struct Yearly {
  int month{0};
  int nth{0};     // 1 to 4, or -1 to -4 from the month's end
  int weekday{0}; // 0 is Sunday
  std::string until;
};

const std::string_view k_weekdays = "SUMOTUWETHFRSA";

// 2SU or -1SU
bool read_nth_weekday(std::string_view s, Yearly &out) {
  const bool from_end = !s.empty() && s[0] == '-';
  if (!s.empty() && (s[0] == '-' || s[0] == '+')) s.remove_prefix(1);
  if (s.size() != 3 || s[0] < '1' || s[0] > '4') return false;
  const size_t at = k_weekdays.find(s.substr(1));
  if (at == std::string_view::npos || at % 2 != 0) return false;
  out.nth = from_end ? '0' - s[0] : s[0] - '0';
  out.weekday = static_cast<int>(at / 2);
  return true;
}

// FREQ=YEARLY;BYMONTH=3;BYDAY=2SU, or nullopt for any other rule: one that
// never matches, or matches each second, would hang its reader (RFC 5545
// 3.3.10, 3.6.5). UNTIL is in UTC.
std::optional<Yearly> read_yearly(const std::string &value) {
  Yearly out;
  bool yearly = false;
  size_t start = 0;
  while (start <= value.size()) {
    size_t end = value.find(';', start);
    if (end == std::string::npos) end = value.size();
    const std::string part = upper_ascii(value.substr(start, end - start));
    start = end + 1;
    const size_t equals = part.find('=');
    if (equals == std::string::npos) return std::nullopt;
    const std::string key = part.substr(0, equals);
    const std::string rest = part.substr(equals + 1);
    if (key == "FREQ") {
      if (rest != "YEARLY") return std::nullopt;
      yearly = true;
    } else if (key == "INTERVAL") {
      if (rest != "1") return std::nullopt;
    } else if (key == "WKST") {
      continue; // says nothing of a yearly date
    } else if (key == "BYMONTH") {
      if (!digits(rest) || rest.size() > 2 || number(rest) < 1 ||
          number(rest) > 12)
        return std::nullopt;
      out.month = static_cast<int>(number(rest));
    } else if (key == "BYDAY") {
      if (!read_nth_weekday(rest, out)) return std::nullopt;
    } else if (key == "UNTIL") {
      // Events are from 1970 on
      const std::optional<When> until = parse_time(rest, 1970);
      if (!until || until->form != Form::Utc) return std::nullopt;
      out.until = rest;
    } else {
      return std::nullopt;
    }
  }
  if (!yearly || out.month == 0 || out.nth == 0) return std::nullopt;
  return out;
}

// The day the rule names in 1970, as iCalendar writes it. 1 January 1970 is a
// Thursday.
std::string day_in_1970(const Yearly &rule) {
  const int64_t first = days_from_civil(1970, rule.month, 1);
  const int64_t length = days_in_month(1970, rule.month);
  int64_t day = 0;
  if (rule.nth > 0) {
    const int64_t weekday = (first + 4) % 7;
    day = 1 + (rule.weekday - weekday + 7) % 7 + 7 * (rule.nth - 1);
  } else {
    const int64_t weekday = (first + length - 1 + 4) % 7;
    day = length - (weekday - rule.weekday + 7) % 7 + 7 * (rule.nth + 1);
  }
  const auto two = [](int64_t n) {
    return (n < 10 ? "0" : "") + std::to_string(n);
  };
  return "1970" + two(rule.month) + two(day);
}

// A VTIMEZONE written anew: its STANDARD and DAYLIGHT observances, each with
// DTSTART, TZOFFSETFROM and TZOFFSETTO, and an RRULE, if it has one, that is
// yearly (RFC 5545 3.6.5)
std::optional<InvitationZone> zone_of(const Component &zone,
                                      const std::string &name) {
  InvitationZone out;
  out.tzid = name;
  out.lines = {"BEGIN:VTIMEZONE", "TZID:" + out.tzid};
  size_t observances = 0;
  for (const Component &part : zone.children) {
    if (part.name != "STANDARD" && part.name != "DAYLIGHT") continue;
    if (++observances > k_max_observances) return std::nullopt;
    const Line *start = part.line("DTSTART");
    const Line *from = part.line("TZOFFSETFROM");
    const Line *to = part.line("TZOFFSETTO");
    if (start == nullptr || from == nullptr || to == nullptr ||
        !is_offset(from->value) || !is_offset(to->value) ||
        part.line("RDATE") != nullptr)
      return std::nullopt;
    const std::optional<When> begins = parse_time(start->value, 1601);
    if (!begins || begins->form != Form::Local) return std::nullopt;
    std::string start_value = begins->value;
    std::string rule_line;
    if (const Line *rule = part.line("RRULE")) {
      const std::optional<Yearly> yearly = read_yearly(rule->value);
      if (!yearly) return std::nullopt;
      // Some zones begin in 1601, and each year costs whoever reads the rule
      if (begins->seconds < 0)
        start_value = day_in_1970(*yearly) + start_value.substr(8);
      rule_line = "RRULE:FREQ=YEARLY;BYMONTH=" + std::to_string(yearly->month) +
                  ";BYDAY=" + std::to_string(yearly->nth) +
                  std::string(k_weekdays.substr(
                      static_cast<size_t>(yearly->weekday) * 2, 2));
      if (!yearly->until.empty()) rule_line += ";UNTIL=" + yearly->until;
    }
    out.lines.push_back("BEGIN:" + part.name);
    out.lines.push_back("DTSTART:" + start_value);
    out.lines.push_back("TZOFFSETFROM:" + from->value);
    out.lines.push_back("TZOFFSETTO:" + to->value);
    if (!rule_line.empty()) out.lines.push_back(rule_line);
    out.lines.push_back("END:" + part.name);
  }
  if (observances == 0) return std::nullopt;
  out.lines.push_back("END:VTIMEZONE");
  return out;
}

// Adds the zone the time is in to `out`, once. False when the invitation does
// not define it, which RFC 5545 3.2.19 requires, or two zones would share a
// name.
bool add_zone(const Component &calendar, const When &time, Invitation &out) {
  if (time.tzid.empty()) return true;
  const std::string name = zone_name(time.tzid);
  for (const Component &c : calendar.children) {
    if (c.name != "VTIMEZONE") continue;
    const Line *tzid = c.line("TZID");
    if (tzid == nullptr || tzid->value != time.tzid) continue;
    std::optional<InvitationZone> zone = zone_of(c, name);
    if (!zone) return false;
    for (const InvitationZone &known : out.zones) {
      if (known.tzid == name) return known.lines == zone->lines;
    }
    out.zones.push_back(std::move(*zone));
    return true;
  }
  return false;
}

std::string time_line(const std::string &name, const When &time) {
  if (time.form == Form::Date) return name + ";VALUE=DATE:" + time.value;
  if (time.tzid.empty()) return name + ":" + time.value;
  return name + ";TZID=" + zone_name(time.tzid) + ":" + time.value;
}

// A list of weekdays, each one the nth of its month when `nth` is true (RFC
// 5545 3.3.10, BYDAY)
bool is_weekdays(const std::string &value, bool nth) {
  size_t start = 0;
  while (start <= value.size()) {
    size_t end = value.find(',', start);
    if (end == std::string::npos) end = value.size();
    std::string_view day = std::string_view(value).substr(start, end - start);
    start = end + 1;
    if (nth) {
      if (!day.empty() && (day[0] == '-' || day[0] == '+'))
        day.remove_prefix(1);
      // Not the fifth, which some months lack: some rules come to none
      if (day.empty() || day[0] < '1' || day[0] > '4') return false;
      day.remove_prefix(1);
    }
    const size_t at = k_weekdays.find(day);
    if (day.size() != 2 || at == std::string_view::npos || at % 2 != 0)
      return false;
  }
  return true;
}

struct Repeat {
  std::string rule;
  int64_t last{k_far_ahead}; // no start is after it
};

// How an event that starts at `start` repeats, written anew, or nullopt. Only
// rules that always come to a next date are taken, as a reader looks for it
// without end (RFC 5545 3.3.10, 3.8.5.3). UNTIL is in UTC, or in local time
// for a floating start, or a DATE for an all-day one.
std::optional<Repeat> read_repeat(const std::string &value, const When &start) {
  const std::array<const char *, 9> names = {
      "FREQ",    "INTERVAL",   "COUNT",    "UNTIL", "BYDAY",
      "BYMONTH", "BYMONTHDAY", "BYSETPOS", "WKST"};
  std::map<std::string, std::string> parts;
  size_t at = 0;
  while (at <= value.size()) {
    size_t end = value.find(';', at);
    if (end == std::string::npos) end = value.size();
    const std::string part = upper_ascii(value.substr(at, end - at));
    at = end + 1;
    if (part.empty()) continue;
    const size_t equals = part.find('=');
    if (equals == std::string::npos) return std::nullopt;
    const std::string key = part.substr(0, equals);
    const std::string rest = part.substr(equals + 1);
    if (std::find(names.begin(), names.end(), key) == names.end() ||
        !parts.emplace(key, rest).second)
      return std::nullopt;
  }
  const auto small = [&](const char *key, int64_t max) {
    const auto it = parts.find(key);
    return it == parts.end() ||
           (digits(it->second) && it->second.size() <= 4 &&
            number(it->second) >= 1 && number(it->second) <= max);
  };
  const auto has = [&](const char *key) { return parts.count(key) != 0; };
  if (!small("INTERVAL", 99) || !small("COUNT", 5000) || !small("BYMONTH", 12))
    return std::nullopt;
  const bool each = !has("INTERVAL") || number(parts["INTERVAL"]) == 1;
  Repeat out;
  if (each) parts.erase("INTERVAL"); // the same rule without it
  if (has("UNTIL")) {
    const std::optional<When> until = parse_time(parts["UNTIL"], 1970);
    if (!until || has("COUNT")) return std::nullopt;
    // Of a timed event, the time of its last date: a day would lose that one
    const bool floating = start.form == Form::Local && start.tzid.empty();
    if ((until->form == Form::Local && !floating) ||
        (until->form == Form::Date && start.form != Form::Date))
      return std::nullopt;
    out.last = until->seconds + (until->form == Form::Utc ? 0 : k_day);
  }
  const std::string &s = start.value;
  const int64_t month = number(std::string_view(s).substr(4, 2));
  const int64_t day = number(std::string_view(s).substr(6, 2));
  // The start's own day comes again, and so does one that each month has
  const auto comes_again = [&] {
    const std::string &wanted = parts["BYMONTHDAY"];
    if (wanted == "-1") return true;
    if (!digits(wanted) || wanted.size() > 2) return false;
    const int64_t n = number(wanted);
    if (n >= 1 && n <= 28) return true;
    return n == day && (!has("BYMONTH") || number(parts["BYMONTH"]) == month);
  };
  const std::string freq = parts["FREQ"];
  if (freq == "DAILY" || freq == "WEEKLY") {
    if (has("BYMONTH") || has("BYMONTHDAY") || has("BYSETPOS") ||
        (has("BYDAY") &&
         ((freq == "DAILY" && !each) || !is_weekdays(parts["BYDAY"], false))))
      return std::nullopt;
  } else if (freq == "MONTHLY" || freq == "YEARLY") {
    // A date of the year is of a month the rule names
    if (freq == "YEARLY"
            ? (!has("BYMONTH") && (has("BYDAY") || has("BYMONTHDAY")))
            : has("BYMONTH"))
      return std::nullopt;
    if (has("BYMONTH") && !has("BYDAY") && !has("BYMONTHDAY") &&
        number(parts["BYMONTH"]) != month)
      return std::nullopt;
    if (has("BYDAY") && has("BYMONTHDAY")) return std::nullopt;
    // 29 February is not a date of each year
    if (freq == "YEARLY" && month == 2 && day == 29 && !has("BYDAY"))
      return std::nullopt;
    if (has("BYMONTHDAY") && !comes_again()) return std::nullopt;
    // The webmail's reader takes the wrong years
    if (freq == "YEARLY" && !each && has("BYMONTHDAY") &&
        parts["BYMONTHDAY"] == "-1")
      return std::nullopt;
    if (has("BYSETPOS")) {
      const std::string &n = parts["BYSETPOS"];
      const size_t sign = !n.empty() && n[0] == '-' ? 1 : 0;
      if (!has("BYDAY") || !is_weekdays(parts["BYDAY"], false) ||
          n.size() != sign + 1 || n[sign] < '1' || n[sign] > '4')
        return std::nullopt;
    } else if (has("BYDAY") && !is_weekdays(parts["BYDAY"], true) &&
               !is_weekdays(parts["BYDAY"], false)) {
      return std::nullopt;
    }
  } else {
    return std::nullopt;
  }
  if (has("BYDAY") && parts["BYDAY"].size() > 40) return std::nullopt;
  if (has("WKST") &&
      (parts["WKST"].size() != 2 || !is_weekdays(parts["WKST"], false)))
    return std::nullopt;
  if (has("COUNT")) {
    // The days until the next date, at most: one on the 29th or later skips
    // months
    int64_t days = freq == "WEEKLY" || has("BYDAY") ? 7 : 1;
    if (freq == "MONTHLY") days = day > 28 ? 372 : 31;
    if (freq == "YEARLY") days = 366;
    const int64_t interval = each ? 1 : number(parts["INTERVAL"]);
    out.last = start.seconds + k_margin +
               (number(parts["COUNT"]) + 1) * interval * days * k_day;
  }
  for (const char *name : names) {
    if (has(name))
      out.rule +=
          (out.rule.empty() ? "" : ";") + std::string(name) + "=" + parts[name];
  }
  return out;
}

// The line's address, or empty when it has none or one too long (RFC 5545
// 3.3.3, RFC 6047 2.3)
std::string address_of(const Line *line) {
  if (line == nullptr) return "";
  const std::string value = ingest::address_of(line->value);
  return value.size() > k_max_organizer ? "" : value;
}

// How the event repeats, if it does: the lines after its times, and its span.
// One RRULE (RFC 5545 3.8.5.3), and EXDATEs of the start's value type, DATE or
// DATE-TIME (3.8.5.1).
bool read_repeats(const Component &calendar, const Component &event,
                  const When &start, Invitation &out) {
  // A date of a repeat does not repeat itself
  if (event.line("RDATE") != nullptr || event.line("EXRULE") != nullptr)
    return false;
  size_t exceptions = 0;
  for (const Line &line : event.lines) {
    if (line.name == "RRULE") {
      const std::optional<Repeat> repeat = read_repeat(line.value, start);
      if (!repeat || out.repeats || !out.date.empty()) return false;
      out.repeats = true;
      out.lines.push_back("RRULE:" + repeat->rule);
      // Each date is as long as the first
      out.ends = std::min(k_far_ahead, std::max(out.ends, repeat->last) +
                                           (out.ends - out.starts));
    } else if (line.name == "EXDATE" && out.date.empty()) {
      size_t at = 0;
      while (at <= line.value.size()) {
        const size_t end =
            std::min(line.value.find(',', at), line.value.size());
        const std::optional<When> date =
            when_of(line, line.value.substr(at, end - at));
        at = end + 1;
        // A date's form is the start's, or no reader finds the date
        if (!date || (date->form == Form::Date) != (start.form == Form::Date) ||
            ++exceptions > k_max_exceptions || !add_zone(calendar, *date, out))
          return false;
        out.lines.push_back(time_line("EXDATE", *date));
      }
    }
  }
  return true;
}

// The event's times: its lines, its zones and the span it covers. DTSTART,
// and DTEND or DURATION; with neither, a day or no length (RFC 5545 3.6.1,
// 3.8.2.2, 3.8.2.4, 3.8.2.5).
bool read_times(const Component &calendar, const Component &event,
                Invitation &out) {
  const Line *start_line = event.line("DTSTART");
  if (start_line == nullptr) return false;
  const std::optional<When> start = when_of(*start_line, start_line->value);
  if (!start || !add_zone(calendar, *start, out)) return false;
  const bool date = start->form == Form::Date;
  out.lines.push_back(time_line("DTSTART", *start));
  const int64_t margin = start->form == Form::Utc ? 0 : k_margin;
  out.starts = std::max<int64_t>(0, start->seconds - margin);
  if (const Line *end_line = event.line("DTEND")) {
    const std::optional<When> end = when_of(*end_line, end_line->value);
    if (!end || (end->form == Form::Date) != date ||
        !add_zone(calendar, *end, out))
      return false;
    const bool same = end->form == start->form && end->tzid == start->tzid;
    if (end->seconds + (same ? 0 : 2 * k_margin) < start->seconds ||
        end->seconds - start->seconds > k_max_length)
      return false;
    out.lines.push_back(time_line("DTEND", *end));
    out.ends = end->seconds + (end->form == Form::Utc ? 0 : k_margin);
  } else if (const Line *length_line = event.line("DURATION")) {
    const std::optional<Duration> length = parse_duration(length_line->value);
    if (!length || (date && length->seconds != 0)) return false;
    std::string line = "DURATION:P";
    if (date || length->days != 0) line += std::to_string(length->days) + "D";
    if (!date && (length->days == 0 || length->seconds != 0))
      line += "T" + std::to_string(length->seconds) + "S";
    out.lines.push_back(line);
    out.ends = start->seconds + length->days * k_day + length->seconds + margin;
  } else {
    // A day, or no length
    out.ends = start->seconds + (date ? k_day : 0) + margin;
  }
  out.ends = std::max(out.ends, out.starts);
  return read_repeats(calendar, event, *start, out);
}

// A valid address of ASCII letters, digits and .+-_ only: shown as it is, with
// no character that turns text around or ends a mailto: URI's address
bool plain_address(const std::string &address) {
  return store::valid_address(address) &&
         std::all_of(address.begin(), address.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '+' || c == '-' ||
                  c == '_' || c == '@';
         });
}

// The event's guests, each ATTENDEE with an address as an ATTENDEE line of
// its own, with its PARTSTAT (RFC 5545 3.8.4.1, 3.2.12) when it is one of a
// VEVENT's, and its ORGANIZER, which an event with guests names (3.8.4.3):
// shown, read-only, with the invitation. Guests without a valid organizer,
// more guests than an event of the mailbox's own may have, or more than the
// event has room for, are not kept. An address with other characters than
// plain_address takes is left out.
void add_guests(const Component &event, Invitation &out) {
  static const std::array<std::string_view, 5> k_answers = {
      "NEEDS-ACTION", "ACCEPTED", "DECLINED", "TENTATIVE", "DELEGATED"};
  if (!plain_address(out.organizer)) return;
  std::vector<std::string> kept = {"ORGANIZER:mailto:" + out.organizer};
  std::vector<std::string> seen;
  size_t guests = 0; // the organizer is no guest of its own event
  for (const Line &line : event.lines) {
    if (line.name != "ATTENDEE") continue;
    const std::string address = address_of(&line);
    if (!plain_address(address) ||
        std::find(seen.begin(), seen.end(), address) != seen.end())
      continue;
    if (address != lower_ascii(out.organizer) && ++guests > k_max_guests)
      return;
    seen.push_back(address);
    std::string guest = "ATTENDEE";
    if (const std::string *answer = line.param("PARTSTAT")) {
      const std::string upper = upper_ascii(*answer);
      if (std::find(k_answers.begin(), k_answers.end(), upper) !=
          k_answers.end())
        guest += ";PARTSTAT=" + upper;
    }
    kept.push_back(guest + ":mailto:" + address);
  }
  if (seen.empty()) return;
  size_t bytes = 0;
  for (const std::vector<std::string> *lines : {&out.lines, &kept}) {
    for (const std::string &line : *lines)
      bytes += line.size() + 2;
  }
  if (bytes > k_max_kept_bytes) return;
  out.lines.insert(out.lines.end(), kept.begin(), kept.end());
}

// A host a browser can open: labels of letters, digits and hyphens, none of
// them empty or starting with a hyphen. A browser reads a host whose last
// label starts with a digit as an IPv4 address (WHATWG URL 3.5), so such a
// host is one only as four numbers of at most 255.
bool meeting_host(const std::string &host) {
  std::vector<std::string> labels;
  size_t start = 0;
  for (size_t dot = host.find('.');; dot = host.find('.', start)) {
    labels.push_back(host.substr(start, dot - start));
    if (dot == std::string::npos) break;
    start = dot + 1;
  }
  const auto label = [](const std::string &l) {
    return !l.empty() && l.front() != '-' &&
           std::all_of(l.begin(), l.end(), [](char c) {
             return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-';
           });
  };
  if (!std::all_of(labels.begin(), labels.end(), label)) return false;
  const char last = labels.back().front();
  if (last < '0' || last > '9') return true;
  const auto byte = [](const std::string &l) {
    return digits(l) && l.size() <= 3 && (l.size() == 1 || l.front() != '0') &&
           number(l) <= 255;
  };
  return labels.size() == 4 && std::all_of(labels.begin(), labels.end(), byte);
}

// A meeting's https link (RFC 7986 5.11), as a guest may open it: a host a
// browser can open, with an optional port but no user name, which could make
// one site's link look like another's, and then only the characters a URI
// has (RFC 3986 2), none of them a double quote, a space or a control character.
// "" when it is none.
std::string conference_link(const std::string &value) {
  const std::string scheme = "https://";
  if (value.size() > k_max_conference || value.size() <= scheme.size() ||
      lower_ascii(value.substr(0, scheme.size())) != scheme)
    return "";
  const std::string rest = value.substr(scheme.size());
  const size_t host_end = rest.find_first_of("/?#");
  const std::string authority = rest.substr(0, host_end);
  const size_t colon = authority.find(':');
  if (!meeting_host(authority.substr(0, colon))) return "";
  if (colon != std::string::npos) {
    const std::string port = authority.substr(colon + 1);
    if (!digits(port) || port.size() > 5 || number(port) > 65535) return "";
  }
  const std::string_view allowed = "-._~:/?#[]@!$&'()*+,;=%";
  const bool plain = std::all_of(rest.begin(), rest.end(), [&](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || allowed.find(c) != std::string_view::npos;
  });
  return plain ? scheme + rest : "";
}

// The event's first meeting link, as a CONFERENCE line of its own with no
// parameter but VALUE=URI: a stranger's LABEL and FEATURE are left out
void add_conference(const Component &event, Invitation &out) {
  for (const Line &line : event.lines) {
    if (line.name != "CONFERENCE") continue;
    const std::string *type = line.param("VALUE");
    if (type != nullptr && upper_ascii(*type) != "URI") continue;
    const std::string link = conference_link(line.value);
    if (link.empty()) continue;
    out.lines.push_back("CONFERENCE;VALUE=URI:" + link);
    return;
  }
}

// One VEVENT of a REQUEST, or of a CANCEL, or nullopt (RFC 5546 3.2.2, 3.2.5):
// its UID, ORGANIZER, SEQUENCE, DTSTAMP and RECURRENCE-ID (RFC 5545 3.8.4.7,
// 3.8.4.3, 3.8.7.4, 3.8.7.2, 3.8.4.4)
std::optional<Invitation> read_event(const Component &calendar,
                                     const Component &event, bool cancel) {
  const Line *uid = event.line("UID");
  if (uid == nullptr || uid->value.empty() ||
      uid->value.size() > k_max_source_uid)
    return std::nullopt;

  Invitation out;
  out.cancel = cancel;
  out.uid = uid->value;
  out.organizer = address_of(event.line("ORGANIZER"));
  if (const Line *sequence = event.line("SEQUENCE")) {
    if (!digits(sequence->value) || sequence->value.size() > 9)
      return std::nullopt;
    out.sequence = number(sequence->value);
  }
  std::string stamp = "19700101T000000Z";
  if (const Line *line = event.line("DTSTAMP")) {
    const std::optional<When> at = parse_time(line->value, 1970);
    if (!at || at->form != Form::Utc) return std::nullopt;
    out.stamp = at->seconds;
    stamp = at->value;
  }
  if (const Line *line = event.line("RECURRENCE-ID")) {
    const std::optional<When> date = when_of(*line, line->value);
    if (!date) return std::nullopt;
    out.date = time_line("", *date);
  }
  const auto add_text = [&event](Invitation &to, const char *name, size_t max) {
    const Line *line = event.line(name);
    if (line == nullptr) return;
    const std::string value = clean_text(line->value, max);
    if (!value.empty()) to.lines.push_back(std::string(name) + ":" + value);
  };
  if (out.cancel) {
    const Line *status = event.line("STATUS");
    out.for_all =
        status != nullptr && upper_ascii(status->value) == "CANCELLED";
    for (const Line &line : event.lines) {
      if (line.name != "ATTENDEE") continue;
      const std::string address = address_of(&line);
      if (!address.empty()) out.attendees.push_back(address);
    }
    // Times that are missing or wrong are only not told
    Invitation shown;
    read_times(calendar, event, shown);
    add_text(shown, "SUMMARY", k_max_summary);
    add_text(shown, "LOCATION", k_max_location);
    out.about = std::move(shown.lines);
    return out;
  }

  out.lines.push_back("DTSTAMP:" + stamp);
  out.lines.push_back("SEQUENCE:" + std::to_string(out.sequence));
  if (!read_times(calendar, event, out)) return std::nullopt;
  add_text(out, "SUMMARY", k_max_summary);
  add_text(out, "LOCATION", k_max_location);
  add_text(out, "DESCRIPTION", k_max_description);
  add_conference(event, out);
  add_guests(event, out);
  return out;
}

} // namespace

std::string upper_ascii(std::string s) {
  for (char &c : s) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  }
  return s;
}

std::string plain_text(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      const char next = s[++i];
      out.push_back(next == 'n' || next == 'N' ? ' ' : next);
    } else {
      out.push_back(s[i] == '\t' ? ' ' : s[i]);
    }
  }
  return out;
}

std::string lower_ascii(std::string s) {
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

// A CAL-ADDRESS as an address (RFC 5545 3.3.3)
std::string address_of(const std::string &value) {
  std::string out = lower_ascii(value);
  const std::string scheme = "mailto:";
  if (out.compare(0, scheme.size(), scheme) == 0)
    out = out.substr(scheme.size());
  return out;
}

std::string domain_of(const std::string &address) {
  return lower_ascii(address.substr(address.rfind('@') + 1));
}

bool delivered_by_own(const std::string &address, const std::string &domain) {
  return domain_of(address) == lower_ascii(domain);
}

bool meant_for(const Invitation &invitation, const std::string &own) {
  const auto names_own = [&](const Invitation &event) {
    return event.for_all ||
           std::find(event.attendees.begin(), event.attendees.end(),
                     lower_ascii(own)) != event.attendees.end();
  };
  return !invitation.cancel || (names_own(invitation) &&
                                std::all_of(invitation.dates.begin(),
                                            invitation.dates.end(), names_own));
}

void vouched_by(Invitation &invitation, const std::string &domain) {
  invitation.domain = lower_ascii(domain);
  for (Invitation &date : invitation.dates)
    date.domain = invitation.domain;
}

namespace {

// The event of a REQUEST or a CANCEL: all its VEVENTs share one UID and
// ORGANIZER (RFC 5546 3.2.2, 3.2.5), each date of it by its RECURRENCE-ID
std::optional<Invitation> invitation_of(const Component &calendar,
                                        const std::string &kind,
                                        const std::string &sender,
                                        const std::string &domain) {
  // The event, first, and the dates of it that differ, or one date alone
  std::vector<Invitation> found;
  size_t events = 0;
  for (const Component &c : calendar.children) {
    if (c.name != "VEVENT") continue;
    // The dates from one on, or up to it (RFC 5545 3.8.4.4), are not built:
    // the rest of the message is read (docs/protocols.md, D29)
    const Line *date = c.line("RECURRENCE-ID");
    if (date != nullptr && date->param("RANGE") != nullptr) continue;
    std::optional<Invitation> one = read_event(calendar, c, kind == "CANCEL");
    if (!one || found.size() > k_max_dates) return std::nullopt;
    one->sender = lower_ascii(sender);
    one->domain = domain;
    if (one->date.empty()) ++events;
    found.insert(one->date.empty() ? found.begin() : found.end(),
                 std::move(*one));
  }
  if (found.empty() || events > 1 || (events == 0 && found.size() > 1))
    return std::nullopt;
  Invitation out = std::move(found.front());
  for (size_t i = 1; i < found.size(); ++i) {
    // All of one event
    if (found[i].uid != out.uid || found[i].organizer != out.organizer ||
        (events == 1 && !out.repeats && !out.cancel))
      return std::nullopt;
    out.dates.push_back(std::move(found[i]));
  }
  return out;
}

// A REPLY (RFC 5546 3.2.3) from the attendee who answers, for themselves only
// (RFC 6047 2.2.1)
std::optional<Reply>
reply_of(const Component &calendar, const std::string &sender,
         const std::string &domain,
         const std::function<bool(const Reply &)> &signed_by_own) {
  const Component *event = nullptr;
  for (const Component &c : calendar.children) {
    if (c.name != "VEVENT") continue;
    if (event != nullptr) return std::nullopt; // one event, one answer
    event = &c;
  }
  if (event == nullptr || event->line("RECURRENCE-ID") != nullptr)
    return std::nullopt;
  const Line *uid = event->line("UID");
  const Line *stamp = event->line("DTSTAMP");
  if (uid == nullptr || uid->value.empty() ||
      uid->value.size() > k_max_source_uid || stamp == nullptr)
    return std::nullopt;
  const std::optional<When> at = parse_time(stamp->value, 1970);
  if (!at || at->form != Form::Utc) return std::nullopt;

  Reply out;
  out.uid = uid->value;
  out.guest = lower_ascii(sender);
  // The organizer it answers (RFC 5546 3.2.3), which must be the mailbox: a
  // signed answer sent on to another mailbox changes nothing there
  const Line *organizer = event->line("ORGANIZER");
  out.organizer = address_of(organizer);
  if (organizer != nullptr && out.organizer.empty()) return std::nullopt;
  out.stamp = at->seconds;
  // The version answered, which orders a guest's answers before their DTSTAMP
  // does (RFC 5546 2.1.5)
  if (const Line *sequence = event->line("SEQUENCE")) {
    if (!digits(sequence->value) || sequence->value.size() > 9)
      return std::nullopt;
    out.sequence = number(sequence->value);
  }
  // Only the sender's own answer, once
  for (const Line &line : event->lines) {
    if (line.name != "ATTENDEE") continue;
    if (address_of(&line) != out.guest || !out.answer.empty())
      return std::nullopt;
    const std::string *state = line.param("PARTSTAT");
    if (state == nullptr) return std::nullopt;
    out.answer = upper_ascii(*state);
    if (out.answer != "ACCEPTED" && out.answer != "DECLINED" &&
        out.answer != "TENTATIVE")
      return std::nullopt;
  }
  if (out.answer.empty()) return std::nullopt;
  // The originator (RFC 6047 3) last: a signature may need its key fetched.
  // A signed answer names its organizer, so that one sent on to another
  // mailbox cannot count there (docs/protocols.md, D11).
  if (!delivered_by_own(sender, domain) &&
      (out.organizer.empty() || !signed_by_own(out)))
    return std::nullopt;
  return out;
}

} // namespace

// What the METHOD says the calendar does (RFC 5546 1.4)
CalendarPart
read_calendar(const std::string &ics, const std::string &sender,
              const std::string &domain,
              const std::function<bool(const Reply &)> &signed_by_own) {
  CalendarPart out;
  const std::optional<Component> calendar = parse(ics);
  if (!calendar) return out;
  const Line *method = calendar->line("METHOD");
  if (method == nullptr) return out;
  const std::string kind = upper_ascii(method->value);
  if (kind == "REQUEST" || kind == "CANCEL")
    out.invitation = invitation_of(*calendar, kind, sender, domain);
  else if (kind == "REPLY")
    out.reply = reply_of(*calendar, sender, domain, signed_by_own);
  return out;
}

} // namespace ingest
