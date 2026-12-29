#include "calendar_store.h"

#include <algorithm>
#include <map>
#include <string_view>
#include <utility>
#include <variant>

#include "db.h"
#include "sha256.h"

namespace store {

namespace {

// Lines end in CRLF, and no other control character but a tab appears (RFC
// 5545 3.1, 3.3.11)
bool clean_lines(std::string_view block) {
  for (size_t i = 0; i < block.size(); ++i) {
    const auto c = static_cast<unsigned char>(block[i]);
    if (c == '\r') {
      if (i + 1 >= block.size() || block[i + 1] != '\n') return false;
      ++i;
    } else if (c == '\n' || c == 0x7f || (c < 0x20 && c != '\t')) {
      return false;
    }
  }
  return true;
}

// The block's lines, split on CRLF (RFC 5545 3.1)
std::vector<std::string_view> lines_of(std::string_view block) {
  std::vector<std::string_view> lines;
  size_t start = 0;
  while (true) {
    const size_t end = block.find("\r\n", start);
    if (end == std::string_view::npos) {
      lines.push_back(block.substr(start));
      return lines;
    }
    lines.push_back(block.substr(start, end - start));
    start = end + 2;
  }
}

// A name that needs no quoting or escaping in a URL or a property value
bool plain_name(std::string_view s, size_t max, std::string_view extra) {
  if (s.empty() || s.size() > max) return false;
  for (char c : s) {
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9');
    if (!alnum && extra.find(c) == std::string_view::npos) return false;
  }
  return true;
}

// The block's content lines, unfolded (RFC 5545 3.1): a line that starts
// with a space or a tab continues the one before
std::vector<std::string> unfolded(const std::vector<std::string_view> &raw) {
  std::vector<std::string> lines;
  for (std::string_view line : raw) {
    if (!lines.empty() && !line.empty() && (line[0] == ' ' || line[0] == '\t'))
      lines.back().append(line.substr(1));
    else lines.emplace_back(line);
  }
  return lines;
}

// The component a BEGIN or END line names, in upper case, or empty for any
// other line. A line is read in any case, as a parser reads it (RFC 5545 3.4,
// 3.6).
std::string component_of(const std::string &line, std::string_view keyword) {
  const size_t colon = line.find(':');
  if (colon == std::string::npos ||
      ingest::upper_ascii(line.substr(0, colon)) != keyword)
    return "";
  return ingest::upper_ascii(line.substr(colon + 1));
}

// A BEGIN or END line with parameters, which parsers read differently: some
// as a component's edge, others as a property
bool has_parameters(const std::string &line) {
  const size_t cut = line.find_first_of(":;");
  if (cut == std::string::npos || line[cut] != ';') return false;
  const std::string name = ingest::upper_ascii(line.substr(0, cut));
  return name == "BEGIN" || name == "END";
}

// The components a calendar holds, which no block may hold inside it
const std::string_view k_outer[] = {"VCALENDAR", "VEVENT", "VTIMEZONE"};

// Why `block` is not one `component` that has the property line `id_line`,
// or empty. It may hold subcomponents, such as a VALARM (RFC 5545 3.6, 3.6.6):
// one UID for a VEVENT (3.8.4.7), one TZID for a VTIMEZONE (3.6.5).
std::string invalid_block(std::string_view block, std::string_view component,
                          const std::string &id_line) {
  if (block.size() > k_max_event_bytes) return "the block is too large";
  if (!clean_lines(block))
    return "lines must end in CRLF, with no other control characters";
  // The first and last lines exactly as the webmail writes them, unfolded
  const std::vector<std::string_view> raw = lines_of(block);
  const std::vector<std::string> lines = unfolded(raw);
  if (lines.size() < 3 || lines.front() != "BEGIN:" + std::string(component) ||
      lines.back() != "END:" + std::string(component) ||
      raw.back() != lines.back())
    return "the block must be one " + std::string(component);
  // Subcomponents, such as a VALARM, must nest; the id is read only on the
  // block's own component, once
  const std::string id_name =
      ingest::upper_ascii(id_line.substr(0, id_line.find(':')));
  std::vector<std::string> open;
  int ids = 0;
  for (size_t i = 1; i + 1 < lines.size(); ++i) {
    if (has_parameters(lines[i]))
      return "the block has a BEGIN or END line with parameters";
    const std::string begins = component_of(lines[i], "BEGIN");
    const std::string ends = component_of(lines[i], "END");
    for (std::string_view outer : k_outer) {
      if (begins == outer || ends == outer)
        return "the block holds another " + std::string(outer);
    }
    if (!begins.empty()) {
      open.push_back(begins);
    } else if (!ends.empty()) {
      if (open.empty() || open.back() != ends)
        return "the block's components do not nest";
      open.pop_back();
    } else if (open.empty() &&
               ingest::upper_ascii(lines[i].substr(
                   0, lines[i].find_first_of(":;"))) == id_name) {
      if (lines[i] != id_line) return "the block has another " + id_name;
      ++ids;
    }
  }
  if (!open.empty()) return "the block's components do not nest";
  if (ids != 1)
    return ids == 0 ? "the block has no " + id_line
                    : "the block has more than one " + id_name;
  return "";
}

// Of an invitation. One its sender cancelled, a date its sender took out of a
// repeat, and one a member deleted, have a row and no event.
enum InvitationState : int64_t {
  Unanswered = 0,
  Accepted = 1,
  Deleted = 2,
  CalledOff = 3
};

// An invitation's event has a uid that starts so, and no other event
const std::string_view k_invitation_prefix = "invitation-";

std::string invalid_event(const Event &event) {
  if (!plain_name(event.uid, k_max_uid, "@._-"))
    return "the uid must be letters, digits and @._- only";
  if (event.starts < 0 || event.ends < event.starts)
    return "the event must end after it starts";
  return invalid_block(event.vevent, "VEVENT", "UID:" + event.uid);
}

std::string invalid_zones(const std::vector<TimeZone> &zones) {
  if (zones.size() > k_max_zones_per_event)
    return "too many time zones in one event";
  for (const TimeZone &zone : zones) {
    if (!plain_name(zone.tzid, 64, "/_+-"))
      return "the time zone must be an IANA name";
    std::string why =
        invalid_block(zone.block, "VTIMEZONE", "TZID:" + zone.tzid);
    if (!why.empty()) return why;
  }
  return "";
}

// Drops the zones no event names any more
bool drop_unused_zones(sqlite3 *file) {
  db::Stmt drop(file, "DELETE FROM zones WHERE NOT EXISTS (SELECT 1 FROM "
                      "event_zones e WHERE e.tzid = zones.tzid)");
  return drop && drop.done();
}

} // namespace

// Folds a line we write ourselves at 75 octets, as RFC 5545 3.1 asks, without
// splitting a UTF-8 character. Where no character starts in the room, as in
// bytes that are not UTF-8, it cuts where the room ends.
void append_line(std::string &out, std::string_view line) {
  size_t taken = 0;
  size_t room = 75;
  while (line.size() - taken > room) {
    size_t cut = taken + room;
    while (cut > taken &&
           (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80)
      --cut;
    if (cut == taken) cut = taken + room;
    out.append(line.substr(taken, cut - taken));
    out.append("\r\n ");
    taken = cut;
    room = 74; // the leading space counts
  }
  out.append(line.substr(taken));
  out.append("\r\n");
}

namespace {

// A TEXT value, escaped (RFC 5545 3.3.11)
std::string text_value(std::string_view s) {
  std::string out;
  for (char c : s) {
    if (c == '\\' || c == ';' || c == ',') out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

// Lines as one block, folded (RFC 5545 3.1), with no line end after its last
std::string block_of(const std::vector<std::string> &lines) {
  std::string out;
  for (const std::string &line : lines)
    append_line(out, line);
  out.resize(out.size() - 2);
  return out;
}

// A stored block as it is served: folded anew at 75 octets (RFC 5545 3.1),
// whatever folding its writer chose, such as the 76-octet continuation lines
// of the webmail's ical.js (docs/protocols.md, D6)
std::string refolded(const std::string &block) {
  return block_of(unfolded(lines_of(block)));
}

// A stored block with its lines unfolded, joined by CRLF: a property is found
// whole, wherever its writer folded it
std::string unfolded_block(const std::string &block) {
  std::string out;
  for (const std::string &line : unfolded(lines_of(block)))
    out.append(out.empty() ? "" : "\r\n").append(line);
  return out;
}

// Whether an answer can go to the organizer, naming the sender's uid of the
// event (RFC 5546 3.2.3). Decided when the row is written: a row keeps no
// organizer otherwise.
bool answerable(const std::string &organizer, const std::string &source) {
  return valid_address(organizer) && !source.empty() &&
         !has_control_character(source);
}

// A TEXT value unescaped (RFC 5545 3.3.11), on one line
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

// A content line's name, in upper case, its parameters as written, quotes
// and all, and its value, or nullopt when it has no value (RFC 5545 3.1, 3.2)
struct Parts {
  std::string name;
  std::vector<std::string> params;
  std::string value;
};

std::optional<Parts> parts_of(const std::string &line) {
  Parts out;
  bool named = false;
  bool quoted = false;
  size_t start = 0;
  for (size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (c == '"') quoted = !quoted;
    if (quoted || (c != ';' && c != ':')) continue;
    const std::string piece = line.substr(start, i - start);
    if (named) out.params.push_back(piece);
    else out.name = ingest::upper_ascii(piece);
    named = true;
    start = i + 1;
    if (c == ':') {
      out.value = line.substr(start);
      return out;
    }
  }
  return std::nullopt;
}

// The event's own properties, with their place in its unfolded `lines`: not
// its BEGIN and END lines, nor those of a component in it, such as an alarm
std::vector<std::pair<size_t, Parts>>
properties_of(const std::vector<std::string> &lines) {
  std::vector<std::pair<size_t, Parts>> out;
  int depth = 0;
  for (size_t i = 1; i + 1 < lines.size(); ++i) {
    const int edge = !component_of(lines[i], "BEGIN").empty() ? 1
                     : !component_of(lines[i], "END").empty() ? -1
                                                              : 0;
    depth += edge;
    if (depth != 0 || edge != 0) continue;
    if (std::optional<Parts> parts = parts_of(lines[i]))
      out.emplace_back(i, std::move(*parts));
  }
  return out;
}

// Why an event, one VEVENT block, would leave the feed or an invitation of it
// invalid, or empty. It must have one DTSTAMP and one DTSTART, as a calendar
// without METHOD asks (RFC 5545 3.6.1), and a VTIMEZONE among `zones` for
// each TZID it names (RFC 5545 3.2.19).
std::string incomplete_event(const Event &event,
                             const std::vector<TimeZone> &zones) {
  int stamps = 0;
  int starts = 0;
  for (const auto &property : properties_of(unfolded(lines_of(event.vevent)))) {
    const Parts &parts = property.second;
    stamps += parts.name == "DTSTAMP" ? 1 : 0;
    starts += parts.name == "DTSTART" ? 1 : 0;
    for (const std::string &param : parts.params) {
      if (ingest::upper_ascii(param.substr(0, 5)) != "TZID=") continue;
      std::string tzid = param.substr(5);
      if (tzid.size() >= 2 && tzid.front() == '"' && tzid.back() == '"')
        tzid = tzid.substr(1, tzid.size() - 2);
      if (std::none_of(zones.begin(), zones.end(),
                       [&](const TimeZone &z) { return z.tzid == tzid; }))
        return "the event names a time zone it sends no VTIMEZONE for: " + tzid;
    }
  }
  if (stamps != 1) return "the event must have one DTSTAMP";
  if (starts != 1) return "the event must have one DTSTART";
  return "";
}

// The start of a calendar sent by mail, ending in CRLF: PRODID, VERSION and
// METHOD (RFC 5545 3.7.2–3.7.4, RFC 5546 1.4)
std::string calendar_head(const std::string &method) {
  return block_of({"BEGIN:VCALENDAR", "PRODID:-//email-canister//calendar//EN",
                   "VERSION:2.0", "METHOD:" + method}) +
         "\r\n";
}

bool is_invitation(const std::string &uid) {
  return uid.compare(0, k_invitation_prefix.size(), k_invitation_prefix) == 0;
}

// The block with each guest's recorded answer in their line, as its PARTSTAT
// (RFC 5545 3.2.12), or nullopt when the database failed. The answers are kept
// apart from the block, so that a member's save of a copy read before an
// answer came keeps it.
std::optional<std::string> with_answers(sqlite3 *file, const std::string &uid,
                                        const std::string &block) {
  std::map<std::string, std::string> answers;
  db::Stmt select(file,
                  "SELECT guest, answer FROM guest_answers WHERE uid = ?");
  if (!select) return std::nullopt;
  select.text(1, uid);
  while (select.row())
    answers[select.column_text(0)] = select.column_text(1);
  if (select.failed()) return std::nullopt;
  if (answers.empty()) return block;
  std::vector<std::string> lines = unfolded(lines_of(block));
  bool changed = false;
  for (const auto &[i, parts] : properties_of(lines)) {
    if (parts.name != "ATTENDEE") continue;
    const auto answer = answers.find(ingest::address_of(parts.value));
    if (answer == answers.end()) continue;
    std::string line = "ATTENDEE";
    for (const std::string &param : parts.params) {
      if (ingest::upper_ascii(param.substr(0, 9)) != "PARTSTAT=")
        line += ";" + param;
    }
    line += ";PARTSTAT=" + answer->second + ":" + parts.value;
    if (line != lines[i]) {
      lines[i] = std::move(line);
      changed = true;
    }
  }
  return changed ? block_of(lines) : block;
}

std::string digest(const std::string &text) {
  return sha256_hex(reinterpret_cast<const uint8_t *>(text.data()),
                    text.size());
}

// The uid of an invitation's event: only the same sender, vouched for by the
// same domain and naming the same organizer and event, gets to it. That domain
// is the envelope's, whose SPF the gateway checks, or the From domain when its
// DKIM signature verifies (docs/protocols.md, D34). Its key is the UID,
// and RECURRENCE-ID for one date (RFC 5546 2.1.5 rule 1); only the organizer
// changes it (RFC 5546 6.1, RFC 6047 2.2.1).
std::string invitation_uid(const ingest::Invitation &invitation,
                           const std::string &date) {
  return std::string(k_invitation_prefix) +
         digest(invitation.sender + "\n" + invitation.domain + "\n" +
                invitation.organizer + "\n" + invitation.uid +
                (date.empty() ? "" : "\n" + date));
}

const char *const k_select_invitation_zones =
    "SELECT tzid, block FROM invitation_zones WHERE uid = ? ORDER BY tzid";

// The zones of an invitation, or nullopt when they cannot be read. `select`
// is k_select_invitation_zones, prepared once for many invitations.
std::optional<std::vector<TimeZone>> invitation_zones(db::Stmt &select,
                                                      const std::string &uid) {
  select.reset();
  select.text(1, uid);
  std::vector<TimeZone> out;
  while (select.row())
    out.push_back({select.column_text(0), select.column_text(1)});
  if (select.failed()) return std::nullopt;
  return out;
}

void replace_all(std::string &text, const std::string &from,
                 const std::string &to) {
  for (size_t at = text.find(from); at != std::string::npos;
       at = text.find(from, at + to.size()))
    text.replace(at, from.size(), to);
}

// Removes the event; db::changes() then says whether there was one
bool remove_event(sqlite3 *file, const std::string &uid) {
  db::Stmt zones(file, "DELETE FROM invitation_zones WHERE uid = ?");
  db::Stmt answers(file, "DELETE FROM guest_answers WHERE uid = ?");
  db::Stmt event(file, "DELETE FROM events WHERE uid = ?");
  return zones && answers && event && zones.text(1, uid).done() &&
         answers.text(1, uid).done() && event.text(1, uid).done();
}

bool remove_invitation(sqlite3 *file, const std::string &uid) {
  db::Stmt row(file, "DELETE FROM invitations WHERE uid = ?");
  return row && row.text(1, uid).done() && remove_event(file, uid);
}

// Removes the events of a repeat's dates, or with `rows` their rows too: the
// dates `which` holds for
bool remove_dates(sqlite3 *file, const std::string &series,
                  const std::string &which, bool rows) {
  const std::string dates = "series = ?1 AND series != '' AND (" + which + ")";
  const std::string listed =
      " WHERE uid IN (SELECT uid FROM invitations WHERE " + dates + ")";
  db::Stmt zones(file, ("DELETE FROM invitation_zones" + listed).c_str());
  db::Stmt events(file, ("DELETE FROM events" + listed).c_str());
  db::Stmt row(file, ("DELETE FROM invitations WHERE " + dates).c_str());
  return zones && events && row && zones.text(1, series).done() &&
         events.text(1, series).done() && (!rows || row.text(1, series).done());
}

const char *const k_select_dates = "SELECT date FROM invitations WHERE "
                                   "series = ?1 AND series != ''";

// Takes the dates with a row of their own out of a repeat as it is served, as
// EXDATE lines in the start's form (RFC 5545 3.8.5.1, 3.8.4.4).
// `select` is k_select_dates, prepared once for many events. A date in a zone
// the event has not is left.
bool add_exceptions(db::Stmt &select, const std::string &uid,
                    const std::vector<TimeZone> &zones, std::string &vevent) {
  // The block is ours: no text in it holds a line break, and these lines are
  // too short to be folded
  const size_t at = vevent.find("\r\nSTATUS:");
  if (at == std::string::npos || vevent.find("\r\nRRULE:") == std::string::npos)
    return true;
  std::string lines;
  select.reset();
  select.text(1, uid);
  while (select.row()) {
    const std::string date = select.column_text(0);
    const bool known =
        date.compare(0, 6, ";TZID=") != 0 ||
        std::any_of(zones.begin(), zones.end(), [&](const TimeZone &zone) {
          return date.compare(6, zone.tzid.size() + 1, zone.tzid + ":") == 0;
        });
    const std::string line = "\r\nEXDATE" + date;
    if (known && vevent.find(line + "\r\n") == std::string::npos) lines += line;
  }
  if (select.failed()) return false;
  vevent.insert(at, lines);
  return true;
}

// What is stored of an invitation
struct Known {
  // SEQUENCE, then DTSTAMP, orders its versions (RFC 5546 2.1.5 rules 2, 4)
  std::pair<int64_t, int64_t> version;
  int64_t state{Unanswered};
};

// False on failure; `out` stays empty when there is none
bool known_invitation(sqlite3 *file, const std::string &uid,
                      std::optional<Known> &out) {
  db::Stmt select(file, "SELECT sequence, stamp, state FROM invitations "
                        "WHERE uid = ?");
  if (!select) return false;
  if (!select.text(1, uid).row()) return !select.failed();
  out = Known{{select.column_integer(0), select.column_integer(1)},
              select.column_integer(2)};
  return true;
}

// Where the part `;name=value` of a rule's line starts and how long it is, or
// npos (RFC 5545 3.3.10)
std::pair<size_t, size_t> rule_part(const std::string &line,
                                    const std::string &name) {
  const size_t at = line.find(";" + name + "=");
  if (at == std::string::npos) return {at, 0};
  return {at, std::min(line.find(';', at + 1), line.size()) - at};
}

// The lines of a block that say when its event is, without the dates it lacks
// and without where a repeat ends
std::vector<std::string> times_in(const std::vector<std::string> &lines) {
  std::vector<std::string> out;
  for (const std::string &line : lines) {
    const std::string name = line.substr(0, line.find_first_of(":;"));
    if (name != "DTSTART" && name != "RRULE") continue;
    out.push_back(line);
    for (const char *part : {"UNTIL", "COUNT"}) {
      const auto [at, length] = rule_part(line, part);
      if (name == "RRULE" && at != std::string::npos)
        out.back().erase(at, length);
    }
  }
  return out;
}

// The last day of a repeat, as YYYY-MM-DD in UTC, where its lines name one
std::string last_day_in(const std::vector<std::string> &lines) {
  for (const std::string &line : lines) {
    if (line.compare(0, 6, "RRULE:") != 0) continue;
    const size_t at = rule_part(line, "UNTIL").first;
    if (at != std::string::npos)
      return line.substr(at + 7, 4) + "-" + line.substr(at + 11, 2) + "-" +
             line.substr(at + 13, 2);
  }
  return "";
}

// Whether the event is stored, and repeats
std::optional<bool> is_repeat(sqlite3 *file, const std::string &uid) {
  // The block is ours: no text in it holds a line break
  db::Stmt read(file,
                "SELECT instr(vevent, ?2) > 0 FROM events WHERE uid = ?1");
  if (!read) return std::nullopt;
  if (read.text(1, uid).text(2, "\r\nRRULE:").row())
    return read.column_integer(0) != 0;
  if (read.failed()) return std::nullopt;
  return false;
}

// The lines of an event as stored, unfolded, or nullopt when it is not there
std::optional<std::vector<std::string>> stored_lines(sqlite3 *file,
                                                     const std::string &uid) {
  db::Stmt read(file, "SELECT vevent FROM events WHERE uid = ?");
  if (!read || !read.text(1, uid).row()) return std::nullopt;
  return unfolded(lines_of(read.column_text(0)));
}

// Each zone stored for the feed's events is served once (RFC 5545 3.2.19);
// a member's event stored before docs/protocols.md, D26, was fixed may name a
// TZID it stored no zone for.
// Leaves of an invitation's zones those the feed must have right before its
// event: not the ones `served` has, by name. One whose name another zone has
// gets a name of its own, in `vevent` too. False when that name is taken as
// well, also by another zone of the event, made up to have it.
bool zones_to_serve(const std::map<std::string, std::string> &served,
                    std::vector<TimeZone> &zones, std::string &vevent) {
  std::vector<TimeZone> out;
  for (TimeZone &zone : zones) {
    auto taken = served.find(zone.tzid);
    if (taken != served.end() && taken->second != zone.block) {
      const std::string name =
          zone.tzid + "-" + digest(zone.block).substr(0, 8);
      for (const char *property : {"\r\nDTSTART", "\r\nDTEND", "\r\nEXDATE"})
        replace_all(vevent, property + (";TZID=" + zone.tzid + ":"),
                    property + (";TZID=" + name + ":"));
      replace_all(zone.block, "\r\nTZID:" + zone.tzid + "\r\n",
                  "\r\nTZID:" + name + "\r\n");
      zone.tzid = name;
      taken = served.find(name);
    }
    if (taken != served.end()) {
      if (taken->second != zone.block) return false;
      continue;
    }
    const std::string &name = zone.tzid;
    if (std::any_of(out.begin(), out.end(),
                    [&](const TimeZone &z) { return z.tzid == name; }))
      return false;
    out.push_back(std::move(zone));
  }
  zones = std::move(out);
  return true;
}

// Adds or replaces the event's row, and returns its id
std::optional<int64_t> upsert_event(sqlite3 *file, const Event &event) {
  db::Stmt upsert(file,
                  "INSERT INTO events(uid, vevent, starts, ends, modified_ns) "
                  "VALUES(?1, ?2, ?3, ?4, ?5) ON CONFLICT(uid) DO UPDATE SET "
                  "vevent = ?2, starts = ?3, ends = ?4, modified_ns = ?5 "
                  "RETURNING id");
  if (!upsert || !upsert.text(1, event.uid)
                      .text(2, event.vevent)
                      .integer(3, event.starts)
                      .integer(4, event.ends)
                      .integer(5, event.modified_ns)
                      .row())
    return std::nullopt;
  const int64_t id = upsert.column_integer(0);
  if (!upsert.done()) return std::nullopt;
  return id;
}

// Removes an unanswered invitation to make room. A date stays out of its
// repeat.
bool evict(sqlite3 *file, const std::string &uid) {
  db::Stmt date(
      file, "UPDATE invitations SET state = 3 WHERE uid = ? AND EXISTS("
            "SELECT 1 FROM invitations w WHERE w.uid = invitations.series)");
  if (!date || !date.text(1, uid).done()) return false;
  if (db::changes(file) != 0) return remove_event(file, uid);
  return remove_dates(file, uid, "state = 3", true) &&
         remove_invitation(file, uid);
}

// Whether one more invitation fits, in a state of its own. At the cap of the
// unanswered, one that is over makes room.
std::optional<bool> invitation_fits(sqlite3 *file, int64_t state,
                                    int64_t now_seconds) {
  db::Stmt events(file, "SELECT count(*) FROM events");
  db::Stmt unanswered(file, "SELECT count(*) FROM invitations WHERE state = 0");
  db::Stmt over(file, "SELECT i.uid FROM invitations i JOIN events e "
                      "ON e.uid = i.uid WHERE i.state = 0 AND e.ends < ? "
                      "ORDER BY e.ends LIMIT 1");
  if (!events || !unanswered || !over || !events.row() || !unanswered.row())
    return std::nullopt;
  if (events.column_integer(0) >= k_max_events) return false;
  if (state != Unanswered || unanswered.column_integer(0) < k_max_unanswered)
    return true;
  if (!over.integer(1, now_seconds).row()) {
    if (over.failed()) return std::nullopt;
    return false;
  }
  const std::string uid = over.column_text(0);
  over.reset();
  if (!evict(file, uid)) return std::nullopt;
  return true;
}

} // namespace

std::optional<EventPage> list_events(const Mailbox &box, int64_t from,
                                     int64_t to, std::optional<int64_t> cursor,
                                     int64_t limit, size_t max_bytes) {
  db::Stmt select(box.file,
                  "SELECT id, e.uid, vevent, starts, ends, modified_ns, "
                  "i.sender, i.state, i.organizer "
                  // The half-open window [from, to): an event that ends at
                  // `from` is over, and one with no length is in it when it
                  // starts there
                  "FROM events e LEFT JOIN invitations i ON i.uid = e.uid "
                  "WHERE ends >= ?1 "
                  "AND (ends > ?1 OR ends = starts) AND starts < ?2 "
                  "AND id > ?3 ORDER BY id LIMIT ?4");
  db::Stmt select_zones(box.file, k_select_invitation_zones);
  db::Stmt select_dates(box.file, k_select_dates);
  if (!select || !select_zones || !select_dates) return std::nullopt;
  select.integer(1, from).integer(2, to).integer(3, cursor.value_or(0));
  select.integer(4, limit + 1);
  EventPage page;
  size_t bytes = 0;
  while (select.row()) {
    Event e;
    e.row = select.column_integer(0);
    e.uid = select.column_text(1);
    e.vevent = select.column_text(2);
    e.starts = select.column_integer(3);
    e.ends = select.column_integer(4);
    e.modified_ns = select.column_integer(5);
    size_t size = e.vevent.size();
    if (!select.column_is_null(6)) {
      std::optional<std::vector<TimeZone>> zones =
          invitation_zones(select_zones, e.uid);
      if (!zones || !add_exceptions(select_dates, e.uid, *zones, e.vevent))
        return std::nullopt;
      size = e.vevent.size();
      for (const TimeZone &z : *zones)
        size += z.block.size();
      e.invitation = InvitationInfo{select.column_text(6),
                                    select.column_integer(7) == Accepted,
                                    std::move(*zones), select.column_text(8)};
    }
    // One more than fits says there is more: the page ends before it
    if (static_cast<int64_t>(page.items.size()) == limit ||
        (!page.items.empty() && bytes + size > max_bytes)) {
      page.cursor = page.items.back().row;
      break;
    }
    bytes += size;
    page.items.push_back(std::move(e));
  }
  if (select.failed()) return std::nullopt;
  return page;
}

std::optional<std::string> put_event(const Mailbox &box, const Event &event,
                                     const std::vector<TimeZone> &zones) {
  if (is_invitation(event.uid))
    return "the event is an invitation, which only its sender changes";
  std::string why = invalid_event(event);
  if (why.empty()) why = invalid_zones(zones);
  if (why.empty()) why = incomplete_event(event, zones);
  if (!why.empty()) return why;

  MailboxWrite write(box);
  if (!write) return std::nullopt;
  db::Stmt known(box.file, "SELECT id FROM events WHERE uid = ?");
  if (!known) return std::nullopt;
  if (!known.text(1, event.uid).row()) {
    if (known.failed()) return std::nullopt;
    db::Stmt count(box.file, "SELECT count(*) FROM events");
    if (!count || !count.row()) return std::nullopt;
    if (count.column_integer(0) >= k_max_events)
      return "the calendar is full: it holds " + std::to_string(k_max_events) +
             " events";
  }
  // With the answers its guests sent, unless they would make it too large:
  // they stay recorded
  Event stored = event;
  const std::optional<std::string> answered =
      with_answers(box.file, event.uid, event.vevent);
  if (!answered) return std::nullopt;
  if (answered->size() <= k_max_event_bytes) stored.vevent = *answered;
  const std::optional<int64_t> id = upsert_event(box.file, stored);
  if (!id) return std::nullopt;

  // The event names these zones now, and only these
  db::Stmt forget(box.file, "DELETE FROM event_zones WHERE event_id = ?");
  // A zone already stored keeps its block: other events read their times in
  // it, and a block sent with this one, from a newer zone list perhaps,
  // would move them
  db::Stmt zone(box.file,
                "INSERT OR IGNORE INTO zones(tzid, block) VALUES(?1, ?2)");
  db::Stmt name(box.file, "INSERT OR IGNORE INTO event_zones(event_id, tzid) "
                          "VALUES(?, ?)");
  if (!forget || !zone || !name || !forget.integer(1, *id).done())
    return std::nullopt;
  for (const TimeZone &z : zones) {
    zone.reset();
    name.reset();
    if (!zone.text(1, z.tzid).text(2, z.block).done() ||
        !name.integer(1, *id).text(2, z.tzid).done())
      return std::nullopt;
  }
  if (!drop_unused_zones(box.file)) return std::nullopt;
  if (!zones.empty()) {
    db::Stmt count(box.file, "SELECT count(*) FROM zones");
    if (!count || !count.row()) return std::nullopt;
    if (count.column_integer(0) > k_max_zones)
      return "the calendar names too many time zones";
  }
  if (!write.commit()) return std::nullopt;
  return "";
}

std::optional<bool> delete_event(const Mailbox &box, const std::string &uid) {
  MailboxWrite write(box);
  db::Stmt names(box.file, "DELETE FROM event_zones WHERE event_id IN "
                           "(SELECT id FROM events WHERE uid = ?)");
  // With a repeating event go the dates of it that differ
  const std::optional<bool> repeat = is_repeat(box.file, uid);
  db::Stmt invited(box.file,
                   "UPDATE invitations SET state = 2 WHERE state < 2 AND "
                   "(uid = ?1 OR (?2 AND series = ?1 AND series != ''))");
  if (!write || !repeat || !names || !invited || !names.text(1, uid).done() ||
      !invited.text(1, uid).integer(2, *repeat ? 1 : 0).done() ||
      !remove_dates(box.file, uid, "state = 2", false))
    return std::nullopt;
  if (!remove_event(box.file, uid)) return std::nullopt;
  if (db::changes(box.file) == 0) return false; // rolled back: nothing changed
  if (!drop_unused_zones(box.file) || !write.commit()) return std::nullopt;
  return true;
}

std::optional<bool> accept_invitation(const Mailbox &box,
                                      const std::string &uid) {
  MailboxWrite write(box);
  // With a repeat, the dates of it that differ. An event that does not repeat
  // has none: what its sender sent as dates of it are events the member has
  // not answered.
  const std::optional<bool> repeat = is_repeat(box.file, uid);
  db::Stmt accept(box.file,
                  "UPDATE invitations SET state = 1 WHERE state = 0 AND "
                  "(uid = ?1 OR (?2 AND series = ?1 AND series != ''))");
  if (!write || !repeat || !accept ||
      !accept.text(1, uid).integer(2, *repeat ? 1 : 0).done())
    return std::nullopt;
  if (db::changes(box.file) == 0) return false; // rolled back: nothing changed
  if (!write.commit()) return std::nullopt;
  return true;
}

// A REPLY (RFC 5546 3.2.3): ORGANIZER, the answering ATTENDEE with its
// PARTSTAT, the sender's UID, the SEQUENCE answered, a DTSTAMP of now, the
// times, and a VTIMEZONE for each zone they name (RFC 5545 3.2.19)
std::optional<std::string> answer_of(const Mailbox &box, const std::string &uid,
                                     bool accept, const std::string &attendee,
                                     int64_t now_seconds, Answer &out) {
  db::Stmt select(box.file,
                  "SELECT i.state, i.sequence, w.uid, w.state, w.sequence, "
                  "i.organizer, i.source, "
                  "strftime('%Y%m%dT%H%M%SZ', ?2, 'unixepoch') "
                  "FROM invitations i LEFT JOIN invitations w "
                  "ON i.series != '' AND w.uid = i.series WHERE i.uid = ?1");
  if (!select) return std::nullopt;
  if (!select.text(1, uid).integer(2, now_seconds).row())
    return select.failed() ? std::nullopt
                           : std::optional<std::string>("no such invitation");
  out.event = uid;
  int64_t state = select.column_integer(0);
  int64_t sequence = select.column_integer(1);
  out.organizer = select.column_text(5);
  const std::string source = select.column_text(6);
  const std::string stamp = select.column_text(7);
  if (!select.column_is_null(2)) {
    // One date of a repeat is answered with its whole event. A date whose
    // event was deleted, or does not repeat, is not: the answer would be the
    // other event's.
    const std::string whole = select.column_text(2);
    const std::optional<bool> repeats = is_repeat(box.file, whole);
    if (!repeats) return std::nullopt;
    if (!*repeats) return "this date cannot be answered by mail";
    out.event = whole;
    state = select.column_integer(3);
    sequence = select.column_integer(4);
  }
  if (state == CalledOff) return "the invitation is canceled";
  if (state != Unanswered && state != Accepted) return "no such invitation";
  if (out.organizer.empty())
    return "this invitation cannot be answered by mail";
  const std::optional<std::vector<std::string>> lines =
      stored_lines(box.file, out.event);
  if (!lines) return std::nullopt;
  std::string summary;
  // When the event is: a calendar service finds the event by its uid, but
  // loads none from an answer that lacks its start
  std::vector<std::string> times;
  for (const std::string &line : *lines) {
    if (line.compare(0, 8, "SUMMARY:") == 0) summary = line.substr(8);
    const std::string name = line.substr(0, line.find_first_of(":;"));
    if (name == "DTSTART" || name == "DTEND" || name == "DURATION" ||
        name == "RRULE")
      times.push_back(line);
  }
  // The zones those times name
  db::Stmt select_zones(box.file, k_select_invitation_zones);
  if (!select_zones) return std::nullopt;
  const std::optional<std::vector<TimeZone>> zones =
      invitation_zones(select_zones, out.event);
  if (!zones) return std::nullopt;

  out.title = plain_text(summary);
  out.ics = calendar_head("REPLY");
  for (const TimeZone &zone : *zones)
    out.ics += zone.block + "\r\n";
  std::vector<std::string> reply = {"BEGIN:VEVENT", "UID:" + source};
  reply.insert(reply.end(), times.begin(), times.end());
  reply.insert(reply.end(),
               {"DTSTAMP:" + stamp, "SEQUENCE:" + std::to_string(sequence),
                "ORGANIZER:mailto:" + out.organizer,
                std::string("ATTENDEE;PARTSTAT=") +
                    (accept ? "ACCEPTED" : "DECLINED") +
                    ":mailto:" + attendee});
  if (!summary.empty()) reply.push_back("SUMMARY:" + summary);
  reply.push_back("END:VEVENT");
  reply.push_back("END:VCALENDAR");
  out.ics += block_of(reply) + "\r\n";
  return "";
}

// A REQUEST (RFC 5546 3.2.2), the stored event as it is, or a CANCEL (3.2.5)
// with a SEQUENCE above the event's (2.1.4), from the event's ORGANIZER: a
// REQUEST to guests among its ATTENDEEs, a CANCEL also to guests taken off
std::optional<std::string> invite_of(const Mailbox &box, const std::string &uid,
                                     const std::string &organizer,
                                     const std::vector<std::string> &guests,
                                     bool cancel, int64_t now_seconds,
                                     Invite &out) {
  if (guests.empty()) return "the event has no guests to send to";
  if (guests.size() > k_max_guests)
    return "too many guests: at most " + std::to_string(k_max_guests);
  if (is_invitation(uid))
    return "the event is an invitation, which only its sender sends";
  db::Stmt select(box.file, "SELECT vevent, "
                            "strftime('%Y%m%dT%H%M%SZ', ?2, 'unixepoch') "
                            "FROM events WHERE uid = ?1");
  if (!select) return std::nullopt;
  if (!select.text(1, uid).integer(2, now_seconds).row())
    return select.failed() ? std::nullopt
                           : std::optional<std::string>("no such event");
  const std::string block = select.column_text(0);
  const std::string stamp = select.column_text(1);
  const std::string own = ingest::lower_ascii(organizer);
  bool organized = false;
  int64_t sequence = 0;
  std::vector<std::string> attendees;
  std::vector<std::string> times;
  std::string organizer_line;
  std::string summary;
  bool titled = false;
  std::vector<std::string> lines = unfolded(lines_of(block));
  for (const auto &[i, parts] : properties_of(lines)) {
    if (parts.name == "ORGANIZER") {
      organized = ingest::address_of(parts.value) == own;
      organizer_line = lines[i];
    } else if (parts.name == "ATTENDEE") {
      attendees.push_back(ingest::address_of(parts.value));
    } else if (parts.name == "SEQUENCE") {
      const std::string &n = parts.value;
      if (n.empty() || n.size() > 9 ||
          !std::all_of(n.begin(), n.end(),
                       [](char c) { return c >= '0' && c <= '9'; }))
        return "the event's SEQUENCE is not a number";
      sequence = std::stoll(n);
    } else if (parts.name == "SUMMARY") {
      summary = parts.value;
      titled = true;
    } else if (parts.name == "DTSTART" || parts.name == "DTEND" ||
               parts.name == "DURATION" || parts.name == "RRULE" ||
               parts.name == "RDATE" || parts.name == "EXDATE") {
      times.push_back(lines[i]);
    }
  }
  if (!organized) return "the event is not organized from this mailbox";
  for (const std::string &guest : guests) {
    const std::string address = ingest::lower_ascii(guest);
    if (!valid_address(address)) return "invalid address: " + guest;
    if (address == own) return "the organizer is not one of the guests";
    // A guest taken off the event is told it is cancelled
    if (!cancel && std::find(attendees.begin(), attendees.end(), address) ==
                       attendees.end())
      return guest + " is not a guest of the event";
  }
  db::Stmt select_zones(box.file,
                        "SELECT z.block FROM zones z JOIN event_zones n ON "
                        "n.tzid = z.tzid JOIN events e ON e.id = n.event_id "
                        "WHERE e.uid = ? ORDER BY z.tzid");
  if (!select_zones) return std::nullopt;
  select_zones.text(1, uid);
  out.ics = calendar_head(cancel ? "CANCEL" : "REQUEST");
  while (select_zones.row())
    out.ics += refolded(select_zones.column_text(0)) + "\r\n";
  if (select_zones.failed()) return std::nullopt;

  out.title = plain_text(summary);
  if (cancel) {
    // A later version than any the guests had
    std::vector<std::string> cancelled = {
        "BEGIN:VEVENT", "UID:" + uid, "DTSTAMP:" + stamp,
        "SEQUENCE:" + std::to_string(sequence + 1), organizer_line};
    for (const std::string &guest : guests)
      cancelled.push_back("ATTENDEE:mailto:" + ingest::lower_ascii(guest));
    cancelled.insert(cancelled.end(), times.begin(), times.end());
    if (!summary.empty()) cancelled.push_back("SUMMARY:" + summary);
    // The whole event is called off when the guests told are still on it, as
    // before a delete; a guest taken off is told without STATUS (RFC 5546
    // 3.2.5)
    if (std::all_of(guests.begin(), guests.end(), [&](const std::string &g) {
          return std::find(attendees.begin(), attendees.end(),
                           ingest::lower_ascii(g)) != attendees.end();
        }))
      cancelled.push_back("STATUS:CANCELLED");
    cancelled.push_back("END:VEVENT");
    out.ics += block_of(cancelled);
  } else {
    // A REQUEST has a SUMMARY, which may be empty (RFC 5546 3.2.2)
    if (!titled) lines.insert(lines.end() - 1, "SUMMARY:");
    out.ics += block_of(lines);
  }
  out.ics += "\r\nEND:VCALENDAR\r\n";
  return "";
}

// A guest's REPLY (RFC 5546 3.2.3), later than their last by SEQUENCE, then
// DTSTAMP (2.1.5 rules 2, 4), sets their PARTSTAT in the event that invites
// them, which `organizer`, the mailbox's own address, organizes
// The event `reply` answers, when the answer names the mailbox as its
// organizer, or none, and it is a member's event that the mailbox organizes, as
// invite_of requires, and that invites the guest; Failed when it cannot be
// read
struct Answered {
  std::string block;
  int64_t sequence{0}; // the event's
};
static std::variant<Applied, Answered>
answered_event(sqlite3 *file, const ingest::Reply &reply,
               const std::string &organizer) {
  const std::string own = ingest::lower_ascii(organizer);
  // An answer to someone else's event of the same UID, as a signed one sent
  // on to this mailbox, changes nothing
  if (is_invitation(reply.uid) ||
      (!reply.organizer.empty() && reply.organizer != own))
    return Applied::Unchanged;
  std::string block;
  {
    db::Stmt read(file, "SELECT vevent FROM events WHERE uid = ?");
    if (!read) return Applied::Failed;
    if (!read.text(1, reply.uid).row())
      return read.failed() ? Applied::Failed : Applied::Unchanged;
    block = read.column_text(0);
  }
  bool organized = false;
  bool invited = false;
  int64_t sequence = 0;
  for (const auto &property : properties_of(unfolded(lines_of(block)))) {
    const Parts &parts = property.second;
    organized = organized || (parts.name == "ORGANIZER" &&
                              ingest::address_of(parts.value) == own);
    invited = invited || (parts.name == "ATTENDEE" &&
                          ingest::address_of(parts.value) == reply.guest);
    const std::string &n = parts.value;
    if (parts.name == "SEQUENCE" && !n.empty() && n.size() <= 9 &&
        std::all_of(n.begin(), n.end(),
                    [](char c) { return c >= '0' && c <= '9'; }))
      sequence = std::stoll(n);
  }
  if (!organized || !invited) return Applied::Unchanged;
  return Answered{std::move(block), sequence};
}

std::optional<bool> signed_before(sqlite3 *file,
                                  const ingest::Invitation &invitation) {
  if (ingest::delivered_by_own(invitation.sender, invitation.domain))
    return false;
  ingest::Invitation vouched = invitation;
  ingest::vouched_by(vouched, ingest::domain_of(invitation.sender));
  std::optional<Known> whole;
  std::optional<Known> date;
  if (!known_invitation(file, invitation_uid(vouched, ""), whole) ||
      !known_invitation(file, invitation_uid(vouched, vouched.date), date))
    return std::nullopt;
  return whole.has_value() || date.has_value();
}

bool stored_as(const ingest::Invitation &invitation, const std::string &uid) {
  return uid == invitation_uid(invitation, "") ||
         uid == invitation_uid(invitation, invitation.date);
}

bool may_apply_reply(sqlite3 *file, const ingest::Reply &reply,
                     const std::string &organizer) {
  const std::variant<Applied, Answered> event =
      answered_event(file, reply, organizer);
  return !std::holds_alternative<Applied>(event) ||
         std::get<Applied>(event) == Applied::Failed;
}

Applied apply_reply(sqlite3 *file, const ingest::Reply &reply,
                    const std::string &organizer, int64_t now_ns) {
  const std::variant<Applied, Answered> event =
      answered_event(file, reply, organizer);
  if (const Applied *refused = std::get_if<Applied>(&event)) return *refused;
  const std::string &block = std::get<Answered>(event).block;
  const int64_t sequence = std::get<Answered>(event).sequence;
  // An answer to a version the event never had counts as one to the event as
  // it is, so that it holds back no answer to a later one
  const auto version =
      std::make_pair(std::min(reply.sequence, sequence), reply.stamp);
  {
    db::Stmt last(file, "SELECT sequence, stamp FROM guest_answers "
                        "WHERE uid = ? AND guest = ?");
    if (!last) return Applied::Failed;
    if (last.text(1, reply.uid).text(2, reply.guest).row()) {
      if (std::make_pair(last.column_integer(0), last.column_integer(1)) >=
          version)
        return Applied::Unchanged;
    } else if (last.failed()) {
      return Applied::Failed;
    }
  }
  db::Stmt record(file, "INSERT INTO guest_answers(uid, guest, stamp, answer, "
                        "sequence) VALUES(?1, ?2, ?3, ?4, ?5) "
                        "ON CONFLICT(uid, guest) DO UPDATE SET stamp = ?3, "
                        "answer = ?4, sequence = ?5");
  if (!record || !record.text(1, reply.uid)
                      .text(2, reply.guest)
                      .integer(3, reply.stamp)
                      .text(4, reply.answer)
                      .integer(5, version.first)
                      .done())
    return Applied::Failed;
  const std::optional<std::string> written =
      with_answers(file, reply.uid, block);
  if (!written) return Applied::Failed;
  if (written->size() > k_max_event_bytes) return Applied::Refused;
  db::Stmt update(
      file, "UPDATE events SET vevent = ?, modified_ns = ? WHERE uid = ?");
  if (!update ||
      !update.text(1, *written).integer(2, now_ns).text(3, reply.uid).done())
    return Applied::Failed;
  return Applied::Changed;
}

// The row of an invitation. One deleted or called off before gets `state`.
static bool put_row(sqlite3 *file, const std::string &uid,
                    const std::string &series,
                    const ingest::Invitation &invitation, int64_t state);

// A CANCEL (RFC 5546 3.2.5) takes a cancelled event out of the calendar, with
// the dates of a repeat. Its row stays, called off, with the cancellation's
// version: an older copy of the event brings it back no more, and a later one
// does. A repeat that is not here gets such a row while dates of it are.
static bool call_off(sqlite3 *file, const std::string &uid,
                     const ingest::Invitation &invitation) {
  db::Stmt dates(file, "SELECT count(*) FROM invitations WHERE series = ?1 "
                       "AND series != ''");
  db::Stmt off(file,
               "UPDATE invitations SET state = 3 WHERE uid = ? AND state < 2");
  db::Stmt record(file, "UPDATE invitations SET sequence = ?2, stamp = ?3 "
                        "WHERE uid = ?1 AND (sequence, stamp) < (?2, ?3)");
  std::optional<Known> own;
  if (!dates || !off || !record || !known_invitation(file, uid, own) ||
      !dates.text(1, uid).row())
    return false;
  const bool has_dates = dates.column_integer(0) > 0;
  dates.reset();
  if (!own && has_dates && !put_row(file, uid, "", invitation, CalledOff))
    return false;
  return remove_dates(file, uid, "1", true) && off.text(1, uid).done() &&
         remove_event(file, uid) &&
         record.text(1, uid)
             .integer(2, invitation.sequence)
             .integer(3, invitation.stamp)
             .done();
}

// The row of an invitation. One deleted or called off before gets `state`.
static bool put_row(sqlite3 *file, const std::string &uid,
                    const std::string &series,
                    const ingest::Invitation &invitation, int64_t state) {
  db::Stmt row(file,
               "INSERT INTO invitations(uid, sender, series, date, sequence, "
               "stamp, state, organizer, source) "
               "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9) "
               // A row from before version 8 gets its organizer and source:
               // they are in its uid, so no other ones come
               "ON CONFLICT(uid) DO UPDATE SET sequence = ?5, stamp = ?6, "
               "state = iif(state >= 2, ?7, state), organizer = ?8, "
               "source = ?9");
  return row && row.text(1, uid)
                    .text(2, invitation.sender)
                    .text(3, series)
                    .text(4, invitation.date)
                    .integer(5, invitation.sequence)
                    .integer(6, invitation.stamp)
                    .integer(7, state)
                    .text(8, answerable(invitation.organizer, invitation.uid)
                                 ? invitation.organizer
                                 : "")
                    .text(9, invitation.uid)
                    .done();
}

// Whether the repeat may have one more date of its own
static std::optional<bool> date_fits(sqlite3 *file, const std::string &series) {
  db::Stmt count(file, "SELECT count(*) FROM invitations WHERE series = ?1 "
                       "AND series != ''");
  if (!count || !count.text(1, series).row()) return std::nullopt;
  return count.column_integer(0) < k_max_dates_of_repeat;
}

// apply_invitation for the event, or for one date of it (RECURRENCE-ID, RFC
// 5545 3.8.4.4), which came with the event (`alone` false) or without. A
// version older than the one stored changes nothing (RFC 5546 2.1.5).
static Applied apply_one(sqlite3 *file, int64_t message_uid,
                         const ingest::Invitation &invitation, int64_t now_ns,
                         bool by_member, bool alone) {
  const std::string whole_uid = invitation_uid(invitation, "");
  const std::string uid = invitation_uid(invitation, invitation.date);
  const bool is_date = !invitation.date.empty();
  const auto version = std::make_pair(invitation.sequence, invitation.stamp);
  std::optional<Known> own;
  std::optional<Known> whole; // the repeat a date is one of
  if (!known_invitation(file, uid, own) ||
      (is_date && !known_invitation(file, whole_uid, whole)))
    return Applied::Failed;
  const bool live = own && own->state < Deleted;
  const bool whole_live = whole && whole->state < Deleted;
  const auto remember = [&] {
    // Moved to Spam, a message takes along all it brought
    db::Stmt brought(file, "UPDATE messages SET invite = ? WHERE uid = ?");
    return brought && brought.text(1, alone ? uid : whole_uid)
                          .integer(2, message_uid)
                          .done();
  };

  // Sent before the event was last changed
  if (alone && whole && !own && version < whole->version)
    return by_member ? Applied::Outdated : Applied::Unchanged;
  if (own && !live) {
    // A deleted one stays deleted, and the version counts: a member adds no
    // older one. One called off comes back with a later version.
    const bool later = version > own->version;
    if (own->state == Deleted && !by_member) {
      const bool ok =
          (!later ||
           put_row(file, uid, is_date ? whole_uid : "", invitation, Deleted)) &&
          // The dates a member added of a deleted repeat, by a later CANCEL
          // only: an older one is not about them (RFC 5546 2.1.5)
          (!invitation.cancel || is_date || !later ||
           call_off(file, uid, invitation));
      return ok ? Applied::Unchanged : Applied::Failed;
    }
    const bool outdated = version < own->version ||
                          (own->state == CalledOff && !later) ||
                          (whole && !whole_live && version < whole->version);
    if (outdated) return by_member ? Applied::Outdated : Applied::Unchanged;
  }
  // A date of a deleted repeat
  if (whole && !whole_live && !live && !by_member) return Applied::Unchanged;

  if (invitation.cancel) {
    if (live) {
      // The organizer raises the SEQUENCE of a cancellation (RFC 5546 3.2.5):
      // the version the calendar has is not called off
      if (version <= own->version) return Applied::Unchanged;
      return call_off(file, uid, invitation) && remember() ? Applied::Changed
                                                           : Applied::Failed;
    }
    // Of an event that is not here, the dates that are
    if (!is_date)
      return call_off(file, uid, invitation) ? Applied::Changed
                                             : Applied::Failed;
    if (!whole) return Applied::Refused;
    const std::optional<bool> fits = own ? true : date_fits(file, whole_uid);
    if (!fits) return Applied::Failed;
    if (!*fits) return Applied::Refused;
    return put_row(file, uid, whole_uid, invitation, CalledOff) && remember()
               ? Applied::Changed
               : Applied::Failed;
  }

  if (live && version <= own->version)
    return remember() ? Applied::Unchanged : Applied::Failed;

  Event event;
  event.uid = uid;
  event.starts = invitation.starts;
  event.ends = invitation.ends;
  event.modified_ns = now_ns;
  std::vector<std::string> lines = {"BEGIN:VEVENT", "UID:" + uid};
  lines.insert(lines.end(), invitation.lines.begin(), invitation.lines.end());
  lines.emplace_back("STATUS:CONFIRMED");
  lines.emplace_back("END:VEVENT");
  event.vevent = block_of(lines);
  std::vector<TimeZone> zones;
  for (const ingest::InvitationZone &z : invitation.zones)
    zones.push_back({z.tzid, block_of(z.lines)});
  if (!invalid_event(event).empty() || !invalid_zones(zones).empty())
    return Applied::Refused;
  // A date of an accepted repeat is accepted with it. An event that does not
  // repeat has no dates to accept.
  int64_t state = Unanswered;
  if (whole_live && whole->state == Accepted) {
    const std::optional<bool> repeat = is_repeat(file, whole_uid);
    if (!repeat) return Applied::Failed;
    if (*repeat) state = Accepted;
  }
  if (!live) {
    std::optional<bool> fits = true;
    if (is_date && !own) fits = date_fits(file, whole_uid);
    if (fits && *fits)
      fits = invitation_fits(file, state, now_ns / 1'000'000'000);
    if (!fits) return Applied::Failed;
    if (!*fits) return Applied::Refused;
  }
  if (live && !is_date) {
    // Moved to other times, a repeat has no more dates that differ; one that
    // ends earlier has none after its end, whose day may be a later one in the
    // date's own zone
    const std::optional<std::vector<std::string>> before =
        stored_lines(file, uid);
    if (!before) return Applied::Failed;
    const std::string last = last_day_in(invitation.lines);
    const bool moved = times_in(*before) != times_in(invitation.lines);
    if ((moved || !last.empty()) &&
        !remove_dates(file, uid,
                      moved ? "1"
                            : "substr(date, instr(date, ':') + 1, 8) > "
                              "strftime('%Y%m%d', '" +
                                  last + "', '+1 day')",
                      true))
      return Applied::Failed;
  }

  db::Stmt forget(file, "DELETE FROM invitation_zones WHERE uid = ?");
  db::Stmt zone(file, "INSERT INTO invitation_zones(uid, tzid, block) "
                      "VALUES(?, ?, ?)");
  if (!forget || !zone || !upsert_event(file, event) ||
      !put_row(file, uid, is_date ? whole_uid : "", invitation, state) ||
      !forget.text(1, uid).done())
    return Applied::Failed;
  for (const TimeZone &z : zones) {
    zone.reset();
    if (!zone.text(1, uid).text(2, z.tzid).text(3, z.block).done())
      return Applied::Failed;
  }
  return remember() ? Applied::Changed : Applied::Failed;
}

// A REQUEST or a CANCEL received (RFC 5546 3.2.2, 3.2.5)
Applied apply_invitation(sqlite3 *file, int64_t message_uid,
                         const ingest::Invitation &invitation, int64_t now_ns,
                         bool by_member) {
  std::optional<Known> before;
  if (!known_invitation(file, invitation_uid(invitation, ""), before))
    return Applied::Failed;
  Applied out = apply_one(file, message_uid, invitation, now_ns, by_member,
                          !invitation.date.empty());
  // The dates of an event that is refused, or has changed since, do not
  // count; nor do those of a cancellation of the version the calendar has,
  // which calls nothing off (RFC 5546 3.2.5)
  const auto version = std::make_pair(invitation.sequence, invitation.stamp);
  if (out == Applied::Failed || out == Applied::Outdated ||
      out == Applied::Refused ||
      (before && (version < before->version ||
                  (invitation.cancel && version == before->version))))
    return out;
  for (const ingest::Invitation &date : invitation.dates) {
    const Applied one =
        apply_one(file, message_uid, date, now_ns, by_member, false);
    if (one == Applied::Failed) return one;
    if (one == Applied::Changed) out = one;
  }
  return out;
}

bool drop_unanswered(sqlite3 *file, const std::string &uid) {
  std::optional<Known> known;
  if (!known_invitation(file, uid, known)) return false;
  if (!known || known->state != Unanswered) return true;
  // A date that was called off stays out of its repeat, by its row; one that
  // had moved is one of its repeat's again
  return remove_dates(file, uid, "state = 0", true) &&
         remove_invitation(file, uid);
}

std::optional<std::string> feed_token(int64_t mailbox) {
  db::Stmt select(db::control(),
                  "SELECT token FROM feeds WHERE mailbox_id = ?");
  if (!select) return std::nullopt;
  if (select.integer(1, mailbox).row()) return select.column_text(0);
  if (select.failed()) return std::nullopt;
  return "";
}

bool set_feed_token(int64_t mailbox, const std::string &token) {
  db::Transaction write(db::control());
  db::Stmt add(db::control(),
               "INSERT INTO feeds(mailbox_id, token) VALUES(?, ?)");
  return write && add && stop_feed(mailbox) &&
         (token.empty() || add.integer(1, mailbox).text(2, token).done()) &&
         write.commit();
}

Lookup feed_mailbox(const std::string &token, int64_t &id, std::string &local) {
  db::Stmt select(db::control(),
                  "SELECT m.id, m.local FROM feeds f JOIN mailboxes m "
                  "ON m.id = f.mailbox_id WHERE f.token = ? AND "
                  "m.vacant = 0 AND m.disabled = 0 AND m.purging = 0");
  if (!select) return Lookup::Failed;
  if (!select.text(1, token).row())
    return select.failed() ? Lookup::Failed : Lookup::Missing;
  id = select.column_integer(0);
  local = select.column_text(1);
  return Lookup::Found;
}

// An accepted invitation's text with the mailbox's own guest line, which it
// keeps as the organizer sent it, as accepted (RFC 5545 3.2.12)
static std::string accepted_by(const std::string &text,
                               const std::string &address) {
  const std::string own = ":mailto:" + ingest::lower_ascii(address);
  std::string out;
  size_t at = 0;
  while (at < text.size()) {
    const size_t found = text.find("\r\n", at);
    const size_t end = found == std::string::npos ? text.size() : found;
    const std::string_view line(text.data() + at, end - at);
    const bool guest = line.rfind("ATTENDEE", 0) == 0 && line.size() > 8 &&
                       (line[8] == ':' || line[8] == ';') &&
                       line.size() >= own.size() &&
                       line.substr(line.size() - own.size()) == own;
    if (guest) out += "ATTENDEE;PARTSTAT=ACCEPTED" + own;
    else out.append(line);
    if (found != std::string::npos) out += "\r\n";
    at = found == std::string::npos ? text.size() : found + 2;
  }
  return out;
}

// One VCALENDAR without METHOD (RFC 5545 3.4, 3.7), named and refreshed as
// RFC 7986 5.1 and 5.7 say, with the VTIMEZONEs stored for its events
// (3.2.19), each block folded anew (3.1). An event stored before
// docs/protocols.md, D26 and D27, were fixed may lack a zone, a DTSTAMP or a
// DTSTART.
std::optional<std::string> feed(sqlite3 *file, const std::string &name,
                                int64_t now_seconds) {
  std::string out;
  append_line(out, "BEGIN:VCALENDAR");
  append_line(out, "VERSION:2.0");
  append_line(out, "PRODID:-//email-canister//calendar//EN");
  append_line(out, "CALSCALE:GREGORIAN");
  append_line(out, "X-WR-CALNAME:" + text_value(name));
  append_line(out, "NAME:" + text_value(name));
  // Asks the apps that honour it to look again every hour
  append_line(out, "REFRESH-INTERVAL;VALUE=DURATION:PT1H");
  append_line(out, "X-PUBLISHED-TTL:PT1H");
  std::map<std::string, std::string> served; // the zones' blocks, by name
  {
    db::Stmt zones(file, "SELECT tzid, block FROM zones ORDER BY tzid");
    if (!zones) return std::nullopt;
    while (zones.row()) {
      out.append(refolded(zones.column_text(1)));
      out.append("\r\n");
      served[zones.column_text(0)] = zones.column_text(1);
    }
    if (zones.failed()) return std::nullopt;
  }
  const std::string_view end = "END:VCALENDAR\r\n";
  // Only the ids are sorted; each block is read once, until the file is full
  db::Stmt events(file, "SELECT e.id, i.uid FROM events e LEFT JOIN "
                        "invitations i ON i.uid = e.uid WHERE e.ends >= ? "
                        "AND (i.uid IS NULL OR i.state = 1) "
                        "ORDER BY e.starts DESC, e.id DESC");
  db::Stmt block(file, "SELECT vevent FROM events WHERE id = ?");
  db::Stmt select_zones(file, k_select_invitation_zones);
  db::Stmt select_dates(file, k_select_dates);
  if (!events || !block || !select_zones || !select_dates) return std::nullopt;
  events.integer(1, now_seconds - k_feed_past_seconds);
  while (events.row()) {
    block.reset();
    if (!block.integer(1, events.column_integer(0)).row()) return std::nullopt;
    std::string text = unfolded_block(block.column_text(0));
    std::string before;
    std::vector<TimeZone> added;
    if (!events.column_is_null(1)) {
      std::optional<std::vector<TimeZone>> zones =
          invitation_zones(select_zones, events.column_text(1));
      if (!zones ||
          !add_exceptions(select_dates, events.column_text(1), *zones, text))
        return std::nullopt;
      text = accepted_by(text, name);
      if (!zones_to_serve(served, *zones, text)) continue;
      for (const TimeZone &zone : *zones)
        before += refolded(zone.block) + "\r\n";
      added = std::move(*zones);
    }
    text = refolded(text);
    if (out.size() + before.size() + text.size() + 2 + end.size() >
        k_max_feed_bytes)
      break;
    for (TimeZone &zone : added)
      served[zone.tzid] = std::move(zone.block);
    out.append(before);
    out.append(text);
    out.append("\r\n");
  }
  if (events.failed()) return std::nullopt;
  out.append(end);
  return out;
}

} // namespace store
