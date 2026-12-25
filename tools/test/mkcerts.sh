#!/bin/sh
#
# Make the test cases' TLS certificates (run.py's HTTPS server) in DIR:
# a certificate authority (ca.pem), and a certificate it signs for
# 10.0.2.2, the host as QEMU's user network shows it (server.pem, with
# its key server.key).  They are for the tests alone: nothing trusts
# the authority but fetch run with SSL_CA_CERT_FILE=ca.pem, and its key
# is thrown away.  make test makes them once, in build/test-tls, for
# every configuration: runs side by side share the port, so they must
# share the certificate too.
#
#   mkcerts.sh DIR
#
set -eu
[ $# -eq 1 ] || { echo "usage: mkcerts.sh dir" >&2; exit 2; }
dir=$1
days=36500

# Made aside, then renamed into place: a run beside us may be using them.
tmp=$(mktemp -d "${dir%/}.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"

openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
	-keyout ca.key -out ca.pem -subj "/CN=Inix test CA" -days $days \
	-addext basicConstraints=critical,CA:TRUE -addext keyUsage=critical,keyCertSign,cRLSign \
	2>/dev/null
openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes \
	-keyout server.key -out server.csr -subj "/CN=10.0.2.2" 2>/dev/null
printf '%s\n' "subjectAltName = IP:10.0.2.2" "basicConstraints = CA:FALSE" \
	"keyUsage = critical, digitalSignature" "extendedKeyUsage = serverAuth" > server.ext
openssl x509 -req -in server.csr -CA ca.pem -CAkey ca.key -CAcreateserial -days $days \
	-extfile server.ext -out server.pem 2>/dev/null
rm -f ca.key ca.srl server.csr server.ext
chmod 644 ca.pem server.pem

cd - >/dev/null
mv -T "$tmp" "$dir" 2>/dev/null && exit 0
# Made before (by an older mkcerts.sh): replaced, in two renames.
old=$(mktemp -d "${dir%/}.old.XXXXXX")
mv -T "$dir" "$old" && mv -T "$tmp" "$dir"
rm -rf "$old"
