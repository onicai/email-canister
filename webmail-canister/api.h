// The canister's entry points, as webmail.did describes them

#pragma once

#include "wasm_symbol.h"

void canister_init() WASM_SYMBOL_EXPORTED("canister_init");
void canister_post_upgrade() WASM_SYMBOL_EXPORTED("canister_post_upgrade");
void canister_inspect_message()
    WASM_SYMBOL_EXPORTED("canister_inspect_message");

void set_domains() WASM_SYMBOL_EXPORTED("canister_update set_domains");
void set_look() WASM_SYMBOL_EXPORTED("canister_update set_look");
void set_website() WASM_SYMBOL_EXPORTED("canister_update set_website");

void cycles() WASM_SYMBOL_EXPORTED("canister_query cycles");
void look() WASM_SYMBOL_EXPORTED("canister_query look");
void info() WASM_SYMBOL_EXPORTED("canister_query info");
void http_request() WASM_SYMBOL_EXPORTED("canister_query http_request");
