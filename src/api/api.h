// The canister's exported methods

#pragma once

#include "wasm_symbol.h"

void canister_init() WASM_SYMBOL_EXPORTED("canister_init");
void canister_post_upgrade() WASM_SYMBOL_EXPORTED("canister_post_upgrade");
void canister_inspect_message()
    WASM_SYMBOL_EXPORTED("canister_inspect_message");

// For whoever upgrades the canister: hold.h
void upgrade_health() WASM_SYMBOL_EXPORTED("canister_update upgrade_health");
void upgrade_finish() WASM_SYMBOL_EXPORTED("canister_update upgrade_finish");

// The one-time link of a new deployment: setup.h
void claim_admin() WASM_SYMBOL_EXPORTED("canister_update claim_admin");
void claim_renew() WASM_SYMBOL_EXPORTED("canister_update claim_renew");

void smtp_request_validate()
    WASM_SYMBOL_EXPORTED("canister_query smtp_request_validate");
void smtp_request() WASM_SYMBOL_EXPORTED("canister_update smtp_request");

// Called only by the canister itself
void outbox_pump() WASM_SYMBOL_EXPORTED("canister_update outbox_pump");
void relay_report() WASM_SYMBOL_EXPORTED("canister_update relay_report");
void ingest_pump() WASM_SYMBOL_EXPORTED("canister_update ingest_pump");
void ingest_move() WASM_SYMBOL_EXPORTED("canister_update ingest_move");
void ingest_process() WASM_SYMBOL_EXPORTED("canister_update ingest_process");
void ingest_merge() WASM_SYMBOL_EXPORTED("canister_update ingest_merge");
void ingest_clean() WASM_SYMBOL_EXPORTED("canister_update ingest_clean");
void ingest_upgrade_file()
    WASM_SYMBOL_EXPORTED("canister_update ingest_upgrade_file");
// The transform of the canister's DKIM key fetches, which the management
// canister calls on every node
void dkim_transform() WASM_SYMBOL_EXPORTED("canister_query dkim_transform");
// The same for the check for a newer release
void release_transform()
    WASM_SYMBOL_EXPORTED("canister_query release_transform");
// And for the checks of the deployment's names
void names_transform() WASM_SYMBOL_EXPORTED("canister_query names_transform");

void admin_set_domain()
    WASM_SYMBOL_EXPORTED("canister_update admin_set_domain");
void admin_set_bridge()
    WASM_SYMBOL_EXPORTED("canister_update admin_set_bridge");
void admin_settings() WASM_SYMBOL_EXPORTED("canister_query admin_settings");
void admin_reminder_mailbox()
    WASM_SYMBOL_EXPORTED("canister_query admin_reminder_mailbox");
void admin_set_reminder_mailbox()
    WASM_SYMBOL_EXPORTED("canister_update admin_set_reminder_mailbox");
void admin_look() WASM_SYMBOL_EXPORTED("canister_update admin_look");
void admin_set_look() WASM_SYMBOL_EXPORTED("canister_update admin_set_look");
void admin_website() WASM_SYMBOL_EXPORTED("canister_update admin_website");
void admin_set_website()
    WASM_SYMBOL_EXPORTED("canister_update admin_set_website");
void admin_names() WASM_SYMBOL_EXPORTED("canister_query admin_names");
void admin_names_check()
    WASM_SYMBOL_EXPORTED("canister_update admin_names_check");
void admin_create_mailbox()
    WASM_SYMBOL_EXPORTED("canister_update admin_create_mailbox");
void admin_add_member()
    WASM_SYMBOL_EXPORTED("canister_update admin_add_member");
void admin_remove_member()
    WASM_SYMBOL_EXPORTED("canister_update admin_remove_member");
void admin_set_name() WASM_SYMBOL_EXPORTED("canister_update admin_set_name");
void admin_people() WASM_SYMBOL_EXPORTED("canister_query admin_people");
void admin_add_admin() WASM_SYMBOL_EXPORTED("canister_update admin_add_admin");
void admin_remove_admin()
    WASM_SYMBOL_EXPORTED("canister_update admin_remove_admin");
void admin_set_disabled()
    WASM_SYMBOL_EXPORTED("canister_update admin_set_disabled");
