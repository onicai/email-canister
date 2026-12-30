#include "orders.h"

#include <algorithm>
#include <set>

#include "database.h"
#include "ic_api.h"
#include "texts.h"

using database::k_second_ns;
using database::log;
using database::now;
using database::number;
using database::Query;
using database::require;
using database::run;

namespace {

const size_t k_max_operators = 20;
const uint64_t k_max_per_day = 100;
const uint64_t k_max_deployments = 100'000; // of one person
const size_t k_max_key = 100;
const int64_t k_max_links = 50; // calls for one order a day

const char *const k_columns =
    "id, person, key, mail_domain, attempt, taken, backend, webmail, domain, "
    "step, note, asked_ns, next_ns, tries, created_ns, ended_ns FROM orders ";

void store(const std::string &self, const orders::Settings &settings) {
  require(settings.per_day <= k_max_per_day, "per_day is at most 100");
  require(settings.operators.size() <= k_max_operators, "at most 20 operators");
  run("DELETE FROM operators");
  std::set<std::string> known;
  for (const std::string &one : settings.operators) {
    require(!texts::nobody(one) && one != self, one + " cannot be an operator");
    require(known.insert(one).second, one + " is named twice");
    run("INSERT INTO operators VALUES(?)", one);
  }
  run("UPDATE settings SET per_day = ?", settings.per_day);
}

std::vector<orders::Order> rows(Query &row) {
  std::vector<orders::Order> found;
  while (row.next()) {
    orders::Order o;
    o.id = row.integer(0);
    o.person = row.text(1);
    o.key = row.text(2);
    o.mail_domain = row.text(3);
    o.attempt = row.integer(4);
    o.taken = row.integer(5);
    o.backend = row.text(6);
    o.webmail = row.text(7);
    o.domain = row.text(8);
    o.step = row.text(9);
    o.note = row.text(10);
    o.asked_ns = row.integer(11);
    o.next_ns = row.integer(12);
    o.tries = row.integer(13);
    o.created_ns = row.integer(14);
    o.ended_ns = row.integer(15);
    found.push_back(o);
  }
  return found;
}

// The orders that this end of a query names
template <class... Args>
std::vector<orders::Order> where(const std::string &end, const Args &...args) {
  const std::string sql = std::string("SELECT ") + k_columns + end;
  Query row(sql.c_str(), args...);
  return rows(row);
}

template <class... Args>
std::optional<orders::Order> one(const std::string &end, const Args &...args) {
  const std::vector<orders::Order> found = where(end, args...);
  if (found.empty()) return std::nullopt;
  return found[0];
}

orders::Order known(int64_t id) {
  const std::optional<orders::Order> found = one("WHERE id = ?", id);
  require(found.has_value(), "no such order");
  return *found;
}

} // namespace

