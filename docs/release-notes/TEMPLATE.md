# vX.Y.Z

## Overview

One paragraph: what this release is for.

## Highlights

-

## Candid API changes

None, or each changed method with old and new signature.

## Upgrade notes

How to upgrade an existing deployment. Every upgrade deploys both the backend and the webmail. Say whether the bridge or the domain canister changed, any migration, and anything to do before or after. Give the commands of `docs/upgrade-guide.md`, step 4, in their order: `icp build` comes first, after the new release is vendored and pinned, as `icp canister install` installs what the last build made. Name the wasm sha256, the webmail's unbranded `dist` hash, the webmail wasm's sha256 and those of `manager.wasm` and `creator.wasm`, which only a group of deployments under a manager uses, from the release pull request's `reproducible-build` job: the release workflow refuses to publish without them.

## Webmail and settings changes

Changes to `brand.mjs` options, the brand format, or what the webmail shows.

## Known issues

-
