# The webmail as one wasm

A release holds the webmail twice, from the same build:

- **as a folder** that `brand.mjs` completes and an asset canister serves, as in the [setup guide](setup-guide.md);
- **as `build/webmail.wasm`**, one wasm with all its files inside, which this page is about.

Both show users the same webmail. Choose the wasm when others should be able to check what runs, or when one canister should be able to upgrade the webmail as it upgrades the backend.

|                               | Asset canister                                              | `webmail.wasm`                                              |
|-------------------------------|-------------------------------------------------------------|-------------------------------------------------------------|
| What shows which webmail runs | Nothing on the IC itself: a list of files with their hashes | The canister's module hash, the same for every deployment   |
| Who can change its program    | Controllers, and everyone they gave the right to upload     | Controllers, by installing another wasm. There is no upload |
| Who can change its settings   | The same                                                    | Controllers, and the backend if you allow it                |
| An upgrade                    | Copies files                                                | Installs one wasm: it works as a whole, or not at all       |
| Its principals' origin        | What `--origin` says                                        | Always `https://<webmail id>.icp0.io`                       |

## What the settings can change

The settings are the argument of the first installation. An upgrade keeps them. The canister checks each one, and an installation or a change with a wrong one fails as a whole.

| Setting                                                     | Who changes it later                                                      |
|-------------------------------------------------------------|---------------------------------------------------------------------------|
| The backend's id, the network, the mail domain              | Nobody. Only a reinstall sets them again                                  |
| The website of a bare domain                                | A controller, with `set_website`; the backend with a mail domain          |
| The addresses it answers on, up to 10                       | A controller, with `set_domains`                                          |
| The look: names, colors, sizes, fonts, pictures             | A controller, with `set_look`; the backend with a mail domain             |
| The program, the page, the headers, the sign-in's origin    | Nobody. They are in the wasm                                              |

- **An address on the list is as powerful as the webmail itself**: Internet Identity gives a page there the principals of your users. List only addresses of your own.
- **With `--mail-domain example.com` in its settings, the backend may change the look too.** An admin of the backend then changes the names, the main color and the logo in the webmail, on the Admin page, once the backend knows the webmail's id (`webmail` in the argument of its installation or upgrade). Without the option, only controllers do. Only controllers change the addresses.
- **Whoever controls your domain's DNS is as powerful as the webmail.** They can lead an address of the list to a page of their own. Remove addresses that you no longer use, and all of them 7 days before you give up the domain: that is how long a sign-in lasts in the browser.
- The look is data, never a style sheet. A color or size is one value, and can use `rgb()`, `hsl()`, `lab()`, `lch()`, `oklab()`, `oklch()`, `hwb()`, `color()`, `color-mix()`, `calc()`, `min()`, `max()` and `clamp()`. It cannot load anything.
- Its files are pictures (`.svg`, `.png`, `.jpg`, `.jpeg`, `.webp`, `.ico`), fonts (`.woff2`, `.woff`) and their licenses (`.txt`), 1.5 MB together, with names in which the ending is in lower case. A file opened by itself runs no script.
- `info` tells everyone the release, the backend's id and the addresses, and `look` the look. `webmail.did` has all methods.

**Every controller of the canister can replace the webmail**, and with it act as every user who signs in there. That is so for an asset canister too.

## Install it

