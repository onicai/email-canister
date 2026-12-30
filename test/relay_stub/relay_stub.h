#pragma once

#include "wasm_symbol.h"

void relaySend() WASM_SYMBOL_EXPORTED("canister_update relaySend");
void relayDomain() WASM_SYMBOL_EXPORTED("canister_update relayDomain");
void stub_set_domain() WASM_SYMBOL_EXPORTED("canister_update stub_set_domain");
void stub_report() WASM_SYMBOL_EXPORTED("canister_update stub_report");
void stub_commit() WASM_SYMBOL_EXPORTED("canister_update stub_commit");
void stub_set_mode() WASM_SYMBOL_EXPORTED("canister_update stub_set_mode");
void stub_finish() WASM_SYMBOL_EXPORTED("canister_update stub_finish");
void stub_forward() WASM_SYMBOL_EXPORTED("canister_update stub_forward");
void stub_pay() WASM_SYMBOL_EXPORTED("canister_update stub_pay");
void stub_create() WASM_SYMBOL_EXPORTED("canister_update stub_create");
void stub_set_manager()
    WASM_SYMBOL_EXPORTED("canister_update stub_set_manager");
void stub_set_up() WASM_SYMBOL_EXPORTED("canister_update stub_set_up");
void stub_new_link() WASM_SYMBOL_EXPORTED("canister_update stub_new_link");
void stub_sleep() WASM_SYMBOL_EXPORTED("canister_update stub_sleep");
void stub_wake() WASM_SYMBOL_EXPORTED("canister_update stub_wake");
void stub_reset() WASM_SYMBOL_EXPORTED("canister_update stub_reset");
void stub_stats() WASM_SYMBOL_EXPORTED("canister_query stub_stats");
