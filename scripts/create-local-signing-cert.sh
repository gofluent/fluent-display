#!/usr/bin/env bash
# Creates a stable self-signed code-signing certificate ("Fluent Display Local Signing")
# in the login keychain. Using a stable identity (instead of ad-hoc signing) makes macOS
# keep Screen Recording permission across rebuilds of FluentDisplay.app.
set -euo pipefail
IDENTITY="${FLUENT_SIGN_IDENTITY:-Fluent Display Local Signing}"
if security find-identity -v -p codesigning 2>/dev/null | grep -q "$IDENTITY"; then
  echo "Identity already present: $IDENTITY"
  exit 0
fi
TMP="$(mktemp -d)"
cat > "$TMP/openssl.cnf" <<'CNF'
[ req ]
distinguished_name = dn
x509_extensions = ext
prompt = no
[ dn ]
CN = Fluent Display Local Signing
[ ext ]
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature
extendedKeyUsage = critical,codeSigning
CNF
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$TMP/key.pem" -out "$TMP/cert.pem" \
  -days 3650 -config "$TMP/openssl.cnf" >/dev/null 2>&1
openssl pkcs12 -export -legacy -inkey "$TMP/key.pem" -in "$TMP/cert.pem" -out "$TMP/cert.p12" \
  -passout pass:fluentdisplay -name "$IDENTITY" >/dev/null 2>&1 || \
openssl pkcs12 -export -inkey "$TMP/key.pem" -in "$TMP/cert.pem" -out "$TMP/cert.p12" \
  -passout pass:fluentdisplay -name "$IDENTITY" -certpbe PBE-SHA1-3DES -keypbe PBE-SHA1-3DES -macalg sha1 >/dev/null 2>&1
security import "$TMP/cert.p12" -k "$HOME/Library/Keychains/login.keychain-db" -P fluentdisplay -A -T /usr/bin/codesign >/dev/null
security add-trusted-cert -r trustRoot -p codeSign -k "$HOME/Library/Keychains/login.keychain-db" "$TMP/cert.pem" >/dev/null 2>&1 || true
rm -rf "$TMP"
security find-identity -v -p codesigning 2>/dev/null | grep "$IDENTITY" || true
