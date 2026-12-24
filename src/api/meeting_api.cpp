// Video meeting rooms for calendar events (see meeting_store.h). A member of a
// mailbox reads its rooms and the deployment's, and sets up the mailbox's own;
// only an admin sets up the deployment's. Each principal sets only their own
// OpenChat user id.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "allowlist.h"
#include "api.h"
#include "ic_api.h"
#include "meeting_store.h"
#include "owner.h"

namespace {

// A room's id as stored: an id past INT64_MAX names no room
int64_t room_id(uint64_t id) {
  if (id > static_cast<uint64_t>(INT64_MAX)) IC_API::trap("no such room");
  return static_cast<int64_t>(id);
}

CandidTypeRecord room_value(const store::MeetingRoom &room) {
  CandidTypeRecord r;
  r.append("id", nat64(room.id));
  r.append("name", CandidTypeText{room.name});
  r.append("link", CandidTypeText{room.link});
  return r;
}

// A failed read traps rather than answer no rooms: the webmail would then
// show a list as empty that is not
auto rooms_value(int64_t scope) {
  const std::optional<std::vector<store::MeetingRoom>> rooms =
      store::meeting_rooms(scope);
  if (!rooms) IC_API::trap("the meeting rooms could not be read");
  std::vector<CandidType> items;
  for (const store::MeetingRoom &room : *rooms)
    items.push_back(room_value(room));
  return CandidTypeVecOf(room_value(store::MeetingRoom{}), items);
}

// The record to read a room into
struct RoomIn {
  uint64_t id = 0;
  std::string name;
  std::string link;

  CandidTypeRecord record() {
    CandidTypeRecord r;
    r.append("id", CandidTypeNat64{&id});
    r.append("name", CandidTypeText{&name});
    r.append("link", CandidTypeText{&link});
    return r;
  }

  store::MeetingRoom room() const {
    return store::MeetingRoom{room_id(id), name, link};
  }
};

uint64_t put_room(int64_t scope, const RoomIn &in) {
  std::string refused;
  const int64_t id = store::put_meeting_room(scope, in.room(), refused);
  if (!refused.empty()) IC_API::trap(refused);
  return static_cast<uint64_t>(id);
}

void delete_room(int64_t scope, uint64_t id) {
  const std::string refused = store::delete_meeting_room(scope, room_id(id));
  if (!refused.empty()) IC_API::trap(refused);
}

} // namespace

void mail_meeting_rooms() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const store::Entry entry = read_mailbox(ic_api, {});
  const std::optional<std::string> openchat =
      store::openchat_id(ic_api.get_caller().get_text());
  const std::optional<store::MeetingPreset> preset =
      store::meeting_preset(entry.id);
  if (!openchat || !preset) IC_API::trap("the meeting rooms could not be read");
  CandidTypeRecord chosen;
  chosen.append("kind", nat64(static_cast<int64_t>(preset->kind)));
  chosen.append("room", nat64(preset->room));
  CandidTypeRecord r;
  r.append("openchat", CandidTypeText{*openchat});
  r.append("deployment", rooms_value(store::k_deployment_rooms));
  r.append("mailbox", rooms_value(entry.id));
  r.append("preset", chosen);
  ic_api.to_wire(r);
}

void mail_meeting_room_put() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  RoomIn in;
  const store::Entry entry = read_mailbox(ic_api, {in.record()});
  require_writable_file(entry); // as every member's change is
  ic_api.to_wire(CandidTypeNat64{put_room(entry.id, in)});
}

void mail_meeting_room_delete() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  uint64_t id = 0;
  const store::Entry entry = read_mailbox(ic_api, {CandidTypeNat64{&id}});
  require_writable_file(entry); // as every member's change is
  delete_room(entry.id, id);
  ic_api.to_wire();
}

void mail_meeting_preset_set() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  uint64_t kind = 0;
  uint64_t room = 0;
  CandidTypeRecord in;
  in.append("kind", CandidTypeNat64{&kind});
  in.append("room", CandidTypeNat64{&room});
  const store::Entry entry = read_mailbox(ic_api, {in});
  require_writable_file(entry); // as every member's change is
  if (kind > static_cast<uint64_t>(store::k_last_preset_kind))
    IC_API::trap("no such kind of preset");
  const auto chosen = static_cast<store::PresetKind>(kind);
  // Only a room's preset names one: the others' room is not read
  const int64_t named = chosen == store::PresetKind::k_room ? room_id(room) : 0;
  const std::string refused =
      store::set_meeting_preset(entry.id, store::MeetingPreset{chosen, named});
  if (!refused.empty()) IC_API::trap(refused);
  ic_api.to_wire();
}

// Only a member keeps one, so that it goes with their last mailbox, and
// nobody else can fill the canister with rows
void mail_openchat_set() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string id;
  ic_api.from_wire(CandidTypeText{&id});
  const std::string caller = ic_api.get_caller().get_text();
  if (store::member_mailboxes(caller).empty())
    IC_API::trap("only a member of a mailbox has an OpenChat user id");
  hold::refuse();
  if (!id.empty() && !store::valid_openchat_id(id))
    IC_API::trap("an OpenChat user id looks like abcde-fghij-...-cai");
  if (!store::set_openchat_id(caller, id))
    IC_API::trap("the OpenChat user id could not be stored");
  ic_api.to_wire();
}

void admin_meeting_rooms() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  require_admin(ic_api);
  ic_api.to_wire(rooms_value(store::k_deployment_rooms));
}

void admin_meeting_room_put() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_admin(ic_api);
  RoomIn in;
  ic_api.from_wire(in.record());
  ic_api.to_wire(CandidTypeNat64{put_room(store::k_deployment_rooms, in)});
}

void admin_meeting_room_delete() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_admin(ic_api);
  uint64_t id = 0;
  ic_api.from_wire(CandidTypeNat64{&id});
  delete_room(store::k_deployment_rooms, id);
  ic_api.to_wire();
}
