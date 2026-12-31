# Making a release

A release is a zip that a deployment vendors: the backend wasm built reproducibly, the generic webmail with its brand script, the same webmail as one wasm, the relay bridge, the deploy scripts and the docs. The release workflow builds it on GitHub from a commit on `main`, so what is published can be rebuilt by anyone.

## Version numbers

- `vX.Y.Z` for a release, `vX.Y.ZrcN` for a release candidate. A tag containing `rc` is published as a prerelease. `STAGE` in `.github/workflows/release.yml` is empty, as the project is in production; a word there, such as `beta`, would go into every release's name and make each a prerelease.
- Raise the minor version for new features or additions to the Candid interface, the patch version for fixes only. A change to the interface that breaks a caller waits for 2.0: through 1.x a release only adds to it, as the [README](README.md) promises.
- **Every upgrade from one 1.x release to a later one keeps all mail, with no reinstall, also when it skips releases in between**, as the [README](README.md) promises. A release that changes how anything is stored ships with the migration, which runs in the upgrade or after it, is tested across upgrades with mail in the canister, and is named in the upgrade notes. The upgrades are tested both from the last release and from 1.0.0, as a deployment may skip releases: `test/canister/test_release_upgrade.py` keeps a 1.0.0 case from its publication on. A change that cannot keep the mail does not go into a 1.x release.

- **The backend and the webmail carry the same number, and every release and every upgrade deploys both**, so that no deployment runs two that do not match. The backend's number is in `src/api/version.h`, so its wasm changes with every release.
- **Every release asks every deployment to upgrade.** Once it is published, each deployment's webmail shows everyone who reads mail there that an upgrade is available, within about a day. So a change of the docs alone waits for the next release.

## Steps

