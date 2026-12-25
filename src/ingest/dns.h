// DNS as a canister can ask it: over HTTPS (RFC 8484), as queries of the wire
// format of RFC 1035. The answers are hostile input: nothing here traps.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ic_api.h"
#include "ic_async.h"

namespace dns {

const uint16_t k_cname = 5;
const uint16_t k_mx = 15;
const uint16_t k_txt = 16;

// One label or more, each of lower-case letters, digits, - and _, 253
// characters at most
bool valid_name(const std::string &name);

// The query (RFC 1035 4.1) for the records of a valid name, in base64url
// without padding as RFC 8484 4.1 sends it
std::string query(const std::string &name, uint16_t type);

// What every node can agree on: 200 with the text of the records, 404 when
// there are none, 502 when the response is no answer
struct Answer {
  uint16_t status{502};
  std::string text;
};

// Gives `take` each record of the type in a response, by where its data is in
// the message, until it returns false. Returns 200, 404 when the name does not
// exist, or 502 when the response is no answer.
uint16_t records(uint64_t http_status, const std::vector<uint8_t> &message,
                 uint16_t type,
                 const std::function<bool(size_t begin, size_t length)> &take);

// The mail hosts of a response, in lower case, each with its priority before
// it ("10 mx.example.com"), sorted and one to a line
Answer mx_answer(uint64_t http_status, const std::vector<uint8_t> &message);

// The name that a response's one CNAME record leads to, or 404 without one
Answer cname_answer(uint64_t http_status, const std::vector<uint8_t> &message);

// What every node agrees on of the response to a GET, or 502 without one.
// `transform` is the query method that reads it, and gets the context.
IC_Task<Answer> fetch(std::string url, std::vector<IC_HeaderField> headers,
                      std::string transform, std::string context);

// The answer that every resolver gives alike, or 502 when one fails or they
// differ
IC_Task<Answer> ask(std::string query, std::string transform,
                    std::string context);

// The body of such a query method: replies what `read` makes of the response
using Reader = std::function<Answer(const std::string &context, uint64_t status,
                                    const std::vector<uint8_t> &body)>;
void transform(IC_API &ic_api, const Reader &read);

} // namespace dns
