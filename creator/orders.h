// Who may order a deployment, and the orders.
//
// An order is known by a key that whoever orders chose, so the same order twice
// is one, and no deployment is made twice. Every step is written down before it
// is done (work.cpp).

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
// How many it ordered so far
int64_t ordered(const std::string &person);

// The steps: backend, webmail and domain make that canister, and installing
// waits for the manager. It ends as done or failed. People can try a failed one
// again, or end it for good: given_up.
struct Order {
  int64_t id{0};
  std::string person;
  std::string key;
  std::string mail_domain;
  std::string backend;
  std::string webmail;
  std::string domain;
  std::string step;
  int64_t attempt{1};
  int64_t taken{0}; // 1 when the manager may have taken this attempt in
  std::string note; // what went wrong last
  int64_t asked_ns{0};
  int64_t next_ns{0};
  int64_t tries{0};
  int64_t created_ns{0};
  int64_t ended_ns{0};
};

// Takes the order in, or finds it when it was there already. Traps when it is
// refused.
Order place(const std::string &person, const std::string &key,
            const std::string &mail_domain);
// The person's own order of this key
std::optional<Order> find(const std::string &person, const std::string &key);
// Counts another first link for the order, or traps when it had too many today:
// each costs three canisters cycles, and stays in the manager's log
void count_link(int64_t id);
// The first step that is left to do
std::string next_step(const Order &order);
// A failed order goes on where it stopped
void try_again(const std::string &who, int64_t id);
// Ends an order for good that failed, or that nothing can come of any more
// unless it is asked for again
void give_up(const std::string &who, int64_t id);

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
