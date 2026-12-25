# <picture><source media="(prefers-color-scheme: dark)" srcset="https://raw.githubusercontent.com/onicai/email-canister/main/webmail/brand/default-brand/logos/logo-on-dark.svg"><img src="https://raw.githubusercontent.com/onicai/email-canister/main/webmail/brand/default-brand/logos/logo-on-light.svg" alt="email-canister" height="56"></picture>

Email for your own domain, run from Internet Computer canisters you control.

- **Receive** mail through the DFINITY SMTP gateway, into a C++ canister that stores and indexes it in SQLite.
- **Read and send** in a webmail served from an asset canister, signed in with Internet Identity. There are no passwords.
- **Send** through a small relay app on Caffeine, which hands mail to its mail gateway. A message is typed as text, or is an HTML email (a newsletter, say) whose source is pasted or opened from a file, with a preview, and sent as it is. A message goes to at most 50 recipients; a larger list takes several messages.
- **Calendar**: every mailbox has one, shared by its members. An invitation that arrives by mail is added to it, marked as not answered, with its repeats, and follows its sender's updates. A member accepts or declines it, and the answer goes to its organizer by mail. A member's own event can have guests: they get the invitation, its changes and its cancellation by mail from the mailbox, and their answers by mail show in the event. An event can have a video meeting in an OpenChat chat, its meeting room: a direct chat with the member, a group or channel the admin set up for everyone, or one the mailbox's members set up. The invitation carries the room's link, and Join opens it; at meeting time someone opens the chat and presses Start. Any calendar app that subscribes by URL can follow it at a private link, as a standard iCalendar (`.ics`) file. Those apps fetch it on their own schedule, some only every few hours.
- **Brand** the webmail with your own name, logo, fonts and colours, and a picture behind its panels. Each member can choose a picture of their own instead, whether their webmail is light, dark or as their system is set, and what a swipe across a message does on a touch screen.

> **Status: production**, from release 1.0.0 on. Every upgrade from one 1.x release to a later one keeps all mail, with no reinstall, also when it skips releases in between. The backend's Candid interface stays compatible through 1.x: a release can add to it, but what calls it today keeps working. Read the [known limits](docs/design.md#known-limits) before relying on it, and keep your own copy of mail that matters.

## How it works

