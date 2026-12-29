# Upgrading a deployment

This guide is for the administrator of a deployment set up with the [setup guide](setup-guide.md). It takes the deployment from the release it runs to a newer one. The webmail and the backend carry the same release number, and an upgrade always deploys both, so that they match. You may skip releases: every upgrade from one 1.x release to a later one keeps all mail, with no reinstall.

An upgrade stops the backend for a few minutes. Mail sent to you meanwhile is not lost: the sender's mail server tries again later. The webmail does not work until the backend runs again.

The webmail says when to use this guide. Its backend asks GitHub once a day for the newest release, and while the webmail or the backend is older, the foot of the navigation shows "Upgrade available" to everyone who reads mail there, with links for an administrator. It goes away once both are upgraded.

Run every command in the deployment's folder, as the `icp` identity that controls the canisters. If that is not your default identity, add `--identity <name>` to each `icp` command but `icp build`. You need the tools of the setup guide's ["Before you start"](setup-guide.md#before-you-start).

## 1. See what runs

- **The webmail**: sign in and open the menu under your account. Its last line above Sign out names the release, such as "Webmail v1.2.0".
- **The backend**: this prints its module hash, the sha256 of the wasm it runs.

  ```bash
  icp canister status email-canister --environment ic
  ```

The title of each [release](https://github.com/onicai/email-canister/releases) names its wasm's sha256, so a hash leads you to its release. Up to v1.2.4, releases that left the backend unchanged have the same one. If the two come from different releases, count from the older one below.

## 2. Read the upgrade notes

Read "Upgrade notes" and "Known issues" of every release after the one you run, up to the one you upgrade to. They are on the [releases page](https://github.com/onicai/email-canister/releases), and in `docs/release-notes/` of each release's zip. They say:

- whether the bridge or the domain canister changed. When you skip releases, one has changed if any of them changed it;
- anything to do before or after that release's upgrade, also when you skip it;
- how to roll back.

Where the notes and this guide differ, follow the notes.

A deployment on a release before v1.0.0 follows [v1.0.0's upgrade notes](https://github.com/onicai/email-canister/blob/v1.0.0/docs/release-notes/v1.0.0.md#upgrade-notes) first.

## 3. Vendor the release

Commit the deployment as it is, so that its pin and settings are easy to return to:

```bash
git status
git add -A
git commit -m "Before the upgrade"
```

When there is nothing to commit, the last command says so, and you go on.

Download `email-canister_vX.Y.Z.zip` from the [releases page](https://github.com/onicai/email-canister/releases) into the folder, and put it in the place of the vendored one:

```bash
rm -rf vendor/email-canister
unzip -q email-canister_vX.Y.Z.zip -d vendor
mv vendor/email-canister_vX.Y.Z vendor/email-canister
sha256sum vendor/email-canister/build/email-canister.wasm
```

The last command prints the sha256 that the release's title names. If it prints another, download the zip again. Then set it as the backend's `sha256` in `icp.yaml`: this is the pin.

Only when your webmail is [the webmail as one wasm](webmail-canister.md), check and pin that too:

```bash
sha256sum vendor/email-canister/build/webmail.wasm
```

It prints the sha256 of `webmail.wasm` that the upgrade notes name. Set it as the webmail's `sha256` in `icp.yaml`. Releases before v1.3.0rc1 have no such file.

## 4. Upgrade the backend

Run these commands, each only once the one before it succeeded:

```bash
icp build email-canister --environment ic
icp canister stop email-canister --environment ic
icp canister snapshot create email-canister --environment ic
icp canister install email-canister --mode upgrade --environment ic
icp canister start email-canister --environment ic
```

**If the stop, the snapshot or the install fails, run the last command before you look for the cause.** Until the backend is started again, it takes no mail.

- `icp build` checks the vendored wasm against the pin, and `icp canister install` installs what the last build made. Without this build it puts the previous release's wasm back and still reports success, or it fails while the canister is stopped.
- The backend is stopped because a snapshot is only safe to restore when no call is in flight, and the upgrade needs it stopped too.
- The snapshot is the way back when an upgrade goes wrong. Note the id it prints.

Then see that the module hash is the new pin:

```bash
icp canister status email-canister --environment ic
```

If it is another, check the vendored wasm and the pin, and run the commands again from `icp build`. That makes a second snapshot: the first is the one to go back to, and step 8 deletes both.

### Tell the backend its webmail

Only for [the webmail as one wasm](webmail-canister.md), and only once: later upgrades keep it. The backend then checks the deployment's names and DNS records, which the Admin page shows, and admins can change the look if the webmail was installed with `--mail-domain`. Give the ids with an upgrade, in place of the install command above:

```bash
icp canister install email-canister --mode upgrade --environment ic --args '(record { hold_seconds = 0 : nat64; webmail = opt principal "<webmail id>"; domain_canister = opt principal "<domain canister id>" })'
```

- Leave out `domain_canister` when the bare domain is not on a canister of this deployment. A `webmail` without it means that there is none, also when an earlier upgrade named one.
- **Check both ids.** The check registers a name whose DNS records are right for the canister you name here, or moves it there. It runs when an admin presses "Check again", and by itself when one first opens the Admin page after an upgrade.
- When you [move the webmail over](webmail-canister.md#move-from-an-asset-canister) from an asset canister, do that right after this upgrade.

## 5. Deploy the webmail

Go on with this at once, as a webmail and a backend of different releases may not work together. Use the options you set it up with, including `--brand` and each `--custom-domain` if you have them:

```bash
node vendor/email-canister/webmail/brand.mjs \
  --dist vendor/email-canister/webmail/dist --out build/webmail \
  --backend <backend id> --origin https://<webmail id>.icp0.io --network ic
icp deploy webmail --environment ic
```

When yours is [the webmail as one wasm](webmail-canister.md#change-it), upgrade it as that page says instead.

**Never change `--origin`**: every user would get a new principal and lose their mailbox. These print the two ids:

```bash
icp canister status email-canister --id-only --environment ic
icp canister status webmail --id-only --environment ic
```

## 6. Update the bridge and the domain canister

Skip this unless the upgrade notes say that one of them changed.

- **The bridge**: copy the files in `vendor/email-canister/bridge/` into your Caffeine app again, as the `README.md` there describes, and keep your `relayCaller` in `lib/relay.mo`. Then push the app's code, import it again into the same Caffeine project, check the draft and choose Go live. A new project would get a new bridge.
- **The domain canister**: run the `node` and `icp deploy domain` commands of the setup guide's [step 6](setup-guide.md#6-serve-the-bare-domain) again, with the options you used before.

## 7. Check it

```bash
vendor/email-canister/scripts/check.sh --backend <backend id> --domain example.com \
  --wasm-sha256 <the pin>
```

It does not look at the webmail. Reload that in your browser, sign in, and see that the menu under your account names the new release, and that "Upgrade available" is gone. Then send a message to yourself from another mail account, and answer it.

Commit the deployment, so that the repository says what runs:

```bash
git add -A
git commit -m "Upgrade to vX.Y.Z"
```

## 8. Delete the snapshot

A snapshot costs cycles for as long as it is kept. Once you are sure of the upgrade, delete each one you made for it, at the latest after a week. The first command prints their ids:

```bash
icp canister snapshot list email-canister --environment ic
icp canister snapshot delete email-canister <snapshot id> --environment ic
```

A deleted snapshot cannot be brought back.

## Rolling back

Read "Rolling back" in the upgrade notes first: it says which of these ways works for that release.

**When only the webmail is wrong**, vendor the earlier release as in step 3 and deploy its webmail as in step 5. Leave the new pin of the backend in `icp.yaml`, and vendor the new release again before you next build the backend. This is for a short while, until a release with the fix: the two no longer match, and "Upgrade available" shows again.

**When the backend is wrong**, restoring the snapshot takes it back to the moment before the upgrade. **That undoes everything since then, mail received included.** Stop the backend, restore, and start it again:

```bash
icp canister stop email-canister --environment ic
icp canister snapshot restore email-canister <snapshot id> --environment ic
icp canister start email-canister --environment ic
```

Then vendor the earlier release as in step 3, with its pin, and run `icp build email-canister --environment ic`, so that a later install does not put the newer wasm back. Deploy its webmail as in step 5.

**No snapshot holds a name's registration** with the IC's custom-domain service. If a name was registered, or moved to another canister, since the snapshot, restoring does not undo that. So check each name after a restore: `curl -sS https://icp0.io/custom-domains/v1/<name>` prints the `canister_id` that should answer there.
