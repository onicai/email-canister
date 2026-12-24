// The methods of manager.did, and the canister's entry points

#pragma once

#include "wasm_symbol.h"

void canister_init() WASM_SYMBOL_EXPORTED("canister_init");
void canister_post_upgrade() WASM_SYMBOL_EXPORTED("canister_post_upgrade");
void canister_inspect_message()
    WASM_SYMBOL_EXPORTED("canister_inspect_message");

void upload_start() WASM_SYMBOL_EXPORTED("canister_update upload_start");
void upload_chunk() WASM_SYMBOL_EXPORTED("canister_update upload_chunk");
void propose() WASM_SYMBOL_EXPORTED("canister_update propose");
void approve() WASM_SYMBOL_EXPORTED("canister_update approve");
void start_upgrades() WASM_SYMBOL_EXPORTED("canister_update start_upgrades");
void cancel() WASM_SYMBOL_EXPORTED("canister_update cancel");
void pause_upgrades() WASM_SYMBOL_EXPORTED("canister_update pause");
void wake() WASM_SYMBOL_EXPORTED("canister_update wake");
void backup() WASM_SYMBOL_EXPORTED("canister_query backup");

void status() WASM_SYMBOL_EXPORTED("canister_query status");
void releases() WASM_SYMBOL_EXPORTED("canister_query releases");
void proposals() WASM_SYMBOL_EXPORTED("canister_query proposals");
void upgrades() WASM_SYMBOL_EXPORTED("canister_query upgrades");
void deployments() WASM_SYMBOL_EXPORTED("canister_query deployments");
void events() WASM_SYMBOL_EXPORTED("canister_query events");

void work() WASM_SYMBOL_EXPORTED("canister_update work");

#ifdef MANAGER_TEST_HOOKS
// Test builds only (build/manager-test.wasm)
void dev_fail() WASM_SYMBOL_EXPORTED("canister_update dev_fail");
#endif