1. On a branch, set `version.txt` to the new version, without the `v`, and the same version in `webmail/package.json` (`npm version --no-git-tag-version X.Y.Z` in `webmail/`, with a release candidate written `X.Y.Z-rcN`), in `src/api/version.h`, and wherever `docs/how-it-works.html` names the release. `make test-python` fails while they differ.
2. Copy `docs/release-notes/TEMPLATE.md` to `docs/release-notes/vX.Y.Z.md` and fill in every section. Write "None" where nothing changed, so a reader knows it was considered.
3. Check locally with `scripts/check-neutral.sh`.
4. Push the branch to this repository as `release/vX.Y.Z`, before opening its pull request, and run `cicd` on it by hand with `reproducible-build`: `gh workflow run cicd.yml --ref release/vX.Y.Z -f reproducible-build=true`. A branch in a fork gets no `reproducible-build`. That job builds the wasm, the webmail and its wasm in Docker, prints their three hashes in its log and run summary, and packs the zip, listing its files in the job log. Put the hashes in the upgrade notes, push, and open the pull request, so it opens on a commit whose notes name them. Its run builds again, as on every release branch, and tests the tree merged with `main`. A later commit that changes the code or the webmail changes the hashes, and so does a change merged to main meanwhile: then update the branch from main and take the hashes from the new run. Complete the reviews in [Contributing](README.md#contributing), and merge once CI is green.

   To build locally as well, `make docker-build-base docker-build` gives the same hashes in `out/`. The wasm build compiles many files in parallel and peaks at about 2.5 GB of memory in Docker; give Docker 4 GB or more. With too little, it stops with exit status 137.
5. Start the release right after the merge:
   ```bash
   gh workflow run release.yml -f tag=vX.Y.Z
   ```
   The workflow refuses to run unless the tag matches `version.txt`, the release notes exist, it runs on `main`, and CI passed that commit: either the `cicd` push run on it, or, while that run has not ended, the pull request's run of the same tree. The merge commit's tree must be the pull request head's, so the branch must hold the head of `main` when it is merged; otherwise wait for the push run and start the release again. A push run that failed before the release started stops it; one that fails after the release is published is handled as under [If something goes wrong](#if-something-goes-wrong). It refuses to publish when the release notes do not name the three hashes it built: of the wasm, the webmail's `dist` and the webmail wasm.
6. Check the published release:
   - the title carries the wasm sha256;
   - the zip, the two bare wasms (`email-canister.wasm` and `webmail.wasm`) and their `.sha256` files are attached;
   - `https://raw.githubusercontent.com/onicai/email-canister/latest-release/version.txt` names it, a few minutes later, unless it is a release candidate;
   - the sha256 in the title matches the one from the pull request's `reproducible-build` job and the one the upgrade notes name: the release workflow built it again, separately.
7. Republish the page [How email-canister works](https://claude.ai/artifact/ToCBwEqQCT4fojJvNituFr), which the README links to, when the release is final, not a release candidate: the release workflow does not. Publish `docs/how-it-works.html` as it is in the released commit (`git fetch origin tag vX.Y.Z`, then `git show vX.Y.Z:docs/how-it-works.html`) as a new version of that same artifact, so the link stays. Then open the link and check that the page names vX.Y.Z at its top.
8. Upgrade a test deployment from the release, as in [docs/upgrade-guide.md](docs/upgrade-guide.md), before the production ones. Then run the live iTIP checks between it and another deployment, each with a test mailbox whose members include the identity the checks call as: `python tools/itip_live.py <test deployment> <other deployment>` (`--help` for how to name them). They clean up their own events, and every wait in them has a time limit. A failure stops the upgrades.
9. Upgrade every deployment you maintain, each through its deployment repo's update steps, the backend and the webmail each time, and the domain canister when the upgrade notes say it changed. When the release changes `bridge/`, also copy the new bridge files into the domain's Caffeine app, keep its `relayCaller`, make any change to the app's actor that the upgrade notes ask for, check the copy, and deploy the app.

## What the release workflow does

1. Builds the toolchain image from `docker/Dockerfile.base`, pinned by digest, without the build cache.
2. Builds the wasm, the webmail and its wasm in it (`make docker-build`).
3. Packs `out/email-canister_vX.Y.Z.zip` (`make release-zip`), which fails if the staged files mention any name on the denylist.
4. Checks that the release notes name the three hashes it built, and writes the description: the release notes, the commits since the previous tag, and the hashes.
5. Tags the commit and publishes the release.
6. Announces a full release to the deployments: `scripts/announce-release.sh` puts its number, in a `version.txt`, on the branch `latest-release`, where each backend reads it once a day. Never delete that branch, and change it only with that script.

## Security vulnerabilities

A flaw in a **released** version that lets someone do what they should not gets a GitHub security advisory and a CVE, however it was found: by a review, a scan, a test, a user or a report through [SECURITY.md](SECURITY.md). A flaw that was never in a release, hardening without a real attack, and what SECURITY.md leaves out get none.

Until the advisory is published, the flaw stays private: no pull request, commit message, branch name, issue, release note or public comment says what it is or how to use it. Where a pull request lists what its reviews found, leave it out and record it in the draft advisory. If it becomes public anyway, for instance in a bot's comment, release the fix and publish the advisory at once.

An AI agent asks the maintainer before each CVE request, each report to another project, the first public push of a fix, and each publication of an advisory.

1. **Confirm it.** Reproduce it on your own machine, not in public CI, and find the first released version that has it. A published CVE cannot be taken back, only marked as rejected.
2. **Draft the advisory** under Security > Advisories > New draft security advisory. Fill in the affected versions, the severity (CVSS), the impact and a workaround if there is one. For a flaw in our own code, click "Request CVE": the draft stays private, and GitHub usually answers within 72 hours. Do not hold the fix or its release for the answer. For a flaw in a dependency, report it to its project in private; that project requests the CVE, and our advisory gives its number. Agree with it when our fix may go public; when it does not answer, the maintainer decides that, and who requests the CVE. When it has no private channel, do not open a public issue: the maintainer contacts its owner directly, and decides the same.
3. **Fix it in private**, with a regression test: in local clones, or in the temporary private fork that the advisory offers. CI does not run there, so the fix still needs a public pull request, in neutral words. A regression test shows how to attack, so push nothing to a public repository, no branch, CI run or pull request, until the reviews are clean and the release can follow right after the merge. Make the fix the last change of its release: merge every other change first, finish the reviews and scans that can run on a local branch, and only then push the fix, on the release branch, so that one pull request carries the fix, the version and the final hashes. The fail-first run of [Contributing](README.md#contributing) is a public CI run too: do it on your own machine instead, and record it in the draft advisory, not in the pull request. Before the push, the maintainer switches CodeRabbit off for the repository, in the repository access of its GitHub App, so that it does not describe the flaw. Do not use `@coderabbitai ignore` instead: anyone who watches the repository would see which pull request fixes a flaw. The pull request merges on the other reviews, and does not say that CodeRabbit was off or did not review it.
4. **Release it.** Follow the steps above. The upgrade notes ask every deployment to upgrade, without saying how the flaw works.
5. **Upgrade our own deployments** to the new release.
6. **Publish the advisory** once they are upgraded. For a dependency's flaw, wait also until its project has published it or agrees, or, when it does not answer, until the maintainer decides. Set the fixed version first, else users are told of the flaw with nothing to upgrade to. Tell users to upgrade their deployment. Then add the advisory's link and its CVE to the description of the GitHub release. Switch CodeRabbit on again.

## If something goes wrong

- A workflow that fails before its last step publishes nothing. Fix the cause on a branch, merge, and start it again.
- A published release with a defect is never replaced under the same tag. Mark it in its description, and publish a new patch version. Until that is out, stop asking deployments to upgrade to the bad one: run `scripts/announce-release.sh` from a clone of this repository with the tag of the last good release. Each backend reads it at its next daily check, so the notice goes away within about a day.
- When the last step, the announcement, fails, the release is published but no deployment hears of it. Run `scripts/announce-release.sh vX.Y.Z` from a clone of this repository.