namespace orders {

void begin(const std::string &self, const std::string &manager,
           const Settings &settings) {
  require(manager.ends_with("-cai") && manager != self,
          "name the manager's canister");
  run("INSERT INTO settings VALUES(1, ?, 0)", manager);
  store(self, settings);
  // The manager keeps the numbers of this canister's orders: after a reinstall
  // none may come again. The milliseconds since 1970 are ahead of an order each millisecond.
  run("INSERT INTO sqlite_sequence(name, seq) VALUES('orders', ?)",
      now() / (k_second_ns / 1000));
  log("", "installed, for the manager " + manager);
}

void change(const std::string &who, const std::string &self,
            const Settings &settings) {
  store(self, settings);
  log(who, "changed the settings: " + std::to_string(settings.per_day) +
               " new orders a day, " +
               std::to_string(settings.operators.size()) + " operators");
}

Settings settings() {
  Settings present;
  present.per_day =
      static_cast<uint64_t>(number("SELECT per_day FROM settings"));
  Query row("SELECT principal FROM operators ORDER BY principal");
  while (row.next())
    present.operators.push_back(row.text(0));
  return present;
}

std::string manager() {
  Query row("SELECT manager FROM settings");
  require(row.next(), "the creator has no settings");
  return row.text(0);
}

bool is_operator(const std::string &principal) {
  return number("SELECT count(*) FROM operators WHERE principal = ?",
                principal) != 0;
}

void allow(const std::string &who, const std::string &person,
           uint64_t deployments) {
  require(!texts::nobody(person), "name a person");
  require(deployments <= k_max_deployments, "at most 100000 deployments");
  run("INSERT INTO people VALUES(?1, ?2, ?3) ON CONFLICT(principal) DO "
      "UPDATE SET deployments = ?2, allowed_ns = ?3",
      person, deployments, now());
  log(who, "allows " + person + " " + std::to_string(deployments) +
               " deployments in all");
}

int64_t ordered(const std::string &person) {
  return number("SELECT count(*) FROM orders WHERE person = ?", person);
}

int64_t allowed(const std::string &person) {
  return number("SELECT deployments FROM people WHERE principal = ?", person);
}

int64_t left_today() {
  const int64_t made =
      number("SELECT count(*) FROM orders WHERE created_ns > ?",
             now() - 86'400 * k_second_ns);
  return std::max<int64_t>(number("SELECT per_day FROM settings") - made, 0);
}

Order place(const std::string &person, const std::string &key,
            const std::string &mail_domain) {
  // First: who ordered all that they may can still ask for one again
  if (const std::optional<Order> before = find(person, key)) {
    require(before->mail_domain == mail_domain,
            "this key was for another order: choose a new one");
    return *before;
  }
  require(!key.empty() && key.size() <= k_max_key,
          "give the order a key of 1 to 100 characters");
  const std::string wrong = texts::wrong_with(mail_domain);
  require(wrong.empty(), wrong);
  require(ordered(person) < allowed(person),
          "you have ordered all the deployments that you may");
  require(left_today() > 0, "no more new deployments today: try tomorrow");
  run("INSERT INTO orders(person, key, mail_domain, step, created_ns) "
      "VALUES(?, ?, ?, 'backend', ?)",
      person, key, mail_domain, now());
  const int64_t id = db::last_insert_id(database::connection());
  log(person, "ordered number " + std::to_string(id) + " for " + mail_domain);
  return known(id);
}

std::optional<Order> find(const std::string &person, const std::string &key) {
  return one("WHERE person = ? AND key = ?", person, key);
}

void count_link(int64_t id) {
  const int64_t day_ago = now() - 86'400 * k_second_ns;
  run("UPDATE orders SET links = iif(links_ns > ?1, links + 1, 1), "
      "links_ns = iif(links_ns > ?1, links_ns, ?2) WHERE id = ?3",
      day_ago, now(), id);
  require(number("SELECT links FROM orders WHERE id = ?", id) <= k_max_links,
          "too many links for this order today: try tomorrow");
}

std::string next_step(const Order &order) {
  return order.backend.empty()   ? "backend"
         : order.webmail.empty() ? "webmail"
         : order.domain.empty()  ? "domain"
                                 : "installing";
}

void try_again(const std::string &who, int64_t id) {
  Order order = known(id);
  require(order.step == "failed", "the order has not failed: " + order.step);
  order.step = next_step(order);
  ++order.attempt; // the manager takes any higher one
  order.taken = 0;
  order.note = "";
  order.next_ns = order.tries = order.ended_ns = 0;
  save(order);
  log(who, "tries order " + std::to_string(id) + " again");
}

void give_up(const std::string &who, int64_t id) {
  Order order = known(id);
  // Not while the manager may go on with it, nor while a call is out: a mail
  // server could come of that after all
  require(order.step == "failed" ||
              (order.ended_ns == 0 && order.asked_ns == 0 && order.taken == 0),
          "the order cannot be given up now: " + order.step);
  log(who, "gives order " + std::to_string(id) + " up");
  end(order, "given_up");
}

std::vector<Order> list(int64_t before, int64_t limit) {
  return where("WHERE id < ? ORDER BY id DESC LIMIT ?", before, limit);
}

std::vector<Order> of(const std::string &person) {
  return where("WHERE person = ? ORDER BY id DESC LIMIT 100", person);
}

std::optional<Order> due() {
  return one("WHERE ended_ns = 0 AND asked_ns = 0 AND next_ns <= ? "
             "ORDER BY next_ns, id LIMIT 1",
             now());
}

bool waits(const Order &order) {
  return number("SELECT count(*) FROM orders WHERE id = ? AND asked_ns = ? "
                "AND ended_ns = 0",
                order.id, order.asked_ns) != 0;
}

void save(const Order &o) {
  run("UPDATE orders SET backend = ?, webmail = ?, domain = ?, step = ?, "
      "note = ?, asked_ns = ?, next_ns = ?, tries = ?, ended_ns = ?, "
      "attempt = ?, taken = ? WHERE id = ?",
      o.backend, o.webmail, o.domain, o.step, o.note, o.asked_ns, o.next_ns,
      o.tries, o.ended_ns, o.attempt, o.taken, o.id);
}

void end(Order &order, const std::string &how) {
  order.step = how;
  order.asked_ns = 0;
  order.ended_ns = now();
  save(order);
  log("", "order " + std::to_string(order.id) + ": " + how +
              (order.note.empty() ? "" : ", " + order.note));
}

std::vector<Order> silent_since(int64_t ns) {
  return where("WHERE ended_ns = 0 AND asked_ns != 0 AND asked_ns < ?", ns);
}

} // namespace orders