void admin_set_quota() WASM_SYMBOL_EXPORTED("canister_update admin_set_quota");
void admin_purge() WASM_SYMBOL_EXPORTED("canister_update admin_purge");
void admin_retry_moves()
    WASM_SYMBOL_EXPORTED("canister_update admin_retry_moves");
void admin_check() WASM_SYMBOL_EXPORTED("canister_update admin_check");
void admin_list_entries()
    WASM_SYMBOL_EXPORTED("canister_query admin_list_entries");
void admin_ingest_stats()
    WASM_SYMBOL_EXPORTED("canister_query admin_ingest_stats");
void admin_storage_totals()
    WASM_SYMBOL_EXPORTED("canister_query admin_storage_totals");
void admin_meeting_rooms()
    WASM_SYMBOL_EXPORTED("canister_query admin_meeting_rooms");
void admin_meeting_room_put()
    WASM_SYMBOL_EXPORTED("canister_update admin_meeting_room_put");
void admin_meeting_room_delete()
    WASM_SYMBOL_EXPORTED("canister_update admin_meeting_room_delete");
void admin_agents() WASM_SYMBOL_EXPORTED("canister_query admin_agents");
void admin_agent_remove()
    WASM_SYMBOL_EXPORTED("canister_update admin_agent_remove");
void admin_set_agents()
    WASM_SYMBOL_EXPORTED("canister_update admin_set_agents");

void add_cycles() WASM_SYMBOL_EXPORTED("canister_update add_cycles");
void return_cycles() WASM_SYMBOL_EXPORTED("canister_update return_cycles");
void admin_cycles() WASM_SYMBOL_EXPORTED("canister_query admin_cycles");
void set_payer() WASM_SYMBOL_EXPORTED("canister_update set_payer");

void mail_me() WASM_SYMBOL_EXPORTED("canister_query mail_me");
void mail_list() WASM_SYMBOL_EXPORTED("canister_query mail_list");
void mail_get() WASM_SYMBOL_EXPORTED("canister_query mail_get");
void mail_search() WASM_SYMBOL_EXPORTED("canister_query mail_search");
void mail_set_flags() WASM_SYMBOL_EXPORTED("canister_update mail_set_flags");
void mail_delete() WASM_SYMBOL_EXPORTED("canister_update mail_delete");
void mail_move() WASM_SYMBOL_EXPORTED("canister_update mail_move");
void mail_block() WASM_SYMBOL_EXPORTED("canister_update mail_block");
void mail_unblock() WASM_SYMBOL_EXPORTED("canister_update mail_unblock");
void mail_blocked() WASM_SYMBOL_EXPORTED("canister_query mail_blocked");
void mail_drafts() WASM_SYMBOL_EXPORTED("canister_query mail_drafts");
void mail_draft_get() WASM_SYMBOL_EXPORTED("canister_query mail_draft_get");
void mail_draft_put() WASM_SYMBOL_EXPORTED("canister_update mail_draft_put");
void mail_draft_delete()
    WASM_SYMBOL_EXPORTED("canister_update mail_draft_delete");
void mail_draft_send() WASM_SYMBOL_EXPORTED("canister_update mail_draft_send");
void mail_send() WASM_SYMBOL_EXPORTED("canister_update mail_send");
void mail_outbox_list() WASM_SYMBOL_EXPORTED("canister_query mail_outbox_list");
void mail_outbox_get() WASM_SYMBOL_EXPORTED("canister_query mail_outbox_get");
void mail_outbox_resend()
    WASM_SYMBOL_EXPORTED("canister_update mail_outbox_resend");
void mail_keep() WASM_SYMBOL_EXPORTED("canister_update mail_keep");
void mail_outbox_keep()
    WASM_SYMBOL_EXPORTED("canister_update mail_outbox_keep");
void mail_outbox_delete()
    WASM_SYMBOL_EXPORTED("canister_update mail_outbox_delete");
void mail_outbox_delete_many()
    WASM_SYMBOL_EXPORTED("canister_update mail_outbox_delete_many");
void mail_export_freeze()
    WASM_SYMBOL_EXPORTED("canister_update mail_export_freeze");
void mail_export_thaw()
    WASM_SYMBOL_EXPORTED("canister_update mail_export_thaw");
