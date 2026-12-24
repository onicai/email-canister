# The manager

An operator of several deployments can put one canister in charge of upgrading their backends: the manager, in `manager/`. Its approvers decide together, on-chain, which releases it may install and where. Its rules and its log are public.

> **Status: in development.** It keeps approvers, releases and deployments, and enforces the rules below. It does not call a deployment yet: the upgrade itself comes next. It has its own version number and is not part of a release.

## What it can do

A canister that upgrades a deployment has to be one of its controllers, and a controller could also read, erase or replace it. The manager's limit is its code: it has no method that reads mail, downloads a deployment's snapshot, reinstalls, uninstalls or deletes a canister, or installs a wasm that was not approved. `test/test_build_config.py` holds the list of the calls it makes, and fails when the code makes another one.

Whoever controls the manager can replace that code, and so controls every deployment under it. Choose its controllers as carefully as those of a deployment.

## Approvals

The settings name the approvers, how many of them each kind of action needs, and how long the action then waits. The operator chooses them at the installation:

| Action                                                   | Setting      |
| -------------------------------------------------------- | ------------ |
| Add a deployment, or go on after a pause                 | `routine`    |
| Approve a release                                        | `release`    |
| Approve an urgent release, with a shorter wait           | `urgent`     |
| Change the settings, the approvers included              | `settings`   |
| Upload a wasm, propose, cancel, pause, download a backup | one approver |

- A proposal says in full what it does, and has a hash. An approval names both the proposal and its hash, so that nobody approves something else than they read. Work the hash out yourself from the text you read, as one node answers a query: `printf '%s\n%s\n%s' <the manager's id> <the proposal's id> '<the text>' | shasum -a 256`. The text never has a quote in it: do not paste one that does.
- Proposing counts for no approval. The proposer approves like everyone else.
- The wait starts with the last approval needed. An approver who is taken off takes their approvals of open proposals with them. When the settings change, the wait of every open proposal starts again, and so does the time after which it expires.
- One approver can cancel a proposal while it waits, but not one that takes them off the approvers. Cancelling an approved release withdraws it.
- A proposal without enough approvals expires. New settings end every other proposal for settings, as it would undo the change.
- An urgent release needs at least the approvals of a release. New settings need at least the approvals and the wait of every other action, so that they are no way around them.
- A pause stops upgrades from starting. It does not stop proposals. Going on ends every other proposal to go on, so that none of them can end a later pause.

## A release

An approver uploads the wasm in pieces of 1 MiB, then proposes it with its version and its SHA-256. The manager computes the hash itself, and refuses the proposal when it differs. The other approvers compare the hash with the one in the release's notes, which anyone can reproduce from the source, before they approve.

## Its data

Everything is in one SQLite file in stable memory, which survives the manager's own upgrades. An approver downloads it with `backup`, in pieces; a copy opens in any SQLite tool. `events` is the log of what was proposed, approved, cancelled and done. The database refuses to change or delete an event.

## Build and test

`make build-manager` builds `build/manager.wasm`, after `make build-all`. The rules' tests are in `test/canister/test_manager.py`.
