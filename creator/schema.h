// The tables of the creator's database

#pragma once

inline const char *const k_schema = R"sql(
BEGIN;

-- The one row of what the installation and the controllers set
CREATE TABLE settings(
  id INTEGER PRIMARY KEY CHECK(id = 1),
  manager TEXT NOT NULL, -- never changes
  per_day INTEGER NOT NULL
);
CREATE TABLE operators(principal TEXT PRIMARY KEY) WITHOUT ROWID;

CREATE TABLE people( -- who may order
  principal TEXT PRIMARY KEY,
  deployments INTEGER NOT NULL, -- how many in all, 0 for none any more
  allowed_by TEXT NOT NULL,
  allowed_ns INTEGER NOT NULL
) WITHOUT ROWID;

CREATE TABLE orders( -- see orders.h
  id INTEGER PRIMARY KEY AUTOINCREMENT, -- also its number for the manager
  person TEXT NOT NULL,
  mail_domain TEXT NOT NULL,
  website TEXT NOT NULL, -- of the domain canister, or empty without one
  addresses TEXT NOT NULL, -- of the webmail, each followed by a space
  claim_hash BLOB NOT NULL UNIQUE,
  backend TEXT NOT NULL DEFAULT '', -- the canisters, once they are made
  webmail TEXT NOT NULL DEFAULT '',
  domain TEXT NOT NULL DEFAULT '',
  step TEXT NOT NULL,
  note TEXT NOT NULL DEFAULT '',
  asked_ns INTEGER NOT NULL DEFAULT 0, -- since when a call is out, or 0
  next_ns INTEGER NOT NULL DEFAULT 0, -- not before
  tries INTEGER NOT NULL DEFAULT 0,
  created_ns INTEGER NOT NULL,
  ended_ns INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX orders_open ON orders(next_ns) WHERE ended_ns = 0;
CREATE INDEX orders_person ON orders(person);
CREATE INDEX orders_created ON orders(created_ns);

CREATE TABLE events(
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  at_ns INTEGER NOT NULL,
  who TEXT NOT NULL,
  what TEXT NOT NULL
);

PRAGMA user_version = 1;
COMMIT;
)sql";
