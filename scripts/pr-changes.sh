#!/usr/bin/env bash
# The jobs a pull request's changed files need: those between revisions $1 and
# $2, or one per line on stdin:
#   build, native, replica, webmail and bridge, each true or false. Docs (docs/
#   and .md files) need none of them, which `static` checks. A change under
#   test/canister/ or to docs/upgrade-guide.md, whose commands a test runs there,
#   needs the build and the replica tests; under webmail/, the
#   build and the webmail tests, except webmail/src/idl.ts, the backend's
#   Candid interface; under bridge/ or test/bridge/, the bridge tests. Any
#   other path, or none at all, needs every job;
#   toolchain=true when the Docker toolchain or the release build changed,
#   which only reproducible-build builds. docker/.env carries the icpp-pro pin,
#   .dockerignore what the image's build copies.
set -euo pipefail
export LC_ALL=C # a name that is not UTF-8 is still a line, not binary

if [ $# -ne 0 ] && [ $# -ne 2 ]; then
  echo "Usage: pr-changes.sh [<from> <to>]" >&2
  exit 2
elif [ $# -eq 2 ]; then
  # A renamed file under both names, so code moved into docs/ counts. Names
  # with a newline or a quote stay quoted, so they count as code
  files=$(git -c core.quotePath=false diff-tree -r --no-renames --name-only "$1" "$2")
else
  files=$(cat)
fi
code=$(grep -vE '^docs/|\.md$' <<<"$files" || true)
all=false replica=false webmail=false bridge=false
if [ -z "$files" ]; then all=true; fi
while IFS= read -r file; do
  case "$file" in
    "") ;;
    test/canister/*) replica=true ;;
    webmail/src/idl.ts) all=true ;;
    webmail/*) webmail=true ;;
    bridge/* | test/bridge/*) bridge=true ;;
    *) all=true ;;
  esac
done <<<"$code"
if [ "$all" = true ]; then replica=true webmail=true bridge=true; fi
# A replica test runs the guide's upgrade commands
if grep -qx 'docs/upgrade-guide\.md' <<<"$files"; then replica=true; fi
build=false
if [ "$replica" = true ] || [ "$webmail" = true ]; then build=true; fi
toolchain=false
if grep -qE '^(docker/|\.dockerignore$|scripts/build_(wasm|webmail|webmail_wasm)_docker\.sh$|scripts/make-release-zip\.sh$)' <<<"$code"; then
  toolchain=true
fi
echo "build=$build"
echo "native=$all"
echo "replica=$replica"
echo "webmail=$webmail"
echo "bridge=$bridge"
echo "toolchain=$toolchain"
