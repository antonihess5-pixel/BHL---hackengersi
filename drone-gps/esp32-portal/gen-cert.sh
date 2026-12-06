#!/usr/bin/env bash
# Generate a self-signed TLS certificate for the node's HTTPS form (data/tls/).
# HTTPS is needed only because browsers give GPS to secure pages.
# ECDSA P-256: TLS handshakes on the ESP32 are much faster than with RSA.
# Each node may use its own certificate. The key never leaves the node (firmware refuses to serve /tls).
# Usage: ./gen-cert.sh [--force]
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)/data/tls"
mkdir -p "$DIR"
if [ -f "$DIR/cert.pem" ] && [ "${1:-}" != "--force" ]; then
  echo "Certificate exists: $DIR/cert.pem (use --force to replace)"
  exit 0
fi
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
  -keyout "$DIR/key.pem" -out "$DIR/cert.pem" -days 825 \
  -subj "/CN=192.168.4.1/O=BHL SOS" \
  -addext "subjectAltName=IP:192.168.4.1" \
  -addext "extendedKeyUsage=serverAuth" 2>/dev/null
chmod 600 "$DIR/key.pem"
rm -f "$DIR/host.txt"          # self-signed certificate is for the IP, not a domain
echo "Created $DIR/cert.pem and key.pem"
