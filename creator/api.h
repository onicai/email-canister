// The methods of creator.did, and the canister's entry points

#pragma once

#include "wasm_symbol.h"

void canister_init() WASM_SYMBOL_EXPORTED("canister_init");
void canister_post_upgrade() WASM_SYMBOL_EXPORTED("canister_post_upgrade");
void canister_inspect_message()
    WASM_SYMBOL_EXPORTED("canister_inspect_message");

void change_settings() WASM_SYMBOL_EXPORTED("canister_update change_settings");
void allow() WASM_SYMBOL_EXPORTED("canister_update allow");
void try_again() WASM_SYMBOL_EXPORTED("canister_update try_again");
void give_up() WASM_SYMBOL_EXPORTED("canister_update give_up");
void order() WASM_SYMBOL_EXPORTED("canister_update order");
void new_link() WASM_SYMBOL_EXPORTED("canister_update new_link");

void my_order() WASM_SYMBOL_EXPORTED("canister_query my_order");
void my_orders() WASM_SYMBOL_EXPORTED("canister_query my_orders");
void people() WASM_SYMBOL_EXPORTED("canister_query people");
void all_orders() WASM_SYMBOL_EXPORTED("canister_query orders");
void events() WASM_SYMBOL_EXPORTED("canister_query events");
void status() WASM_SYMBOL_EXPORTED("canister_query status");

#ifdef CREATOR_TEST_HOOKS
// Test builds only (build/creator-test.wasm)
void dev_fail() WASM_SYMBOL_EXPORTED("canister_update dev_fail");
#endif
