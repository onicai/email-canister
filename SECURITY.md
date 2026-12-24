# Security policy

## Reporting a vulnerability

Report it privately: on this repository's
[Security page](https://github.com/onicai/email-canister/security), click
"Report a vulnerability". Please do not open a public issue or pull request
for it.

Describe the affected version, how to reproduce it, and what an attacker gains.
You are credited in the published advisory, unless you prefer not to be.

## Supported versions

Fixes go into the next release, on top of the latest one. Older releases get no
fixes. To get a fix, upgrade your deployment to the fixed release, as the
[upgrade guide](docs/upgrade-guide.md) describes.

## What counts

- A flaw in the backend, the webmail, the relay bridge, the domain canister or the
  scripts of a release that lets someone do what they should not, such as read
  another person's mail, send mail as them, or stop a deployment.
- Not something only the canister's own controller can do.
- Not a problem with one deployment, such as its configuration: report that to
  whoever runs it.

Confirmed vulnerabilities in a released version are published as
[security advisories](https://github.com/onicai/email-canister/security/advisories), with a
CVE.
