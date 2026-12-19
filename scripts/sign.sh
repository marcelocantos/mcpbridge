#!/bin/sh
# Sign one mcpbridge program. atomic-install calls this as --sign with one
# argument, the unpublished temp file:
#
#   SIGN_ID=com.marcelocantos.mcpbridge scripts/sign.sh <path>
#   scripts/sign.sh <identifier> <path>
#
# A Developer ID that is not in the Keychain leaves an ad-hoc signature and
# exits 0, so the build still publishes. A Keychain lookup error or a
# codesign error exits non-zero. atomic-install then deletes the temp file
# and the previous binary stays. SIGN_IDENTITY overrides the identity; a
# name that is not in the Keychain is absence, not a signing error.
set -eu

SIGN_IDENTITY="${SIGN_IDENTITY:-Developer ID Application: Canticode Pty Ltd (N29CRQ669R)}"
SIGN_TEAM="N29CRQ669R"

if [ "$#" -eq 1 ]; then
  identifier=${SIGN_ID:?SIGN_ID is required}
  target=$1
elif [ "$#" -eq 2 ]; then
  identifier=$1
  target=$2
else
  echo "usage: scripts/sign.sh <path>  (with SIGN_ID)" >&2
  echo "       scripts/sign.sh <identifier> <path>" >&2
  exit 2
fi

sig="$(codesign --display --verbose=2 "$target" 2>&1 || true)"
if codesign --verify --strict "$target" >/dev/null 2>&1 &&
  printf '%s\n' "$sig" | grep -qx "Identifier=$identifier" &&
  printf '%s\n' "$sig" | grep -qx "TeamIdentifier=$SIGN_TEAM"; then
  exit 0
fi

lookup=$(mktemp "${TMPDIR:-/tmp}/mcpbridge-sign.XXXXXX")
lookup_err=$(mktemp "${TMPDIR:-/tmp}/mcpbridge-sign.XXXXXX")
cleanup() {
  rm -f "$lookup" "$lookup_err"
}
trap cleanup EXIT

if ! security find-identity -v -p codesigning >"$lookup" 2>"$lookup_err"; then
  echo "sign: Keychain identity lookup failed; not publishing $target" >&2
  cat "$lookup_err" >&2
  exit 1
fi
if ! grep -qF "\"$SIGN_IDENTITY\"" "$lookup"; then
  echo "sign: Developer ID is not in the Keychain ($SIGN_IDENTITY); leaving an ad-hoc signature on $target" >&2
  codesign --force --sign - --identifier "$identifier" --timestamp=none "$target"
  exit 0
fi

# A non-zero status here is a signing error. Do not turn it into success.
codesign --force --timestamp=none --sign "$SIGN_IDENTITY" \
  --identifier "$identifier" "$target"