void mail_export_chunk()
    WASM_SYMBOL_EXPORTED("canister_query mail_export_chunk");
void mail_cal_list() WASM_SYMBOL_EXPORTED("canister_query mail_cal_list");
void mail_cal_put() WASM_SYMBOL_EXPORTED("canister_update mail_cal_put");
void mail_cal_delete() WASM_SYMBOL_EXPORTED("canister_update mail_cal_delete");
void mail_cal_accept() WASM_SYMBOL_EXPORTED("canister_update mail_cal_accept");
void mail_cal_answer() WASM_SYMBOL_EXPORTED("canister_update mail_cal_answer");
void mail_cal_invite() WASM_SYMBOL_EXPORTED("canister_update mail_cal_invite");
void mail_cal_uninvite()
    WASM_SYMBOL_EXPORTED("canister_update mail_cal_uninvite");
void mail_cal_add() WASM_SYMBOL_EXPORTED("canister_update mail_cal_add");
void mail_cal_feed() WASM_SYMBOL_EXPORTED("canister_query mail_cal_feed");
void mail_cal_feed_reset()
    WASM_SYMBOL_EXPORTED("canister_update mail_cal_feed_reset");
void mail_cal_feed_stop()
    WASM_SYMBOL_EXPORTED("canister_update mail_cal_feed_stop");
void mail_background() WASM_SYMBOL_EXPORTED("canister_query mail_background");
void mail_background_set()
    WASM_SYMBOL_EXPORTED("canister_update mail_background_set");
void mail_theme() WASM_SYMBOL_EXPORTED("canister_query mail_theme");
void mail_theme_set() WASM_SYMBOL_EXPORTED("canister_update mail_theme_set");
void mail_swipes() WASM_SYMBOL_EXPORTED("canister_query mail_swipes");
void mail_swipes_set() WASM_SYMBOL_EXPORTED("canister_update mail_swipes_set");
void mail_meeting_rooms()
    WASM_SYMBOL_EXPORTED("canister_query mail_meeting_rooms");
void mail_meeting_room_put()
    WASM_SYMBOL_EXPORTED("canister_update mail_meeting_room_put");
void mail_meeting_room_delete()
    WASM_SYMBOL_EXPORTED("canister_update mail_meeting_room_delete");
void mail_meeting_preset_set()
    WASM_SYMBOL_EXPORTED("canister_update mail_meeting_preset_set");
void mail_openchat_set()
    WASM_SYMBOL_EXPORTED("canister_update mail_openchat_set");
void mail_agents() WASM_SYMBOL_EXPORTED("canister_query mail_agents");
void mail_agent_rename()
    WASM_SYMBOL_EXPORTED("canister_update mail_agent_rename");
void mail_agent_add_mailbox()
    WASM_SYMBOL_EXPORTED("canister_update mail_agent_add_mailbox");
void mail_agent_remove_mailbox()
    WASM_SYMBOL_EXPORTED("canister_update mail_agent_remove_mailbox");
void mail_agent_remove()
    WASM_SYMBOL_EXPORTED("canister_update mail_agent_remove");
void mail_retention() WASM_SYMBOL_EXPORTED("canister_query mail_retention");
void mail_retention_preview()
    WASM_SYMBOL_EXPORTED("canister_query mail_retention_preview");
void mail_retention_set()
    WASM_SYMBOL_EXPORTED("canister_update mail_retention_set");

// The calendar feed, for anyone who has its address
void http_request() WASM_SYMBOL_EXPORTED("canister_query http_request");
void http_request_update()
    WASM_SYMBOL_EXPORTED("canister_update http_request_update");
void agent_request() WASM_SYMBOL_EXPORTED("canister_update agent_request");

#ifdef EMAIL_CANISTER_TEST_HOOKS
void dev_agent_connect()
    WASM_SYMBOL_EXPORTED("canister_update dev_agent_connect");
void dev_agent_draft() WASM_SYMBOL_EXPORTED("canister_update dev_agent_draft");
void dev_agent_read() WASM_SYMBOL_EXPORTED("canister_update dev_agent_read");
void dev_agent_asks() WASM_SYMBOL_EXPORTED("canister_query dev_agent_asks");
void dev_hold() WASM_SYMBOL_EXPORTED("canister_update dev_hold");
void dev_names_answer()
    WASM_SYMBOL_EXPORTED("canister_update dev_names_answer");
