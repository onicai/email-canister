# Configuring a deployment's webmail

The webmail is built once, and the same build serves every deployment. `brand.mjs` turns that build into one deployment's webmail. It needs only Node.js 20 or later, with no npm install:

```bash
node brand.mjs --dist <webmail build> --out <folder to deploy> \
  --backend <backend canister id> --origin https://<webmail canister id>.icp0.io \
  [--network ic|local] [--brand <brand folder>] [--custom-domain <host>]...
```

- `--backend` names the canister the webmail calls. The script also writes it to `.well-known/ic-smtp-canister-id`, which the SMTP gateway reads to find the canister that receives the domain's mail.
- `--origin` is the Internet Identity derivation origin. Every user's principal depends on it, so set it before the first user is added and never change it. It is required on `ic`.
- `--custom-domain` is another address the webmail answers on, such as `mail.example.com`, with the same principals, because they still come from `--origin`. The script writes `.well-known/ic-domains` for the IC's custom-domain service and `.well-known/ii-alternative-origins` for Internet Identity. Repeat it for up to 10 addresses. It needs `--origin`, and must not be a canister address such as `<id>.icp0.io`. Internet Identity reads the list from the `--origin` host, so `--origin` must be this webmail's own address, `https://<webmail canister id>.icp0.io` (or `.ic0.app`), not the backend's; the script refuses any other. The release's `docs/setup-guide.md` lists the DNS records and the registration.
- `--network` is `ic` (the default) or `local` for a local replica. On `local`, Internet Identity asks for a seed number in a browser prompt; answer it within 10 seconds, or the sign-in ends and you try again.
- `--brand` gives the deployment its company's look. Without it the webmail has its default look, in `default-brand/`: the email-canister logo and icons, in the onicai brand's colours and font. Its browser tab is called "email-canister", and its sign-in page "Mail".
- `--out` must be a new or empty folder, or the script's own earlier output, which it replaces.

The release also has the webmail as one wasm (`docs/webmail-canister.md`). For that one the script writes the same settings and brand as the canister's arguments: `--canister-settings <file>` in place of `--dist`, `--out` and `--origin` for its installation, with `--mail-domain <domain>` if the backend may change its look, and `--canister-look <file>` with `--brand` to change its look.

The script writes these settings into `settings.json`, which the webmail reads each time it loads. It copies the build's own files, `index.html` included, without a change, so they are the same for every deployment and match the hashes in `dist.sha256sums`. What differs is `settings.json`, `brand.css`, `favicon.ico` and `apple-touch-icon.png` (copies of the brand's own icons, for browsers that look only there; `favicon.ico` needs an ICO or PNG icon), the files in `brand/` and those in `.well-known/`. The page itself is titled "Mail" until it has read the settings, which name the browser tab and its icons. A build deployed without the script shows "This webmail is not configured".

For development, `npm run dev` applies the same settings from the variables `WEBMAIL_BACKEND`, `WEBMAIL_NETWORK`, `WEBMAIL_ORIGIN` and `WEBMAIL_BRAND` (a folder relative to `webmail/`), set in the shell or in `webmail/.env.local`.

To look at the webmail without a replica, as for screenshots, `npm run dev:mock` serves it with a fake backend and sign-in (`webmail/mock/mock.ts`): three mailboxes that share the same few messages, which start in the Inbox, open as plain text, and move between folders and take flags and Keep for ever in all three at once, a background, a theme and swipe actions chosen in the account menu, meeting rooms set up in the calendar, one of everyone's to start with and none chosen for new events, and an Admin page with mailboxes and people to add, name and make admin, all kept until the page reloads, no other data, and every other call answers nothing. With `?newer` in the page's address it shows the notice of a newer release as an admin sees it, and with `?newer=user` as everyone else does. With `?full=82`, or another percentage, its mailboxes are that full, and it shows the warning as a member who is no admin sees it. With `?names` its Admin page shows a domain whose DNS records are not all set yet. It applies `WEBMAIL_BRAND` and ignores the backend, network and origin settings. It is for the dev server only: its config (`vite.mock.config.ts`) refuses to build, and the build never includes `webmail/mock/`.

## The brand folder

The folder holds `brand.json` and the files it names. Every field is optional, and nothing of the default look comes in for a field left out: without `logo`, `icons` or `background` the webmail has none, and its colours are greyscale and its fonts the system's.

To keep the default look and change only the logo, say, start from a copy of `default-brand/`: replace the logo files, the icons and the background marks, which show the same mark, set `name` and `logo.alt` to your name, and delete `manifest.json`, which pins the files you replaced.

The fields:

