# Setting up a domain from a release

A deployment is a small repository of its own. It vendors one email-canister release, and holds only what belongs to that domain: canister ids, the sign-in origin and, if wanted, a brand.

```
my-domain-mail/
  vendor/email-canister/   the unzipped release (build/ and *.wasm kept out of git)
  brand/brand.json         optional, see webmail/README.md in the release
  icp.yaml
  build/webmail/           written by brand.mjs, not committed
  build/domain/            written by domain.mjs, only for a brought-in domain (step 6)
  .icp/data/mappings/      the canister ids, committed
```

Run every command of this guide in that folder, unless it says otherwise. `example.com` stands for your domain in all of them.

To see it work before you spend anything, [try it on your own computer first](#trying-it-locally-optional).

## How the pieces fit

Each name of the domain is served by one piece:

| Name               | Served by                                                                              | Why                                                                                     |
|--------------------|----------------------------------------------------------------------------------------|-----------------------------------------------------------------------------------------|
| `example.com`      | the domain canister (step 6), or the Caffeine app for a domain bought through Caffeine | the SMTP gateway reads `/.well-known/ic-smtp-canister-id` there to find your backend    |
| `www.example.com`  | the Caffeine app (step 5), for a domain registered elsewhere                           | it is your website, and its backend, the bridge, sends your mail                        |
| `mail.example.com` | the webmail (step 9, optional)                                                         | an easy address for the webmail, which always answers on `https://<webmail id>.icp0.io` |

Caffeine sends mail from the domain its app is connected to. For a domain registered elsewhere it connects only `www.<domain>`, so an app that sends must be on `www`, not on another name such as `send.example.com`. To send, a website hosted elsewhere on `www` today moves into the Caffeine app, whose code is your own (step 5); to only receive, it can stay. For a domain bought through Caffeine, the app serves the bare domain itself, and there is neither a domain canister nor a `www` to connect.

Mail for the domain reaches the backend only once its MX records name the gateway, which is the last required step (8). Until then, any mail service the domain has keeps working.

## Before you start

You need:

- **The tools**: the [`icp` command line](https://cli.internetcomputer.org/), Node.js 20 or later, `git`, `unzip` and, for the checks, `curl`, `dig` and `sha256sum` (`shasum -a 256` on an older Mac). No compiler.
- **A domain** whose DNS records you can change, MX records included. One bought through Caffeine will do.
- **A Caffeine app on that domain, to send mail.** Receiving works without one, and you can add it later, unless you bought the domain through Caffeine: step 6 then needs the app from the start. The app runs your own code on `www.<domain>`, or on the bare domain when you bought it through Caffeine, and sends email, so it needs a plan that hosts live apps: see the comparison of plans on [Caffeine's pricing page](https://caffeine.ai/pricing).
- **An identity** for `icp`, which then controls the canisters. Without one, `icp` uses `anonymous`, which cannot deploy:

  ```bash
  icp identity new my-domain-mail
  icp identity default my-domain-mail
  ```

  The first command prints a seed phrase. Keep it somewhere safe and offline: without this identity you cannot upgrade or repair the canisters, and whoever has the phrase can take them over, with all mail. The second makes it the identity of every `icp` command on this computer. To keep another default, add `--identity my-domain-mail` to each `icp` command instead, all but `icp build`.
- **Cycles**, which pay for the canisters: about 4T for the backend and the webmail, and 1T more for the domain canister, if you need it (step 6). `icp` puts 2T into each canister it creates unless `--cycles` says otherwise, and the IC takes 0.5T of that as its [creation fee](https://docs.internetcomputer.org/references/cycle-costs/). 6T covers all three, with some left to top up. Buy them with a card:

  ```bash
  icp cycles buy --cycles 6t --network ic
  icp cycles balance --network ic
  ```

  If you hold ICP, send some to the account that `icp identity account-id` prints, and run `icp cycles mint --cycles 6t --network ic` in place of the first command.

## 1. Vendor a release

Create the folder, and keep in git only what the deployment cannot make again:

```bash
mkdir my-domain-mail
cd my-domain-mail
git init
printf '%s\n' build/ '*.wasm' '*.zip' .icp/cache/ > .gitignore
```

Download `email-canister_vX.Y.Z.zip` from the [release page](https://github.com/onicai/email-canister/releases) into it. The zip holds one folder, `email-canister_vX.Y.Z/`; unpack that folder as `vendor/email-canister`, then check the wasm against the hash in the release title:

```bash
rm -rf vendor/email-canister
mkdir -p vendor
unzip -q email-canister_vX.Y.Z.zip -d vendor
mv vendor/email-canister_vX.Y.Z vendor/email-canister
sha256sum vendor/email-canister/build/email-canister.wasm
cat vendor/email-canister/build/email-canister.wasm.sha256
```

To check it independently, clone the email-canister repository elsewhere, check out the release's tag, run `make docker-build-base docker-build` there, which needs Docker, and compare `out/email-canister.wasm.sha256`.

## 2. Declare the canisters

Create `icp.yaml` as below. It installs the release's wasm as it is, pinned to its hash, which the last command of step 1 printed, and serves the configured webmail from `build/webmail`:

```yaml
canisters:
  - name: email-canister
    recipe:
      type: '@dfinity/prebuilt@v2.0.0'
      configuration:
        path: vendor/email-canister/build/email-canister.wasm
        sha256: <the release's wasm sha256>

  - name: webmail
    recipe:
      type: '@dfinity/asset-canister@v2.3.0'
      configuration:
        version: 0.30.2
        dir: build/webmail
```

Create both canisters on the IC, once (a domain registered elsewhere adds a third in step 6). `icp` picks an application subnet; do not move the backend to a Cloud Engine subnet, where [sending is untested and would probably fail](design.md#known-limits).

```bash
icp canister create email-canister --environment ic
icp canister create webmail --environment ic
icp canister status email-canister --id-only --environment ic
icp canister status webmail --id-only --environment ic
```

The third command prints the `<backend id>` and the last one the `<webmail id>`. Note them down: the later steps ask for them.

Commit `.icp/data/mappings/` so every later deploy reaches the same ones. The webmail's URL, `https://<webmail id>.icp0.io`, becomes the sign-in origin. Fix it before anyone signs in: Internet Identity gives each user a different principal per origin, so changing it later locks every user out of their mailbox.

## 3. Deploy the backend

```bash
icp deploy email-canister --environment ic
```

### Upgrading

Skip this on a first install: go on with step 4.

To upgrade later, read the upgrade notes of every release since the one you run, and commit the deployment as it is, so that its pin and settings are easy to return to. Then vendor the new release as in step 1. Update the pin. When the new wasm's sha256 is the module hash the backend runs, which `icp canister status email-canister --environment ic` prints, the backend did not change: skip these commands and go on with the webmail, below. Otherwise run them, each only once the one before it succeeded:

```bash
icp build email-canister --environment ic
icp canister stop email-canister --environment ic
icp canister snapshot create email-canister --environment ic
icp canister install email-canister --mode upgrade --environment ic
icp canister start email-canister --environment ic
```

- `icp build` checks the vendored wasm against the pin. `icp canister install` installs what the last build made: without this build it puts the previous release's wasm back and still reports success, or it fails while the canister is stopped.
- The canister is stopped because a snapshot is only safe to restore when no call is in flight, and the upgrade needs it stopped too. If the stop, the snapshot or the install fails, start it again with the last command before looking for the cause: until then it takes no mail.

Before you go on, see that `icp canister status email-canister --environment ic` prints the new wasm's sha256 as the module hash. If it prints another, check the vendored wasm and the pin, and run the commands again from `icp build`. That makes a second snapshot: note the id of the first, which is the one to go back to, and delete both at the end.

Deploy the webmail again too, with both commands of step 4 and the same options as before: until then it stays at the earlier release. When the upgrade notes say that the bridge changed, update it as step 5 does.

Then run `check.sh` with the new release's wasm sha256, as step 8 does, also when you skipped the commands above. It does not look at the webmail: reload that in your browser, sign in, and see that the menu under your account names the new release.

If anything is wrong, read "Rolling back" in the upgrade notes before you restore a snapshot: restoring undoes everything since it was made, mail received included, and when only the webmail changed, vendoring and pinning the earlier release again and deploying its webmail is enough. To restore, stop the canister, restore the snapshot and start the canister again. Then put the earlier release's pin back, vendor that release, run `icp build email-canister --environment ic`, and deploy its webmail.

Once the upgrade is good, delete each snapshot you made for it, as a snapshot costs cycles as long as it is kept. The first command prints their ids:

```bash
icp canister snapshot list email-canister --environment ic
icp canister snapshot delete email-canister <snapshot id> --environment ic
```

## 4. Configure and deploy the webmail

```bash
node vendor/email-canister/webmail/brand.mjs \
  --dist vendor/email-canister/webmail/dist --out build/webmail \
  --backend <backend id> --origin https://<webmail id>.icp0.io --network ic
icp deploy webmail --environment ic
```

Without a brand of your own, the webmail has its default look: the email-canister logo and icons, in the onicai brand's colours, with "email-canister" in the browser tab and "Mail" on the sign-in page. To show your own name, logo and colours instead, put a `brand.json` and your files in a `brand/` folder, as `vendor/email-canister/webmail/README.md` describes, and add `--brand brand` to the `node` command. To replace only the logo, start from a copy of `vendor/email-canister/webmail/default-brand/` and follow that README's steps, which include deleting the copy's `manifest.json`. The script writes the settings into `index.html` and writes `.well-known/ic-smtp-canister-id`, which names the backend. To have the webmail also answer on an address of your own, such as `mail.example.com`, see step 9.

## 5. Set up the sending side

Skip this step if you only want to receive mail for now. With a domain bought through Caffeine you still need the app itself, for step 6.

Sending goes through a Caffeine app on `www.<domain>`, or on the bare domain for a domain bought through Caffeine, with email sending enabled. Its code is yours: keep it in a git repository, and let Caffeine only build and host it. Never let Caffeine's AI change it, as it can rewrite the backend and drop the bridge.

1. Add the files in `vendor/email-canister/bridge/` to the app's Motoko backend as the `README.md` there describes, with the relay caller set to your `<backend id>`. Push the app's code to GitHub.
2. In Caffeine, create a project by importing it from GitHub: the repository as `owner/repo`, and the git ref left empty, so that Caffeine takes the default branch. Caffeine's GitHub App needs access to the repository. Wait for the draft to build, check it, and choose Go live.
3. For a domain registered elsewhere, connect `www.<domain>` to the app in its domain settings. Caffeine lists two DNS records: a CNAME for `www` to `www.<domain>.icp1.io`, and one for `_acme-challenge.www`. Add them at the registrar, after removing any other record on `www` and any older `_acme-challenge.www`. If an MX record names `www.<domain>` itself, give that mail host a name of its own and point the MX record at it first, waiting out the MX record's TTL, or the domain's mail goes to the app. For a domain bought through Caffeine, connect the domain to this project instead, moving it from any project that has it now. Leave out the redirect from the bare domain that Caffeine suggests for a domain registered elsewhere: step 6 serves the bare domain, which the gateway needs.
4. The same page lists the records for sending: three DKIM CNAMEs under `_domainkey`, an SPF TXT record on the bare domain, and a DMARC TXT record on `_dmarc`. A domain has at most one SPF record: if it has one already, replace it rather than add a second, and keep in it the senders the domain still uses. The DMARC record sends its reports to an address of the domain, such as `dmarc-reports@`: create that mailbox in step 7. Reports reach it once step 8 points the domain's mail at the gateway.

Copy the long DKIM names with Caffeine's copy buttons. Caffeine marks each record found once the registrar serves it: see "DNS changes" below.

The app's own backend is the bridge, whose id step 7 asks for. The app's website names it, as `backend_canister_id`:

```bash
curl -sS https://www.example.com/env.json
```

For a domain bought through Caffeine, leave out `www.`. A website change later takes the same way: push it to the repository, import again into the same project, check the draft and choose Go live. A new project would get a new backend canister, and so a new bridge: if `backend_canister_id` ever changes, run `configure.sh` with the new id as `--bridge` (step 7): the backend sends only through the bridge it is told.

Never choose "take the live app offline" in Caffeine: it deletes the app's canisters, and the next Go live creates new ones, so the bridge gets a new `backend_canister_id`. Run `configure.sh` with it as `--bridge` (step 7) before mail can go out again. Caffeine moves the `www` registration to the new website canister itself, and the DNS records stay as they are. For a domain bought through Caffeine, check that the bare domain serves your `<backend id>` again with the `curl` command of step 6, or mail stops coming in.

If sending fails with "Emails are not enabled for this project", although Caffeine marks every sending record found, Caffeine has not enabled email for the project. Publishing again did not help when this happened; moving the Caffeine account to a higher plan (Studio) did. Ask Caffeine's support if it persists. Such a message shows as not sent, or, when the service answered with a server error, as unknown after the bridge has kept trying for 8 minutes. The Sent view shows the error of a message not sent; for one shown as unknown it shows only the warning, without the error. Once sending works, send the message again with Send again in the Sent view.

Caffeine's email service adds an open-tracking pixel to every message it sends, which reports to the service when a recipient's mail program loads it. That is the service's setting, and a deployment cannot turn it off. Tell your users, if it matters to them.

## 6. Serve the bare domain

The SMTP gateway reads `https://<domain>/.well-known/ic-smtp-canister-id` from the bare domain itself, so the bare domain must serve it with your backend's id, whether you send mail or not.

For a domain bought through Caffeine, the Caffeine app serves the bare domain, so this guide needs an app there even if you only want to receive mail. Add that file to the app's site in its repository, holding your `<backend id>` and nothing else, so that every import brings it along, and skip the rest of this step once `curl -sS https://example.com/.well-known/ic-smtp-canister-id` prints it.

For any other domain, with or without a Caffeine app, the domain canister of this step serves it. Caffeine connects only `www.<domain>` for a domain registered elsewhere: it sets up `www` with a CNAME, which a bare domain cannot hold, and it rewrites its site's `/.well-known/ic-domains` at every deploy to list only `www.<domain>`. The bare domain then answers nowhere, and the gateway cannot find your backend.

From then on the bare domain shows no website of its own. If it has one today, move that to another host first, as the records below take the bare domain away from it. That host can be `www.<domain>` when no Caffeine app uses it. If `www.<domain>` is a CNAME to the bare domain, give it a record of its own first, or it moves along.

The domain canister is a small asset canister you control. On the bare domain it serves the backend's id for the gateway, lists the domain for the IC's custom-domain service, and sends browsers to `https://www.<domain>`, keeping the path, query and fragment; a browser without JavaScript goes to the website's home page.

Declare it in `icp.yaml`, next to the webmail:

```yaml
  - name: domain
    recipe:
      type: '@dfinity/asset-canister@v2.3.0'
      configuration:
        version: 0.30.2
        dir: build/domain
```

Create it on the IC, and commit the mapping. 1T cycles is enough: the creation fee takes half of it. Then write and deploy it:

```bash
icp canister create domain --cycles 1t --environment ic
icp canister status domain --id-only --environment ic
node vendor/email-canister/domain/domain.mjs --out build/domain \
  --backend <backend id> --domain example.com
icp deploy domain --environment ic
```

The `status` command prints the domain canister's id, for the DNS records below. If your website is not at `https://www.<domain>`, add its address to the `node` command, such as `--redirect https://shop.example.com`. With no website, `--redirect https://<webmail id>.icp0.io` sends visitors to the webmail.

First, if an MX record names the bare domain itself, such as `10 example.com`, give that mail host a name of its own, point the MX record at that name, and wait out the MX record's TTL: once the records below are set, mail that goes to that host stops at the IC.

At the domain's registrar, set these records for the bare domain:

| Record                        | Type          | Value                                                                           |
|-------------------------------|---------------|---------------------------------------------------------------------------------|
| `example.com`                 | ALIAS / ANAME | `icp1.io`, where the registrar offers it                                        |
| `example.com`                 | A and AAAA    | otherwise the addresses of `dig +short A icp1.io` and `dig +short AAAA icp1.io` |
| `_canister-id.example.com`    | TXT           | the domain canister's id                                                        |
| `_acme-challenge.example.com` | CNAME         | `_acme-challenge.example.com.icp2.io`                                           |

Remove older A, AAAA and `_canister-id` records on the bare domain, and an older `_acme-challenge` record, such as one the registrar's own certificate service left: with two, the IC cannot get a certificate, although the validation below still succeeds. Leave `www`, which Caffeine or your website uses, and the MX records, which step 8 changes, as they are, apart from the move above. Plain A and AAAA records hold `icp1.io`'s addresses of today, so check them again if `icp1.io` moves.

Then register the domain with the IC's custom-domain service:

```bash
curl -sS https://icp0.io/custom-domains/v1/example.com/validate     # must report success
curl -sS -X POST https://icp0.io/custom-domains/v1/example.com
curl -sS https://icp0.io/custom-domains/v1/example.com              # repeat until "registered"
```

Once it is registered, `https://example.com/.well-known/ic-smtp-canister-id` answers with your backend's id.

## 7. Configure the backend

### The domain and the bridge

```bash
vendor/email-canister/scripts/configure.sh --backend <backend id> --domain example.com \
  --bridge <bridge id> --identity my-domain-mail
```

The last call prints the settings as they now are. `<bridge id>` is the `backend_canister_id` of step 5. If you skipped step 5, set the domain alone:

```bash
icp canister call email-canister admin_set_domain '("example.com")' --environment ic
```

It prints `()`. The webmail then receives as usual, and refuses to send. When you want to send, do step 5 and then run the `configure.sh` command above. If the app is then also your website and step 6 redirects the bare domain elsewhere, run its `node` command again without `--redirect`, and deploy the domain canister again.

### Make yourself the administrator

The webmail shows its Admin page to admins: the backend's controllers, and whoever has the admin role. Your `icp` identity is a controller, but the webmail knows you by your Internet Identity, which is another principal, so give that one the role:

1. Open `https://<webmail id>.icp0.io` and sign in with the Internet Identity you will administer with, a new one if need be. The page "Not activated yet" shows your ID and a button that copies it.
2. Make that ID an admin, as your `icp` identity:

   ```bash
   icp canister call email-canister admin_add_admin '(principal "<your ID>")' --environment ic
   ```

3. Reload the webmail. The Admin page opens.

This Internet Identity can now add anyone to any mailbox, itself included, and delete mailboxes with their mail. It cannot choose the bridge that sends the mail, which sees all that is sent, nor replace or delete the canister: only a controller can, as your `icp` identity is. Guard it as well: set up a second way to sign in to it at [id.ai](https://id.ai), such as a passkey on another device. It is safest used only to administer, as a member of no mailbox, so that the sign-in that opens mail from anyone is not the one that can change every mailbox.

For another admin, have them sign in once and send you their ID. Under People in the Admin page, add them with a name if they are not listed, and use Make admin on their row. Any admin can do this, and can take the role away again, also from you. Your `icp` identity stays an admin whatever happens there, so it can always give the role back with the command above.

A backend set up with release 1.0.0, which had no admin role, has your Internet Identity as a controller instead. That still works. To give it the role in its place, once the upgrade is confirmed and its snapshot deleted, run the command above, and then `icp canister settings update email-canister --remove-controller <your ID> --environment ic`. Never remove your `icp` identity, which you need for every upgrade.

### Create the mailboxes

Each mailbox is created with its first member, by the ID that person's "Not activated yet" page shows. The Admin page calls it their User ID. For your own mailbox:

1. Sign out of the webmail, in the account menu at the bottom of the navigation, and sign in with a second Internet Identity, the one you will read mail with. Internet Identity offers the identity used last: switch to the other one, or add it, instead of continuing. Give the two names you can tell apart.
2. Copy the ID its "Not activated yet" page shows, and sign out.
3. Sign in as the administrator again, and create the mailbox in the Admin page, under New mailbox: the part of the address before the @, and as its first member "Someone else, by User ID…", with that ID.
4. Sign in with the second Internet Identity: the mailbox opens.

Everyone else signs in once and sends you the ID their page shows. The ID belongs to this webmail's sign-in origin: someone who reads mail on another deployment has another ID here, so ask for the one this webmail shows. Add more members to a mailbox to share it, by name once they are under People; "How people get their mail" in the Admin page walks through both.

**A new mailbox does not keep mail for ever.** Inbox mail moves to Trash after 30 days, and is deleted after 30 more. Sent and Spam mail is deleted after 30 days. Any member can change this for the mailbox at any time, under Retention in the webmail: each box keeps mail for a number of days, or for ever. Set it before real mail arrives, as deleted mail cannot be brought back. A member can also keep a single Inbox or Sent message for ever.

### Meeting rooms (optional)

Under Meeting rooms in the Admin page, add the OpenChat groups and community channels that every member of every mailbox can pick as an event's video meeting, such as a team's private channel; members cannot change them. Paste each room's link whole, as Copy url in the chat's ⋮ menu or a group's or channel's invite link gives it; the webmail drops an invite link's ref, the inviter's user id. A room is members only by default: only an invite link that carries a code offers Give guests the invite code, and once that is ticked anyone an invitation reaches can join, also someone it is passed on to. Use private groups and channels, as a public one allows only broadcast calls. Each member can add their mailbox's own rooms and their OpenChat user id in the calendar, under Meeting rooms. A new event starts with no video meeting, until a member picks what the mailbox's new events start with there: one of the rooms, or each member's direct chat.

## 8. Point the domain's mail at the gateway

Do this last: from then on, mail for the domain arrives in the canister. If the domain has its mail elsewhere today, export the old mail first.

The gateway is [DFINITY's SMTP gateway](https://github.com/dfinity/ic-smtp-gateway-protocol), and all mail you receive depends on it. DFINITY labels it a proof of concept, and it comes with no service level agreement. Its documentation asks two things of a domain: that it is registered with the IC's custom-domain service, as step 6 or Caffeine did, and that its MX records name the gateway's hosts. This command prints those hosts, each after its priority:

```bash
dig +short MX boundary.dfinity.network
```

Where you manage the domain's DNS records, give the bare domain one MX record for each line, and remove every other MX record it has. Do not use `boundary.dfinity.network` itself as a record: it takes no mail.

Then check the whole deployment:

```bash
vendor/email-canister/scripts/check.sh --backend <backend id> --domain example.com \
  --wasm-sha256 <the release's wasm sha256>
```

Add `--www` to also check the website on `www.<domain>`. Then send a message to your new address from another mail account.

## 9. Give the webmail a custom domain (optional)

The webmail always answers on `https://<webmail id>.icp0.io`. It can also answer on an address of your own, such as `mail.example.com`, and every user keeps the same principal on both. The principal comes from `--origin`, and Internet Identity accepts a sign-in on another address when the origin lists that address.

Keep `--origin` as it is and add the address to the brand script of step 4, with your `--brand brand` if you have one. Then deploy the webmail again:

```bash
node vendor/email-canister/webmail/brand.mjs \
  --dist vendor/email-canister/webmail/dist --out build/webmail \
  --backend <backend id> --origin https://<webmail id>.icp0.io --network ic \
  --custom-domain mail.example.com
icp deploy webmail --environment ic
```

The script then also writes `.well-known/ic-domains`, which the IC's custom-domain service reads, and `.well-known/ii-alternative-origins`, which Internet Identity reads from the `--origin` address. That is why `--origin` must be the webmail's own `https://<webmail id>.icp0.io`. Repeat `--custom-domain` for up to 10 addresses.

Never set `--origin` to the custom domain: every user would get a new principal and lose their mailbox.

At the domain's registrar:

| Record                             | Type  | Value                                       |
|------------------------------------|-------|---------------------------------------------|
| `mail.example.com`                 | CNAME | `mail.example.com.icp1.io`                  |
| `_canister-id.mail.example.com`    | TXT   | the webmail canister's id                   |
| `_acme-challenge.mail.example.com` | CNAME | `_acme-challenge.mail.example.com.icp2.io`  |

Remove any other record on `mail` first, such as a parking A record, and any older `_acme-challenge.mail`: a name with a CNAME can hold nothing else, and with two challenge records the IC cannot get a certificate. Then register it, as in step 6:

```bash
curl -sS https://icp0.io/custom-domains/v1/mail.example.com/validate     # must report success
curl -sS -X POST https://icp0.io/custom-domains/v1/mail.example.com
curl -sS https://icp0.io/custom-domains/v1/mail.example.com              # repeat until "registered"
```

Once it is registered, sign in on both addresses as the same user: both open the same mailbox.

## DNS changes

A registrar's name servers can take up to an hour to agree on a change, and may answer old and new records in turn meanwhile. Ask each of them, rather than your own resolver, before you register a name or decide that a record is wrong, and after replacing a record, wait out its old TTL as well, as the IC's services may still hold the old answer. `validate` checks only the records it needs, so after registering, see that `https://<name>/` answers with a valid certificate.

```bash
dig +short NS example.com
dig +short @<each name server> TXT _canister-id.example.com
```

Resolvers, a home router among them, keep an old answer for as long as its TTL, often an hour. A browser that still has a parking host's address for `mail.example.com` shows a certificate warning there: do not go past it, as it is not your webmail. Wait for the TTL to run out, and meanwhile sign in on `https://<webmail id>.icp0.io`, which gives the same principal. Clearing the browser's DNS cache does not help when the router holds the old answer.

## Keeping it running

- Keep cycles on the backend topped up. A canister that runs out of cycles is eventually deleted with its mail. `icp canister status email-canister --environment ic` shows its balance, and `icp canister top-up email-canister --amount 1t --environment ic` adds to it.
- Keep cycles on the domain canister too, where you have one: without it the gateway cannot find the backend.
- Keep the domain registered and its MX records in line with the gateway's list.
- Upgrade with each release you want, by its upgrade notes.

## Trying it locally (optional)

The backend and the webmail also run on a network on your own computer, with an Internet Identity of its own. It needs no domain, no Caffeine app and no bought cycles. Mail does not arrive from outside or leave there.

1. Create an identity if you have none, as in "Before you start", and do it before step 3 here: the local network gives cycles to the identities it finds when it starts.
2. Do step 1 of this guide in a folder of its own, such as `mail-try`, and create `icp.yaml` there as in step 2. Add this at its end, so the network has an Internet Identity:

   ```yaml
   networks:
     - name: local
       mode: managed
       ii: true
   ```

3. Start the network and create the canisters. Without `--environment ic`, `icp` uses the local network:

   ```bash
   icp network start -d
   icp canister create email-canister
   icp canister create webmail
   icp canister status email-canister --id-only
   ```

   The last command prints the `<backend id>`.
4. Deploy both. The webmail's settings are for the local network, and name no origin:

   ```bash
   icp deploy email-canister
   node vendor/email-canister/webmail/brand.mjs \
     --dist vendor/email-canister/webmail/dist --out build/webmail \
     --backend <backend id> --network local
   icp deploy webmail
   icp canister call email-canister admin_set_domain '("example.com")'
   ```

5. Open the address that `icp deploy webmail` prints, and follow "Make yourself the administrator" and "Create the mailboxes" of step 7, without `--environment ic`. For a passkey, the local Internet Identity asks for a "seed index": answer with any number at once, and with another number for the second identity.
6. Put a message in the mailbox, here `alice`, as the gateway would:

   ```bash
   icp canister call email-canister smtp_request '(record {
     message_id = opt "try-1"; gateway_flags = null;
     envelope = opt record {
       from = record { user = "friend"; domain = "example.org" };
       to = vec { record { user = "alice"; domain = "example.com" } } };
     message = opt record {
       headers = vec {
         record { name = "From"; value = "A friend <friend@example.org>" };
         record { name = "To"; value = "alice@example.com" };
         record { name = "Subject"; value = "Hello" } };
       body = blob "It works." } })'
   ```

   It prints `(variant { Ok = record {} })`, and the message is in the Inbox a few seconds later.

`icp network stop` ends the network. Delete the folder when you are done: nothing in it belongs to a real install.