void dev_names_asked() WASM_SYMBOL_EXPORTED("canister_update dev_names_asked");
void dev_names_real() WASM_SYMBOL_EXPORTED("canister_update dev_names_real");
void dev_names_tick() WASM_SYMBOL_EXPORTED("canister_update dev_names_tick");
void dev_names_pause() WASM_SYMBOL_EXPORTED("canister_query dev_names_pause");
void dev_pause() WASM_SYMBOL_EXPORTED("canister_update dev_pause");
void dev_set_backlog_cap()
    WASM_SYMBOL_EXPORTED("canister_update dev_set_backlog_cap");
void dev_message() WASM_SYMBOL_EXPORTED("canister_query dev_message");
void dev_search() WASM_SYMBOL_EXPORTED("canister_query dev_search");
void dev_outbox_timing()
    WASM_SYMBOL_EXPORTED("canister_update dev_outbox_timing");
void dev_outbox_later()
    WASM_SYMBOL_EXPORTED("canister_update dev_outbox_later");
void dev_outbox_crash()
    WASM_SYMBOL_EXPORTED("canister_update dev_outbox_crash");
void dev_set_budgets() WASM_SYMBOL_EXPORTED("canister_update dev_set_budgets");
void dev_seed() WASM_SYMBOL_EXPORTED("canister_update dev_seed");
void dev_search_cost() WASM_SYMBOL_EXPORTED("canister_query dev_search_cost");
void dev_set_dedupe_window()
    WASM_SYMBOL_EXPORTED("canister_update dev_set_dedupe_window");
void dev_trap_moves() WASM_SYMBOL_EXPORTED("canister_update dev_trap_moves");
void dev_last_cost() WASM_SYMBOL_EXPORTED("canister_query dev_last_cost");
void dev_cost_mail_list()
    WASM_SYMBOL_EXPORTED("canister_update dev_cost_mail_list");
void dev_cost_mail_get()
    WASM_SYMBOL_EXPORTED("canister_update dev_cost_mail_get");
void dev_cost_mail_export_chunk()
    WASM_SYMBOL_EXPORTED("canister_update dev_cost_mail_export_chunk");
void dev_hide_file() WASM_SYMBOL_EXPORTED("canister_update dev_hide_file");
void dev_cache() WASM_SYMBOL_EXPORTED("canister_query dev_cache");
void dev_stat() WASM_SYMBOL_EXPORTED("canister_query dev_stat");
void dev_set_export_timing()
    WASM_SYMBOL_EXPORTED("canister_update dev_set_export_timing");
void dev_schema_step() WASM_SYMBOL_EXPORTED("canister_update dev_schema_step");
void dev_file_exec() WASM_SYMBOL_EXPORTED("canister_update dev_file_exec");
void dev_damage_file() WASM_SYMBOL_EXPORTED("canister_update dev_damage_file");
void dev_fail_statements()
    WASM_SYMBOL_EXPORTED("canister_update dev_fail_statements");
void dev_clean_due() WASM_SYMBOL_EXPORTED("canister_query dev_clean_due");
void dev_retention_sweep()
    WASM_SYMBOL_EXPORTED("canister_update dev_retention_sweep");
void dev_retention_since()
    WASM_SYMBOL_EXPORTED("canister_update dev_retention_since");
void dev_dkim_key() WASM_SYMBOL_EXPORTED("canister_update dev_dkim_key");
void dev_dkim_cached() WASM_SYMBOL_EXPORTED("canister_query dev_dkim_cached");
void dev_dkim_budget() WASM_SYMBOL_EXPORTED("canister_update dev_dkim_budget");
void dev_inspect() WASM_SYMBOL_EXPORTED("canister_query dev_inspect");
void dev_seed_registry()
    WASM_SYMBOL_EXPORTED("canister_update dev_seed_registry");
void dev_release_fetch()
    WASM_SYMBOL_EXPORTED("canister_update dev_release_fetch");
void dev_release_set() WASM_SYMBOL_EXPORTED("canister_update dev_release_set");
#endif
