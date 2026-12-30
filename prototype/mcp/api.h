#pragma once

#include "wasm_symbol.h"

void canister_init() WASM_SYMBOL_EXPORTED("canister_init");
void canister_inspect_message()
    WASM_SYMBOL_EXPORTED("canister_inspect_message");
void set_origin() WASM_SYMBOL_EXPORTED("canister_update set_origin");
void set_backend() WASM_SYMBOL_EXPORTED("canister_update set_backend");
void set_lifetimes() WASM_SYMBOL_EXPORTED("canister_update set_lifetimes");
void seen() WASM_SYMBOL_EXPORTED("canister_query seen");
void end_all() WASM_SYMBOL_EXPORTED("canister_update end_all");
void stats() WASM_SYMBOL_EXPORTED("canister_query stats");
void allow() WASM_SYMBOL_EXPORTED("canister_update allow");
void agents() WASM_SYMBOL_EXPORTED("canister_query agents");
void remove_agent() WASM_SYMBOL_EXPORTED("canister_update remove_agent");
void drafts() WASM_SYMBOL_EXPORTED("canister_query drafts");
void http_request() WASM_SYMBOL_EXPORTED("canister_query http_request");
void http_request_update()
    WASM_SYMBOL_EXPORTED("canister_update http_request_update");
