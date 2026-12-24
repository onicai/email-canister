# Security policy

## Reporting a vulnerability

Report it privately: on this repository's
[Security page](https://github.com/icppWorld/icpp-certified-assets/security),
click "Report a vulnerability". Please do not open a public issue or pull request
for it.

Describe the affected version, how to reproduce it, and what an attacker gains.
You are credited in the published advisory, unless you prefer not to be.

## Supported versions

Fixes go into the next release, on top of the latest one. Older releases get no
fixes.

A canister contains the code of the version that built it. To get a fix into a
deployed canister, take the fixed version, then rebuild and upgrade the canister.

## What counts

- A flaw in `src/` or `tools/` that lets someone do what they should not, such as
  an answer that a gateway accepts although the canister did not certify it.
- Not a flaw in the canisters for the tests, which are never deployed to the
  Internet Computer.
- For a flaw in icpp-pro, report to
  [icpp-pro](https://github.com/icppWorld/icpp-pro/security).

Confirmed vulnerabilities in a released version are published as
[security advisories](https://github.com/icppWorld/icpp-certified-assets/security/advisories),
with a CVE.
