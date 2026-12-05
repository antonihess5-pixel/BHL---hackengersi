#!/usr/bin/env bash
# Get a trusted Let's Encrypt certificate for the node's HTTPS form, using a free DuckDNS subdomain.
# With it, phones open the form without any certificate warning.
#
# One-time setup:
#   1. sudo apt install certbot
#   2. Log in at https://www.duckdns.org, create a subdomain (e.g. bhl-sos) and copy your token.
#   3. Create esp32-portal/duckdns.env (gitignored, keep it private):
#        DUCKDNS_DOMAIN=bhl-sos
#        DUCKDNS_TOKEN=<your token>
#
# Run on a laptop with internet:   ./get-cert.sh
# Then flash the files:            ./upload-fs.sh /dev/ttyUSB0
# The certificate lasts 90 days: run both again before it expires.
#
# What it does:
#   - points bhl-sos.duckdns.org (A record) at 192.168.4.1, so the name reaches the node
#     even if a phone asks a public DNS server,
#   - proves domain ownership with a DNS-01 TXT record (no server has to be reachable),
#   - writes data/tls/cert.pem (full chain), data/tls/key.pem and data/tls/host.txt.
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
ENV="$DIR/duckdns.env"
[ -f "$ENV" ] || { echo "Missing $ENV (see the top of this script)"; exit 1; }
# shellcheck disable=SC1090
source "$ENV"
: "${DUCKDNS_DOMAIN:?set DUCKDNS_DOMAIN in duckdns.env}"
: "${DUCKDNS_TOKEN:?set DUCKDNS_TOKEN in duckdns.env}"
DUCKDNS_DOMAIN="${DUCKDNS_DOMAIN%.duckdns.org}"
HOST="$DUCKDNS_DOMAIN.duckdns.org"
NODE_IP="192.168.4.1"

command -v certbot >/dev/null || { echo "certbot not installed: sudo apt install certbot"; exit 1; }

duck() {   # duck <query string>; token goes in the URL as DuckDNS requires, over HTTPS
  local res
  res="$(curl -fsS "https://www.duckdns.org/update?domains=$DUCKDNS_DOMAIN&token=$DUCKDNS_TOKEN&$1")"
  [ "$res" = "OK" ] || { echo "DuckDNS refused the update ($res): check domain and token"; exit 1; }
}

echo "Pointing $HOST at $NODE_IP"
duck "ip=$NODE_IP"

# certbot calls this script back as its DNS hooks.
HOOK="$(mktemp)"
trap 'rm -f "$HOOK"' EXIT
cat > "$HOOK" <<HOOK
#!/usr/bin/env bash
set -e
if [ "\${1:-}" = cleanup ]; then
  curl -fsS "https://www.duckdns.org/update?domains=$DUCKDNS_DOMAIN&token=$DUCKDNS_TOKEN&txt=removed&clear=true" >/dev/null
else
  curl -fsS "https://www.duckdns.org/update?domains=$DUCKDNS_DOMAIN&token=$DUCKDNS_TOKEN&txt=\$CERTBOT_VALIDATION" >/dev/null
  sleep 60   # let the TXT record propagate
fi
HOOK
chmod 700 "$HOOK"

STATE="$DIR/.certbot"         # certbot's own files, no root needed (gitignored)
certbot certonly --non-interactive --agree-tos --register-unsafely-without-email \
  --config-dir "$STATE/config" --work-dir "$STATE/work" --logs-dir "$STATE/logs" \
  --manual --preferred-challenges dns \
  --manual-auth-hook "$HOOK" --manual-cleanup-hook "$HOOK cleanup" \
  --key-type ecdsa --elliptic-curve secp256r1 \
  --cert-name "$HOST" -d "$HOST" --force-renewal

LIVE="$STATE/config/live/$HOST"
mkdir -p "$DIR/data/tls"
cp -L "$LIVE/fullchain.pem" "$DIR/data/tls/cert.pem"
cp -L "$LIVE/privkey.pem" "$DIR/data/tls/key.pem"
chmod 600 "$DIR/data/tls/key.pem"
printf '%s\n' "$HOST" > "$DIR/data/tls/host.txt"

openssl x509 -in "$DIR/data/tls/cert.pem" -noout -subject -enddate
echo "Done. Flash it: ./upload-fs.sh /dev/ttyUSB0"
