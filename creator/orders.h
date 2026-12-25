// Who may order a deployment, and the orders.
//
// An order is known by the hash of the code in the first admin's link: whoever
// orders makes that code, so the same order twice is one, and no deployment is
// made twice. Every step is written down before it is done (work.cpp).

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace orders {

struct Settings {
  std::vector<std::string> operators;
  uint64_t per_day{0}; // how many new orders in 24 hours, 0 for none
};

// `self` is this canister, which is never one of the others
void begin(const std::string &self, const std::string &manager,
           const Settings &settings);
void change(const std::string &who, const std::string &self,
            const Settings &settings);
Settings settings();
std::string manager();
bool is_operator(const std::string &principal);

// How many deployments this person may order in all. Those that failed count.
void allow(const std::string &who, const std::string &person,
           uint64_t deployments);
int64_t allowed(const std::string &person);

// The steps: backend, webmail and domain make that canister, and asking waits
// for the manager. It ends as done, failed or cancelled, the manager's words.
struct Order {
  int64_t id{0};
  std::string person;
  std::string mail_domain;
  std::string website; // with it, a canister for the bare domain
  std::string address; // of the webmail
  std::vector<uint8_t> claim_hash;
  std::string backend;
  std::string webmail;
  std::string domain;
  std::string step;
  std::string note; // what went wrong last
  int64_t asked_ns{0};
  int64_t next_ns{0};
  int64_t tries{0};
  int64_t created_ns{0};
  int64_t ended_ns{0};
};

// Takes the order in, or finds it when it was there already. Traps when it is
// refused.
Order place(const Order &wanted);

// Newest first
std::vector<Order> list(int64_t before, int64_t limit);
std::vector<Order> of(const std::string &person);
int64_t left_today();

// The next one to work on: no call of it is out, and its time has come
std::optional<Order> due();
// Whether the call that this order made is still waited for
bool waits(const Order &order);
void save(const Order &order);
void end(Order &order, const std::string &how);
// Orders whose call has no answer since then: the creator trapped on it
std::vector<Order> silent_since(int64_t ns);

} // namespace orders
