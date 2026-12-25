// The canister's entry points, as webmail.did describes them

#pragma once

#include "wasm_symbol.h"

void canister_init() WASM_SYMBOL_EXPORTED("canister_init");
void canister_post_upgrade() WASM_SYMBOL_EXPORTED("canister_post_upgrade");
void canister_inspect_message()
    WASM_SYMBOL_EXPORTED("canister_inspect_message");

void set_domains() WASM_SYMBOL_EXPORTED("canister_update set_domains");
void add_domain() WASM_SYMBOL_EXPORTED("canister_update add_domain");
void remove_domain() WASM_SYMBOL_EXPORTED("canister_update remove_domain");
void set_sign_in() WASM_SYMBOL_EXPORTED("canister_update set_sign_in");
void set_look() WASM_SYMBOL_EXPORTED("canister_update set_look");

void info() WASM_SYMBOL_EXPORTED("canister_query info");
void http_request() WASM_SYMBOL_EXPORTED("canister_query http_request");
