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
const uint64_t k_max_deployments = 1000; // of one person

const char *const k_columns =
    "id, person, mail_domain, website, addresses, claim_hash, backend, "
    "webmail, domain, step, note, asked_ns, next_ns, tries, created_ns, "
    "ended_ns FROM orders ";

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
    o.mail_domain = row.text(2);
    o.website = row.text(3);
    o.addresses = texts::parts(row.text(4));
    o.claim_hash = row.blob(5);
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
  require(deployments <= k_max_deployments, "at most 1000 deployments");
  run("INSERT INTO people VALUES(?1, ?2, ?3) ON CONFLICT(principal) DO "
      "UPDATE SET deployments = ?2, allowed_ns = ?3",
      person, deployments, now());
  log(who, "allows " + person + " " + std::to_string(deployments) +
               " deployments in all");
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

Order place(const Order &wanted) {
  // First: who ordered all that they may can still ask for one again
  for (const Order &known : where("WHERE claim_hash = ?", wanted.claim_hash)) {
    require(known.person == wanted.person &&
                known.mail_domain == wanted.mail_domain &&
                known.website == wanted.website &&
                known.addresses == wanted.addresses,
            "this code was for another order: make a new one");
    return known;
  }
  const std::string wrong = texts::wrong_with(
      wanted.mail_domain, wanted.addresses, wanted.website, wanted.claim_hash);
  require(wrong.empty(), wrong);
  require(number("SELECT count(*) FROM orders WHERE person = ?",
                 wanted.person) < allowed(wanted.person),
          "you have ordered all the deployments that you may");
  require(left_today() > 0, "no more new deployments today: try tomorrow");
  run("INSERT INTO orders(person, mail_domain, website, addresses, claim_hash, "
      "step, created_ns) VALUES(?, ?, ?, ?, ?, 'backend', ?)",
      wanted.person, wanted.mail_domain, wanted.website,
      texts::joined(wanted.addresses), wanted.claim_hash, now());
  const int64_t id = db::last_insert_id(database::connection());
  log(wanted.person,
      "ordered number " + std::to_string(id) + " for " + wanted.mail_domain);
  return where("WHERE id = ?", id).at(0);
}

std::vector<Order> list(int64_t before, int64_t limit) {
  return where("WHERE id < ? ORDER BY id DESC LIMIT ?", before, limit);
}

std::vector<Order> of(const std::string &person) {
  return where("WHERE person = ? ORDER BY id DESC LIMIT 100", person);
}

std::optional<Order> due() {
  const std::vector<Order> found =
      where("WHERE ended_ns = 0 AND asked_ns = 0 AND next_ns <= ? "
            "ORDER BY next_ns, id LIMIT 1",
            now());
  if (found.empty()) return std::nullopt;
  return found[0];
}

bool waits(const Order &order) {
  return number("SELECT count(*) FROM orders WHERE id = ? AND asked_ns = ? "
                "AND ended_ns = 0",
                order.id, order.asked_ns) != 0;
}

void save(const Order &o) {
  run("UPDATE orders SET backend = ?, webmail = ?, domain = ?, step = ?, "
      "note = ?, asked_ns = ?, next_ns = ?, tries = ?, ended_ns = ? "
      "WHERE id = ?",
      o.backend, o.webmail, o.domain, o.step, o.note, o.asked_ns, o.next_ns,
      o.tries, o.ended_ns, o.id);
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