The canister must be new, or be [moved over](#move-from-an-asset-canister). In `icp.yaml`, pinned to the hash that the release's description names:

```yaml
  - name: webmail
    recipe:
      type: '@dfinity/prebuilt@v2.0.0'
      configuration:
        path: vendor/email-canister/build/webmail.wasm
        sha256: <the release's webmail.wasm sha256>
```

`brand.mjs` writes the settings, from the same options as for the asset canister, without `--dist`, `--out` and `--origin`:

```bash
node vendor/email-canister/webmail/brand.mjs --canister-settings build/webmail-settings.did \
  --backend <backend id> --custom-domain mail.example.com --mail-domain example.com
icp deploy webmail --environment ic --args-file build/webmail-settings.did
```

- Add `--brand brand` for a [brand of your own](setup-guide.md#4-configure-and-deploy-the-webmail).
- Leave out `--mail-domain` when only controllers should change the look. **Decide this now**: only a reinstall adds or removes it later.
- With `--mail-domain`, [tell the backend its webmail](upgrade-guide.md#tell-the-backend-its-webmail) too: until then, the Admin page does not offer the look.

## Change it

- **The look**, with the brand folder of the setup guide's [step 4](setup-guide.md#4-configure-and-deploy-the-webmail):

  ```bash
  node vendor/email-canister/webmail/brand.mjs --canister-look build/webmail-look.did --brand brand
  icp canister call webmail set_look --args-file build/webmail-look.did --environment ic
  ```

- **The addresses.** The call gives the whole list, so name the ones that stay too. The DNS records and the registration of a new one are those of the setup guide's [step 9](setup-guide.md#9-give-the-webmail-a-custom-domain-optional).

  ```bash
  icp canister call webmail set_domains '(vec { "mail.example.com" })' --environment ic
  ```

- **The release.** Vendor it and pin the new hash, then:

  ```bash
  icp build webmail --environment ic
  icp canister install webmail --mode upgrade --environment ic
  icp canister call webmail info '()' --query --environment ic
  ```

  The last command prints the release that runs, and the settings, which are as before.

- **After a snapshot.** Loading one brings back the addresses of that day, also one that you removed since: call `set_domains` right after the start. Until then the removed address is on the list again, so do not load one that lists an address whose domain you gave up.

## Move from an asset canister

**Only when your `--origin` is `https://<webmail id>.icp0.io`.** With any other origin, every user would get a new principal and lose their mailbox: keep the asset canister. The first command shows the origin your webmail has now, as `derivationOrigin`:

```bash
curl -sS https://<webmail id>.icp0.io/settings.json
curl -sS https://<webmail id>.icp0.io/ | grep -o 'derivationOrigin[^,}]*'   # up to v1.2.4
```

The canister stays, with its id and its addresses. Only what is in it is replaced, which holds no mail and no user data. The webmail is away for less than a minute.

1. Change `icp.yaml` and write the settings, as under [Install it](#install-it), with your `--brand`, every `--custom-domain` you have now and, if admins may change the look, `--mail-domain`.
2. Take a snapshot, and reinstall:

   ```bash
   icp build webmail --environment ic
   icp canister stop webmail --environment ic
   icp canister snapshot create webmail --environment ic
   icp canister install webmail --mode reinstall --args-file build/webmail-settings.did --environment ic
   icp canister start webmail --environment ic
   ```

   If the install fails, run the last command first: the old webmail then goes on.
3. Sign in on every address. **The principal must be the one you had**: your mailbox opens. If it does not, restore the snapshot, as in the [upgrade guide](upgrade-guide.md#rolling-back), and look for the cause.
4. Delete the snapshot after some days.

The reinstall also ends every right to upload that the asset canister had given.

**To go back once the snapshot is gone**, or to a release without `webmail.wasm`, put the asset canister's recipe back in `icp.yaml`, run `brand.mjs` as in the setup guide's [step 4](setup-guide.md#4-configure-and-deploy-the-webmail) with `--origin https://<webmail id>.icp0.io` and every `--custom-domain`, and deploy it on the same canister. Then check the sign-in as in step 3:

```bash
icp deploy webmail --mode reinstall --environment ic
```

## The bare domain

The same wasm can be the domain canister of the setup guide's [step 6](setup-guide.md#6-serve-the-bare-domain): it answers the SMTP gateway and the custom-domain service, and sends browsers on to the website. Declare it in `icp.yaml` with the same recipe as under [Install it](#install-it), but `name: domain`, in place of the asset canister's. Its settings name the website, in place of a look:

```bash
icp deploy domain --environment ic --args '(record {
  backend = principal "<backend id>"; network = "ic"; domains = vec { "example.com" };
  mail_domain = null; shows = variant { website = "https://www.example.com" } })'
```

- **Without a website yet**, give an empty one, `website = ""`: browsers then see a page that says that the website is coming soon. Mail works as with a website.
- **Later**, a controller gives it one, another one, or none again:

  ```bash
  icp canister call domain set_website '("https://www.example.com")' --environment ic
  ```

- With `mail_domain = opt "example.com"` the backend may call `set_website` too, for an admin who calls its `admin_set_website`. It cannot change where the mail goes. As with the look, only a reinstall adds or removes this.

**Whoever controls this canister decides where the domain's new mail goes.** Moving from an asset canister works as above, with these settings as `--args`, but no one signs in there. So check this instead before you delete the snapshot: the first command must print your backend's id, and the second an address on your website:

```bash
curl -sS https://example.com/.well-known/ic-smtp-canister-id
curl -sS https://example.com/ | grep canonical
```

Without a website yet, the second prints nothing. Check for the page instead:

```bash
curl -sS https://example.com/ | grep "Website coming soon"
```

## Limits

- An unknown address gives "404 Not Found". The asset canister gives the webmail's page there.
- Browsers check for a new page, settings and style sheet each time, and get them whole. Scripts and styles of the build are kept for good, the look's files for a week.
- The IC's raw addresses, such as `<webmail id>.raw.icp0.io`, do not check what they serve, as for every canister.

## Build and test

`make build-webmail` builds `build/webmail.wasm`, after `make build-all` and `npm ci` in `webmail/`. `webmail-canister/` holds its code, and `vendor/certified-assets/` the library that makes the certificates the IC's gateways check. The tests are in `test/canister/test_webmail_canister.py`, and in a browser in `webmail/e2e/wasm.spec.ts` and `signin.spec.ts`. `make docker-build` makes the wasm of a release, from the very files whose hash the release names for the webmail's folder.
