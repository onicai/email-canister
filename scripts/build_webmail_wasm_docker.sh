#!/usr/bin/env bash
# Builds the webmail wasm inside the reproducible image, from the webmail that
# `make docker-build-webmail` left in out/: the `wasm` service in
# docker/docker-compose.yml, started by `make docker-build`. Do not run it on
# a host.
set -euo pipefail
# The link step's `*.o` order depends on the locale: keep it fixed
export LC_ALL=C

cd /app/email-canister
make build-webmail WEBMAIL_DIST=out/webmail/dist

cp build/webmail.wasm out/
cp webmail-canister/webmail.did out/
sha256sum out/webmail.wasm | cut -d ' ' -f 1 >out/webmail.wasm.sha256
echo "webmail_wasm_sha256=$(cat out/webmail.wasm.sha256)" >>out/webmail/PROVENANCE.txt

# The bind mount is written as root; let the host user read the results
chmod a+r out/webmail.wasm out/webmail.wasm.sha256 out/webmail.did
echo "webmail wasm sha256: $(cat out/webmail.wasm.sha256)"