[How email-canister works](https://claude.ai/artifact/ToCBwEqQCT4fojJvNituFr) explains each component and mail path with diagrams. Its source is [docs/how-it-works.html](docs/how-it-works.html).

[docs/design.md](docs/design.md) explains the architecture, the access model, the rules the implementation follows and the measured limits. [ROADMAP.md](ROADMAP.md) lists what comes next.

## Repository layout

```
src/              the backend canister (C++20): SMTP handlers, ingest, storage, outbox, admin and mailbox API
manager/          the canister that upgrades a group of deployments (docs/manager.md)
creator/          the canister that makes the canisters of new deployments for it
webmail-canister/ the webmail as one wasm, with its files inside (docs/webmail-canister.md)
shims/            charset conversion and small adapters for libetpan
vendor/           SQLite, libetpan and certified-assets, pinned (see THIRD_PARTY.md)
webmail/          the webmail (React, Vite), its brand system (webmail/brand) and end-to-end tests
test/             replica tests (pytest), charset tests, and a stub of the relay bridge
tools/            generators for checked-in tables
scripts/          repository checks
docs/             design notes
```

## Build and test

The backend is built with icpp-pro, pinned in `requirements.txt`. Every build and test command is a `make` target.

Setup, once:
- Python 3.11 with `pip install -r requirements.txt`
- Node.js 22 and the `icp` CLI
- `jq`, for the tests of the CI
- a local identity without funds for the tests: `icp identity new email-canister-test --storage plaintext`

```bash
make build-all                    # first build, including libraries (slow)
(cd webmail && npm ci)
make build-managers build-managers-test build-webmail build-relay-stub
make build build-test             # after changing src/
make build-managers build-managers-test   # after changing manager/ or creator/
make build-webmail                # after changing webmail-canister/ or webmail/
icp network start -d              # a local replica, with Internet Identity at id.ai.localhost
                                  # (restart a network started before `ii: true` was in icp.yaml)
make test                         # Python, replica and webmail end-to-end tests
```

## Releases and deploying

Each release on GitHub is a zip with the backend wasm, built reproducibly in Docker, the generic webmail with its brand script, the same webmail [as one wasm](docs/webmail-canister.md), the relay bridge and the deploy scripts. A domain is deployed from a release, without building anything: see the [setup guide](docs/setup-guide.md). The [upgrade guide](docs/upgrade-guide.md) takes a deployment to a later release. How releases are made is in [README-Release-Guide.md](README-Release-Guide.md).

## Contributing

- Work on a branch and open a pull request into `main`. A round of work is one pull request: fewer pull requests take fewer CodeRabbit reviews, which keeps the project within its review limit. Split a round only for a real reason: an unrelated area, or a change too big to review at once. Pull requests that then share files are stacked, each based on the branch before it. A stacked pull request gets no CodeRabbit review, and is moved to `main` before its base branch is deleted.
- Enable the repository's git hooks once per clone: `git config core.hooksPath .githooks`.
  Before a push, `.githooks/pre-push` lints the files it changes as CI does (clang-format, black, pylint, prettier) and checks that the tests list each method of the `.did`. It needs the tools at CI's versions: `scripts/pip-install.sh`, `icpp install-wasi-sdk` and `npm ci` in `webmail/`. When a tool is at another version it names the conda environment to activate, once `git config email-canister.condaEnv <name>` names the one that holds them.
- Protocol code (iCalendar and iTIP, MIME, SMTP): before the review rounds, read the RFC section for each method or message the code sends, and try edge inputs, such as an invitation without an `ORGANIZER` or a cancellation for only some of the guests (RFC 5546, section 3.2.5). Reviews of the code's shape tend to miss these. Fix a rule where it applies: a rule on what is sent, such as folding at 75 octets, belongs where the output is written, which also covers what was stored before.
- CI runs the full test suite on every pull request that changes more than `docs/` or `.md` files. One that changes `docs/upgrade-guide.md` runs the replica tests, which run its upgrade commands. Locally, running the tests a change touches is enough.
  - A new replica test module gets a quick round on CI before its pull request: run the `cicd` workflow by hand on the branch with `tests` set to the module, such as `test/canister/test_itip.py`. It runs those tests alone and no webmail tests, in a few minutes instead of a quarter of an hour.
  - A fix's fail-first run comes before its pull request opens: the fix's test without the fix, on a scratch branch, in a `cicd` run started by hand (with `tests` set to the module, for replica tests). The pull request's description links that run and its result; a description never carries a placeholder, such as a result still to come. The scratch branch stays while the pull request is open, and is deleted once it merges.
  - A release branch, too, is pushed before its pull request: a `cicd` run started by hand on it with `reproducible-build` gives the hashes its notes cite, so the pull request opens on a commit whose notes name them ([README-Release-Guide.md](README-Release-Guide.md), step 4).
  - `make test-python` needs no replica. Among others, it checks that every RFC example `test_itip.py` sends, and each copy its tests make of one, is well formed (`test/test_itip_fixtures.py`).
- Before a pull request is merged:
  - a code review of the branch, then a security review, each repeated until a round leaves nothing to address; a fix from either goes through both. A round that only undoes an earlier round's fix ends the loop: the pull request records the choice;
  - CodeRabbit's review on GitHub, whose findings are fixed or answered. It never blocks a merge: when it is rate-limited or slow, the pull request merges on the other reviews and says so;
  - `scripts/check-neutral.sh` passes. The repository is public and describes the product only, so files, commits and pull request text name no deployment, person or mail service; the script checks files and commit messages against a list of names kept outside the repository, and lets this repository's own address through, the words "onicai brand", which name the webmail's default look and are for nothing else, and that name alone, no other, in the look's own files (`webmail/brand/default-brand/`). CI skips it on a pull request from a fork, which gets no secrets, so a maintainer runs it before merging one;
  - CI passes. `main` takes changes only through a pull request, whose check `all checks` passes once every CI job passed or was skipped for its files. The check counts only for a run into `main`: a stacked pull request moved to `main` gets it with its next push, or when it is closed and reopened.

  The pull request lists each review's findings and what was done about them. A vulnerability in a released version stays out of it: see [Security vulnerabilities](README-Release-Guide.md#security-vulnerabilities).

## Licence

MIT, see [LICENSE](LICENSE). It covers the logo and icon files of the webmail's default look (`webmail/brand/default-brand/`), not the rest of the onicai brand or its name. Third-party code is listed in [THIRD_PARTY.md](THIRD_PARTY.md).