```json
{
  "name": "mail-example",
  "label": "Mail",
  "tagline": "Your email, in a canister you own.",
  "logo": {
    "light": "logo-on-light.svg",
    "dark": "logo-on-dark.svg",
    "alt": "Example"
  },
  "background": {
    "light": "background.jpg",
    "dark": "background-dark.jpg",
    "fit": "cover"
  },
  "icons": [
    { "file": "favicon.svg", "sizes": "any" },
    { "file": "favicon-32.png", "sizes": "32x32" }
  ],
  "appleTouch": "apple-touch-icon-180.png",
  "fonts": [
    {
      "family": "Example Sans",
      "file": "fonts/ExampleSans.woff2",
      "licence": "fonts/LICENSE.txt",
      "weight": "400 700"
    }
  ],
  "families": {
    "heading": "\"Example Sans\", Arial, sans-serif",
    "body": "\"Example Sans\", Arial, sans-serif"
  },
  "tokens": "tokens.json",
  "roles": {
    "action": "{brand-700}",
    "selected": { "light": "#eef4ff", "dark": "#1b2a44" }
  }
}
```

- `name` is the browser tab's title. `label` is shown on the sign-in page, and in the navigation when there is no logo, and defaults to `name`.
- `logo.dark` is shown when the system is in dark mode. Logos can be SVG, PNG, JPG or WebP. Icons can be SVG, PNG or ICO, and fonts WOFF2 or WOFF. A font's `licence`, a `.txt` file, is published beside the font, for a licence that must go with every copy.
- `background` is the picture behind the webmail's panels for a member who has not chosen one of their own. With it, the page is a rounded, see-through panel over the picture. Wider than a phone, the picture fills only the page's area, beside the navigation and below the top bar, which keep their own surfaces. On a phone it fills the window, and the top bar lies on it, its text white or black with the picture's brightness. `fit` is `cover` (the default), which fills that area, as for a photo or a logo's mark blown up, or `contain`, which shows the picture whole in its middle on `surface-muted`, as for a logo with its name. `dark` is shown in dark mode, and defaults to `light`. Pictures can be SVG, PNG, JPG or WebP; keep a photo under about 500 KB, as every page load fetches it. Without `background` the webmail has no picture until a member chooses one.
- `tokens` names a token file in the design-system format: `color.themes` with `light` and `dark`, and lists of `{ "name", "value" }` under `color`, `radius`, `shadow` and so on. A value is a string or `{ "light", "dark" }`.
- `roles` sets the webmail's own variables. A value is a literal, `{ "light", "dark" }`, or `"{token}"` for a token in the tokens file. Roles left out keep their greyscale default, except `action-text`, which follows the brand's `action`. `default.json` lists every role.
- `action` fills the primary button. `action-text` colours links in mail and the bar beside the selected folder; set it when `action` is too dark or too light to read on `surface-raised` and `selected`.
- `families` values are CSS font lists, or `"{name}"` for a family listed under `type.families` in the tokens file.
- A brand with no dark theme stays light in dark mode. It has one when its tokens list a `dark` theme or one of its `roles` gives a `dark` value. So a `brand.json` of `{}` is greyscale and light only; `{ "roles": { "ink": { "light": "#111111", "dark": "#f2f2f2" } } }` is greyscale in both.
- `package` points, relative to `brand.json`, at a brand folder shared with other apps. The files, the tokens file and `manifest.json` are then read from that folder, and the deployment's folder holds only `brand.json`.

## The default look

`default-brand/` is a brand folder like any other, used when `--brand` is left out. Its logo and icons, in `logos/` and `favicons/`, are this project's own: the email-canister mark, a database with a letter in its slot, beside the name email-canister. The other files, the font and its licence, are exact copies from that brand's [Branding Guide](https://claude.ai/artifact/4WKXa28Kxg6CUMXYFFm2Fw), at the version its `manifest.json` names, and the roles and families in its `brand.json` are that guide's token values. To refresh it, copy the files again, take over the changed token values, and update the version, date and sha256 values in `manifest.json`. The Inter font keeps its own licence, `fonts/OFL.txt`, which is published with it.

The Branding Guide is public, and you are welcome to use it for an app of your own that goes with the onicai brand. This repository's MIT licence covers the logo and icon files that ship in `default-brand/`, not the rest of the onicai brand or its name.

## Keeping one source of truth

If the folder holds a `manifest.json`, the script checks every file the brand uses against its sha256 and stops on a difference. Use this when the files are copied from somewhere else, such as a design-system artifact. Refresh the copy from that source rather than editing it:

```json
{
  "source": "where the files come from",
  "version": "…",
  "files": { "tokens.json": "<sha256>" }
}
```

`brand.json` itself is not listed, because it holds this deployment's settings rather than copied brand files.

Role values must be colours, lengths or shadows: letters, digits, `#%.,()/*_+-` and whitespace, with round brackets closed and no CSS comment. Font families must be a comma-separated list of names, in quotes or bare; a bare name is CSS identifiers, so quote one with a digit-led or dotted word, such as `"Source Sans 3"`. The script refuses anything else, because these values go into style sheets.

The script also warns when a text colour and its background fall below 4.5:1 contrast, or a control outline or focus ring below 3:1. Plain mail is shown as `ink` on `surface-raised`, with links in `action-text`, so those pairs are checked as well. The selected folder is marked with a bar in `action-text` on `selected`, which needs 3:1.
