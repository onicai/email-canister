# The manager

Whoever runs several deployments can put one canister in charge of them: the manager, in `manager/`. It upgrades them, and sets up new ones. Its approvers decide together, on-chain, which releases it may install and where. Its rules and its log are public.

> **Status: in development.** It upgrades backends and webmails, restores their snapshots, and installs new deployments in canisters that another canister makes. Later: topping up cycles. It has its own version number. A release carries it for groups of deployments, and a single deployment does not need it. Have it reviewed from outside before it controls mail that matters.

## What it can do

A canister that upgrades a deployment has to be one of its controllers, and a controller could also read, erase or replace it. The manager's limit is its code: it has no method that reads mail, downloads a deployment's snapshot, reinstalls, uninstalls or deletes a canister, or installs a wasm that was not approved. Its settings can name [a canister that sends the deployments' mail](#the-sending-canister), which sees all outgoing mail of each deployment that uses it. They can also name [a canister that pays for the deployments](#the-payer). A backend that the manager alone controls then becomes a controller of itself, as it can count its cycles only so. The backend has no method that uses this, but a serious flaw in it could then replace or delete it, and the snapshots with it. The first installation of a [new deployment](#a-new-deployment) is the one that is no upgrade, and the IC refuses that for a canister with a program. `test/test_build_config.py` holds the list of the calls it makes, and fails when the code makes another one.

Whoever controls the manager can replace that code, and so controls every deployment under it. Choose its controllers as carefully as those of a deployment.

## A deployment

A deployment has two or three canisters, its parts:

1. the **backend**, whose id names the deployment everywhere;
2. the **webmail**, as [`webmail.wasm`](webmail-canister.md). A webmail in an asset canister cannot be under the manager: [move it over](webmail-canister.md#move-from-an-asset-canister) first;
3. the **domain canister**, if the bare domain has one of its own. It runs `webmail.wasm` too, and only sends browsers on to the website, or says that there is none yet.

The manager upgrades all of them to the same release, or none. It checks that the webmail and the domain canister belong to this backend, and it cannot change that, nor their look and addresses.

## Approvals

The settings name the approvers, how many of them each kind of action needs, and how long the action then waits. You choose them at the installation:

| Action                                                          | Setting                  |
| --------------------------------------------------------------- | ------------------------ |
| Add a deployment, or go on after a pause                        | `routine`                |
| Approve a release                                               | `release`                |
| Approve an urgent release, with a shorter wait                  | `urgent`                 |
| Go back to a snapshot after mail came in, which loses that mail | `restore`                |
| Change the settings, or hand a deployment back                  | `settings`               |
| Cancel, pause, or download a backup                             | one approver             |
| Confirm the check of a group                                    | one approver             |
| Upload a wasm, propose, or try one deployment again             | one approver or operator |

- **Operators** prepare: they upload, propose, and ask for another try, and they see everything. They approve, confirm and stop nothing, so none of them can be an approver too. For a program that uploads releases, for example.
- A proposal says in full what it does, and has a hash. An approval names both the proposal and its hash, so that nobody approves something else than they read. Work the hash out yourself from the text you read, as one node answers a query: `printf '%s\n%s\n%s' <the manager's id> <the proposal's id> '<the text>' | shasum -a 256`. The text never has a quote in it: do not paste one that does.
- Proposing counts for no approval. The proposer approves like everyone else.
- The wait starts with the last approval needed. An approver who is taken off takes their approvals of open proposals with them. When the settings change, the wait of every open proposal starts again, and so does the time after which it expires.
- One approver can cancel a proposal while it waits, but not one that takes them off the approvers. Canceling an approved release withdraws it for good, as a version and a wasm are approved only once: a corrected release takes a new version. And an approved restore or hand-back can be canceled until it begins.
- A proposal without enough approvals expires. New settings end every other proposal for settings, as it would undo the change.
- An urgent release and a restore need at least the approvals of a release. New settings need at least the approvals and the wait of every other action, so that they are no way around them.
- A pause stops upgrades from starting. It does not stop proposals. Going on ends every other proposal to go on, so that none of them can end a later pause.

## A release

A release is one version with two wasms: the backend and the webmail. An approver or an operator uploads both in pieces of 1 MiB, then proposes them together, with the version and the SHA-256 of each. The manager computes the hashes itself, and refuses the proposal when one differs. The other approvers compare both hashes with those in the release's notes, which anyone can reproduce from the source, before they approve.

## From group to group

The settings name the deployments of group 1, such as a test deployment, and of group 2, such as your own. All others are group 3. A deployment that new settings move to a group that the release has reached gets it at once.

1. A release that was approved goes to group 1 by itself.
2. Once the release passed the last look at every deployment of the group, it waits. `status` says since when. An approver now checks those deployments by hand.
3. One approver calls `confirm_check` with the version and the group, and the release goes to group 2. There it waits again, and after the second check it goes to group 3.

- **It always stops**, also at a group without deployments, and also for an urgent release. So a mistake in the settings cannot send a release to everyone at once.
- **A newer release takes the place of the one on its way**, and starts at group 1. Withdrawing a release stops it at once. Neither touches the deployment in hand once its wasm is being sent, except that a withdrawn release is not installed any more.
- **A failure pauses everything.** After people let it go on, the deployment that failed is left as it is until an approver or an operator calls `try_again` for it, or a newer release comes. Until then its group is not done. That try comes when the deployment in hand is done, and a restore in the meantime calls it off. When that try goes well, the snapshots of the one that failed get their end too.
- **Only a check counts.** `deployments` shows as `passed` the release, by its backend's hash, that passed its last look there on all parts. An install and a restore of any part clear that. When a deployment runs the release already, the manager installs nothing and only checks it. One that gives no answer to that check does not pass, but pauses nothing. The same goes for one that runs a newer release: as long as it is in group 1 or 2, the older one goes no further.
- **A deployment with too few cycles is skipped.** That pauses nothing. The manager looks at it again each day, and upgrades it once it can pay for that.
- **A deployment without a program**, as the IC removes that once the cycles are gone, is marked as ended. The manager installs nothing into it until it is added again. The same goes for one of which the manager no longer controls a part, after a failure that pauses the queue once. It can be added again, also with another webmail, once its last job has ended; the manager then does nothing more with the old one, so take the manager off its controllers.

## An upgrade

The manager upgrades one deployment at a time, and writes each step down before it asks for it. In groups 1 and 2, the next one waits for the last look at the one before. In group 3 it does not.

1. **Look** at all parts. Each has to run a release that was approved here once, and no newer one, and only its controllers may be able to read its snapshots. So approve the release that your deployments run today first.
2. **Reserve**, for each part. A snapshot counts as storage, so it can double the cycles that the IC wants the deployment to keep. While there is one, the manager lowers a freezing threshold of more than 30 days to 30 days. It also deletes the snapshot of the upgrade before, if that one went well, and only then sees whether the cycles suffice: a deployment that it skips has lost that snapshot too. When one part has too few, no part is upgraded.
3. **Send** each part its wasm, in pieces to its own store, while it still runs. This works on any subnet.
4. **Stop** the backend, and take a **snapshot**.
5. **Install** the release as an upgrade, with the argument that makes the backend refuse mail for a while (`hold_seconds`): senders try again later, so no mail is lost.
6. **Start** it, and **check** it with `upgrade_health`: the version, whether mail is still refused, the databases, and whether every mailbox file is converted.
7. **The other parts**: the same for the webmail, then for the domain canister. Their check is `info`: the version, and the backend they belong to. Whether the page works in a browser is for the people who check a group by hand.
8. **Finish**: mail comes in. A last look at all parts follows after `look_again_seconds`. The snapshots are deleted after `keep_seconds`, or later while a `restore` of them is proposed (an operator's proposal counts once somebody approved it), and then each part gets its own freezing threshold back. The manager tries that each hour until it works, also when the deployment has too few cycles for it and so refuses mail until a top-up; `deployments` shows it meanwhile.

What happens when something goes wrong:

- **Before the install took effect**, the manager starts the old version again. It does the same when, meanwhile, the release was withdrawn, or another controller installed a wasm or started the deployment.
- **When the check fails**, also because mailbox files are still not converted four minutes before the hold ends, it restores the snapshot, but only when the backend said that it still refuses mail, and stood still at least two minutes before that would have ended. Then no mail can be lost. It tries each step back for about 20 minutes, as the IC can refuse that for a while after an install.
- **When another part fails**, that part goes back, and then those before it, the backend last. The webmail holds no mail, so it can go back at any time. When it is too late for the backend, only that one stays new: this, or a part that cannot go back at all, is the one case in which the parts have different versions, until people decide. When it is the webmail that cannot go back, as when the manager is no controller of it any more, the backend stays new with it, and mail comes in at once.
- **Otherwise the new version stays**, and people decide: with a `restore` proposal, or a new release. They can do so from when mail comes in, before the last look.
- **A `restore` takes all parts back**, also a webmail that only a second try upgraded. One that took the place of another since then has no snapshot, and stays as it is. With the webmail, its look and its addresses go back to those from before the upgrade: an address that was taken off since then works again. So look at `info` after a restore, and take it off once more.
- **When an answer is lost**, or the manager itself is upgraded halfway, it asks the IC how the deployment is, and goes on from there. If another controller takes a snapshot just then, it can take that one for its own: both hold the same, as the deployment is stopped.
- **When the deployment cannot be reached or does not start**, the manager goes on trying, as it may be down. It gives up only when it is no longer a controller. After 30 minutes the deployment is set aside: once people let the queue go on, the others do not wait for it any more, and the manager keeps trying it between them. When it cannot be reached before it was stopped, nothing was changed, and the upgrade just fails. Any other controller of that deployment can start it, or take the manager off. Those controllers are trusted: they can do more to it than the manager can.
- **Every failure and every restore pauses the queue.** It also ends the open proposals to go on after an earlier pause. Going on takes the approvals of `routine`.

A release can only be installed this way when it knows the hold and `upgrade_health`: v1.2.4 and earlier don't. `upgrades` shows each upgrade's step and what went wrong.

## A new deployment

The settings can name a **creator**: a canister that makes empty canisters, for example for customers who sign up, and asks the manager to set a deployment up in them with `set_up`. It names three canisters, a backend, a webmail and one for the bare domain, and the mail domain. The webmail's address is always `mail.` and the mail domain. Nobody approves a setup, as the creator can only cause new, empty deployments, and at most `new_per_day` attempts in 24 hours.

1. **Vet**, for each part, before anything is sent. The IC keeps the history of a canister, and the manager wants its whole history to be this: the creator made it, with the manager as its only controller, and after that nobody but the manager installed anything in it. So nobody can have left anything in it, and a canister that ever held mail cannot get here. It has no environment variables, only its controllers can read its snapshots, its status and its log, it has no limits of its own on memory or calls, its freezing threshold is from 90 to 360 days, and it has half a trillion cycles or more. Give it more than that: the setup itself uses some, and an upgrade needs more than a trillion in each, or the deployment is skipped until a top-up.
2. **Send** the wasm, vet the canister once more, and install it with its settings (`found`). Then see whether it answers well (`try`). First the backend, then the others.
3. The deployment is on the list, in group 3. The normal last look follows, as `passed` shows. While a newer release is on its way, that look comes with the newer one, and when people withdrew that one, with the next release.

- It gets the newest release that people confirmed for group 3, also while a newer one is on its way to groups 1 and 2. Without one, `set_up` is refused. It has to be v1.3.0rc3 or later: the webmail of an earlier one refuses a bare domain without a website. A setup that still waits when its release is withdrawn takes the one before.
- `set_up` replies how far it is, and the creator asks again with the same number, attempt and content to look again: that never makes a second deployment.
- A setup that fails stops there, and pauses nothing. `upgrades` says what went wrong. The canisters stay under the manager, with cycles in them, and it refuses them under another number.
- **Another attempt.** After `failed` or `cancelled`, the creator can ask for the same with a higher `attempt`. It uses the same canisters, and vets them again. A part that the failed attempt installed stays as it is, or is upgraded when a newer release was confirmed since. As with every deployment, a new sending canister reaches a backend that was installed already with such an upgrade only: name it in the settings before the first order. It fails at once when it runs a newer release than the one that new deployments get now, or after about 20 installations. When `set_up` itself is refused, nothing of that attempt was begun, and nothing comes of it later.
- **What is left of a setup for good** goes back to people with `hand_back`, one canister at a time, with approvals and the wait as for a deployment: this works for each canister that is in no deployment and that no setup is using. When that fails, as for a canister that is gone, the queue goes on. The new controllers can then take its cycles out and delete it. The manager itself has no method that deletes a canister.
- **The first admin's link.** A new deployment has none. Once it is done, the creator calls `new_link` with its number and the hash of a new code, and the manager passes that on to the backend (`claim_renew`, [design.md](design.md)). The link works for an hour, and takes the place of the one before, so a lost one costs nothing. The backend refuses it for good once it has had an admin, and as long as it has a mailbox, which leaves an open link as it is. The manager refuses it for a deployment that was handed back, or that it no longer upgrades, also when that was added again since: there a controller can call `claim_renew`, after the deployment is handed back if the manager is the only one.
- **The webmail's address.** The webmail knows `mail.` and the mail domain from its installation, and works at its canister's own address before that name has its DNS records. A person has the same identity at both, as it comes from the canister's own address.
- **The bare domain** shows a page that says that the website is coming soon, until an admin of the deployment gives it a website with the backend's `admin_set_website`, which passes it on to that canister ([webmail-canister.md](webmail-canister.md#the-bare-domain)).
- What comes next is worked out anew each time: a `restore` or `hand_back`, then an urgent release, then new deployments in the order they came, then other releases. A pause holds up all but the first.
- When a call fails before anything is installed, the setup goes back to wait, from a minute up to an hour, and holds nobody up. After a day of that it gives up, and at once when the program itself refuses to be installed. Once its backend is installed, it goes on to its end like an upgrade, and gives up after `hold_seconds` without an answer.
- The new webmail has a plain look, with the mail domain as its name. Its admin changes the names, the main color and the logo on the Admin page.
- The new backend is told the ids of its webmail and of the canister on its mail domain, as every upgrade tells it. From them it checks its own names, registers them, and shows its admin which DNS records are missing. The manager has no part in that.
- An approver can add a deployment that the creator did not make, with `add_deployment`.

## The sending canister

The settings can name a **sending canister** (`sender`): one canister through which every deployment sends its mail. It speaks the bridge's interface ([design.md](design.md)). A new deployment gets it as its bridge at its installation, and every other one with its next upgrade. Without one, a new deployment cannot send, and an upgrade leaves the bridge as it is.

- It sees all outgoing mail of the deployments that use it, so it takes the approvals and the wait of `settings`, as every change of the settings does.
- It is for all deployments or none. Each upgrade puts it in place of a bridge that a controller set with `admin_set_bridge`, so name none while one of your deployments has to keep its own.
- New settings reach a deployment with its next upgrade only, and one that runs the newest release already waits for the release after it. To move one at once, a controller of it calls `admin_set_bridge`. The manager never does. Where it is the only controller, take the deployment out for a moment, with steps 1 and 3 of [Another web address for a deployment](#another-web-address-for-a-deployment).
- Change it only while no release is on its way, also at the moment the wait of the proposal ends: that is when it takes effect. The next installation reads the settings of that moment, so a mistake would reach the groups that are left without a check of the first ones. After an upgrade that brings another sending canister, send a mail from a deployment of the group before you confirm it: the manager's own checks do not send one. Have a deployment in group 1 for that, and one that did not run the release before, as the manager then only checks it and leaves its bridge as it is. `admin_settings` shows an admin which `bridge` a deployment has.
- An upgrade has to stop the backend, which cannot stop while the sending canister leaves a call of it without an answer. Such an upgrade fails, and pauses the queue. As all deployments share the sending canister, its controller then has to end those calls first. Repair it if that is possible. To uninstall its code ends the calls too, but it then forgets which mail it sent, and mail that a deployment tries again could go out twice.
- Another sending canister does not cut off the one before. That one still gets the mail whose outcome is open, and can report on what it sent. When it cannot be trusted any more, its controller also has to stop it.
- A deployment that is handed back goes on sending through it. Its new controllers set a bridge of their own with `admin_set_bridge`.
- Taking it out of the settings changes no bridge: the deployments keep sending through it until a controller sets another one.
- Going back to a snapshot brings back the bridge of that time.

## The payer

The settings can name a **payer** (`payer`): one canister that tops every deployment up and reports that to its backend at least once a day, with `add_cycles` ([design.md](design.md)). They can also name the canister that then gets most of the cycles that come to a backend in another way (`excess_to`). A new deployment gets both at its installation, and every other one with its next upgrade.

- **A controller of itself.** The IC tells what a canister has used only to its controllers. So with a payer in the settings, an upgrade has one more step (`own`) after the last look at all parts: a backend that only the manager controls becomes a controller of itself. For a new deployment that is after its setup, so another attempt still finds the manager alone. When it fails five times, the upgrade still counts as done, `events` says so, and the next upgrade tries again. Until then the backend counts nothing, and says so to the payer.
- **Where people control a backend too**, the manager leaves its controllers alone. They add it with `icp canister settings update <backend> --add-controller <backend>`.
- **Begin without `excess_to`.** The reports then only tell what came in another way, and take nothing. Look at them for some days before you name the canister.
- New settings reach a deployment with its next upgrade only. To change one at once, a controller of it calls `set_payer`.
- **Another payer** goes on from the total that the one before reported to each deployment, as a backend refuses a lower one. So take these totals over first: the reply to a report has them.
- Taking either out of the settings changes no deployment. To end it, a controller calls `set_payer` without them, or name another canister and wait for the next upgrade.
- `hand_back` sets all controllers, so the backend is no controller of itself any more, and counts nothing. It still has the payer: its new controllers end that with `set_payer '(record { payer = null; excess_to = null })'`, or add the backend to its controllers and go on. When the manager gets the deployment back while they still control it, they do the latter too.
- It takes the approvals and the wait of `settings`. As with the sending canister, change it only while no release is on its way.

## What others can read

Approvers and operators read everything. For everyone else, `deployments` is refused, `status` leaves out the deployments of groups 1 and 2, `upgrades` leaves out the canisters and their snapshots, and every text has `(hidden)` in place of an id, a domain or a mail address. The hash of a proposal with such a text is left out too. `deployment` still replies to whoever names one of its canisters. The approvers, the operators, the creator, the sending canister, the payer and the canister that gets the excess are public, and so is what they decided.

This keeps the list off the manager's own pages. It is no secrecy: the canisters that a manager controls can be found on the IC in other ways, as public dashboards do.

## Another web address for a deployment

A new deployment gets `mail.` and its mail domain as the one address for its webmail, and the manager has no method that changes it. When it has to change, take the deployment out for a moment. Do so at once when a customer gives up a domain: whoever buys it could show a page at the old address that people still sign in to, and act as them. A sign-in lasts up to 7 days in the browser, so the customer keeps the domain for 7 days after the change.

1. Approve a `hand_back` to a controller of your own, and wait until its job is done.
2. As that controller, change what has to change. Everyone keeps their identity and their mailbox, as these come from the webmail's own id.
   - **The mail domain stays**: give the webmail its new address with `set_domains` ([webmail-canister.md](webmail-canister.md)). Leave the backend and the domain canister as they are.
   - **A new mail domain**: do the same, give the backend a bridge on that domain with `admin_set_bridge`, if it sends mail through one of its own, and then the domain with `admin_set_domain`. Reinstall the domain canister with the `webmail.wasm` of the release it runs, and the new domain and website. It holds no mail, and nothing else changes its domain.
   - **The domain is given up, and no new one follows**: empty the webmail's list with `set_domains '(vec {})'`, stop the domain canister, and leave it out in step 3. Clear the backend's domain with `admin_set_domain '("")'`, point its bridge, if it has one, at nothing with `admin_set_bridge '(principal "aaaaa-aa")'`, as it goes on sending through the old one, and remove the domain's MX records. Where the settings name a sending canister, the next upgrade makes that the bridge again.
3. Make the manager a controller again of all parts that stay, approve `add_deployment` with those, and then remove your own controller.
4. Do not `restore` an upgrade from before: that brings the old address back.

## Setting it up

1. Install the manager with your settings. Give it a freezing threshold of 180 days (`icp canister settings update`), so that it cannot run out of cycles halfway through an upgrade, and enough cycles.
2. Add the manager as a controller of all parts of a deployment, and propose `add_deployment`.
3. Upload and approve the release that the deployment runs, then the new one.
4. Start with a deployment of your own. Keep a controller of your own next to the manager until you trust it: `hand_back` replaces all the controllers of all parts of a deployment, the manager included, the backend's last. It also gives the deployment its own freezing threshold back, unless it lacks the cycles for that while its snapshots are there: `events` then says so. A webmail or domain canister that the manager no longer controlled is left out, and the job's note says which. A deployment that the manager upgraded no longer asks for new releases itself (`managed`): its new controllers turn that on again with `managed = opt false` in the argument of their next upgrade.
5. Then name the groups in the settings.

Upgrade the manager itself only when `status` says `idle = true`, and stop it first: it then waits for the answers to its calls. While it runs, it refuses an upgrade as long as one of its calls is open, and it calls itself each minute.

It looks for work each minute, on a timer, and at once after an approval, a confirmed check, `try_again` or `wake`. Each time is a call to itself, so a trap does not stop the timer. After a trap in the middle of a step, the manager waits up to 8 minutes, in case the step still runs, and then goes on.

## Its data

Everything is in one SQLite file in stable memory, which survives the manager's own upgrades. An approver downloads it with `backup`, in pieces; a copy opens in any SQLite tool. `events` is the log of what was proposed, approved, canceled and done. The database refuses to change or delete an event.

## The creator

`creator/` is the canister that the settings name as creator. It makes the empty canisters, with the manager as their only controller, and asks for the deployment with `set_up`. It never controls one of them, and it holds only the cycles for new deployments, so whoever takes it over gets those cycles and can make empty deployments, and reaches no mail.

- Its installation names the manager, for good. It has to be on the subnet where the new deployments go. `change_settings`, for its controllers, sets the operators and how many new orders it takes in 24 hours, 0 for none.
- A controller or an operator lets a person order with `allow`, and says how many deployments in all. Orders that failed or were given up count too: allow one more to replace one. A day's limit of 0 stops new orders only. Allowing 0 stops `order` for that person, also for a key that is there already: `my_order` and `new_link` still work for the orders that are there. While the creator is stopped, those that the manager has not accepted yet wait until it is started again. Those that it has accepted go on without the creator. A pause of the manager holds up only those whose setup has not begun, or waits after a call that failed.
- **An order** is a mail domain and a key of 1 to 100 bytes, which the person chooses. The same key again is the same order, so a call without an answer can be made again. The person can be a canister, which orders for others. `my_order` shows the order of a key, and `my_orders` the newest ones:

  | `step`                         | What it means                                                                  | What comes next                      |
  |--------------------------------|--------------------------------------------------------------------------------|--------------------------------------|
  | `backend`, `webmail`, `domain` | That canister is being made. The earlier ones are there, and named             | The next step, or `failed`           |
  | `installing`                   | The manager sets the deployment up                                             | `done` or `failed`                   |
  | `done`                         | It is there, for good. `new_link` lets the first admin in                      | Nothing                              |
  | `failed`                       | It stopped, and people have to look. `note` tells controllers and operators why | `try_again` or `give_up`, by them    |
  | `given_up`                     | Nothing comes of it, ever                                                      | Nothing: it is safe to pay back      |

- **The first admin.** Once the order is `done`, the person makes a random code, 128 bits or more, of letters, digits, `-` and `_`, and calls `new_link` with the key and the code's SHA-256. Whoever first signs in at `https://<webmail id>.icp0.io/#claim=<code>` within an hour becomes the admin. Make the code at the moment that the future admin is there to use it, and give it to nobody else. Another call takes the place of the link before. `false` means that there is no new link: the deployment has had an admin, who adds others, or it has a mailbox, and then a link that is open still works. While the deployment is being upgraded the call is refused: try again after some minutes. An order can have 50 calls a day, those that are refused included.
- **Each new canister's cycles**, on top of what the IC takes for making it: 3 trillion for the backend, and 1.5 trillion for each of the other two. The setup uses less than 0.02 trillion in each. An upgrade wants about 1.2 trillion there, or 1.35 while the snapshot of the last one is kept, and an empty canister uses about 0.1 trillion a month, or 0.16 with that snapshot. So the last two need a top-up within a month, or their deployment is skipped (`make test-canister` prints the table). A backend with a payer that reports to it each day tops them up when they run low ([design.md](design.md)), as far as its own cycles allow: what a new one starts with is not enough for both. For that the manager's settings have to name [a payer](#the-payer), which has to report: without one, somebody else has to top them up. With too few cycles the creator waits, and goes on after a top-up.
- A call that fails is made again, later each time, up to an hour apart. When the creator loses the answer about a canister, as a trap on it would, the order becomes `failed`, and a canister with those cycles may be left under the manager: it never makes one twice by itself.
- It asks the manager until that says `done`, `failed` or `cancelled`, also when the manager refuses for now, as at its own limit for a day.
- **`try_again`**, for controllers and operators, goes on with a `failed` order where it stopped, in the canisters that it has. Only a canister whose answer was lost is made anew.
- **`give_up`**, for controllers and operators, ends an order for good. It takes a `failed` one, and one that waits because the creator has too few cycles or the manager refuses it. It is refused while a call is out or the manager may have begun, so that no deployment can come of an order that was given up. Its canisters stay with the manager: see `hand_back` under [A new deployment](#a-new-deployment).
- Whoever orders sees only their own orders, without what went wrong. Controllers and operators see all of them, with it. Everyone else sees only `status`, which names no order. That a mail domain is somebody's is not checked here: mail goes to the deployment that the domain's DNS records name.

## Build and test

`make build-managers` builds `build/manager.wasm` and `build/creator.wasm`, after `make build-all`. Each release carries both, with their hashes, from the same reproducible build as the other wasms. The rules' tests are in `test/canister/test_manager.py`. Those of the upgrades and the restores, in `test_manager_upgrades.py`, `test_manager_restores.py`, `test_manager_rollout.py`, `test_manager_passed.py` and `test_manager_parts.py` next to it, make every step fail once, and need `make build-managers-test`, the last one also `make build-webmail`. Those of new deployments, in `test_manager_setups.py`, run the real backend and webmail. `test_creator.py` goes with the creator from an order to the first mail in the new mailbox.
