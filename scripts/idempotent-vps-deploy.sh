#!/bin/bash

## This script is a contribution from @chr15m
## For more information, see the following pull request: https://github.com/hoytech/strfry/pull/151

set -e

if [ "$#" -lt 1 ] || [ "$#" -gt 3 ]; then
    echo "Deploys nostr-bunker-relay to a fresh Ubuntu VPS."
    echo "(Installs nginx, acme.sh, and builds the relay from scratch)"
    echo
    echo "Usage: $0 HOST [ADMIN_EMAIL] [ADMIN_PUBKEY]"
    echo "Example: $0 my-relay.example.com admin@example.com <32-byte-hex-pubkey>"
    exit 1
fi

HOST="$1"
ADMIN_EMAIL="${2:-admin@$HOST}"
ADMIN_PUBKEY="${3:-}"

# The rest of the script will be executed on the remote host
ssh "root@$HOST" bash -s -- "$HOST" "$ADMIN_EMAIL" "$ADMIN_PUBKEY" << 'EOF'
set -e
set -x

HOST="$1"
ADMIN_EMAIL="$2"
ADMIN_PUBKEY="$3"

# Variables
RELAY_USER="bunker-relay"
RELAY_GROUP="bunker-relay"
RELAY_CONFIG="/etc/bunker-relay.conf"
RELAY_BUILD_DIR="/tmp/bunker-relay-build"
RELAY_BINARY_PATH="/usr/local/bin/bunker-relay"
RELAY_REPO_URL="https://github.com/nogringo/nostr-bunker-relay.git"
RELAY_REPO_VERSION="master"

echo "--- Starting nostr-bunker-relay deployment on ${HOST} ---"

# 1. Install dependencies
echo "--- Installing dependencies ---"
apt-get update
apt-get install -y --no-install-recommends \
    git g++ make pkg-config libtool ca-certificates \
    libssl-dev zlib1g-dev libsecp256k1-dev

# 1.5. Configure swap
echo "--- Checking and configuring swap space ---"
if [ $(free -m | awk '/^Swap/ {print $2}') -lt 4000 ]; then
    echo "Swap space is less than 4G. Creating a 4G swapfile."
    if [ -f /swapfile ]; then
        echo "/swapfile already exists, assuming it is for swap."
    else
        fallocate -l 4G /swapfile
        chmod 600 /swapfile
        mkswap /swapfile
    fi
    swapon /swapfile || true
    if ! grep -q "^/swapfile" /etc/fstab; then
        echo '/swapfile none swap sw 0 0' >> /etc/fstab
    fi
else
    echo "Swap space is sufficient."
fi
free -h

# 2. Create user and group
echo "--- Creating bunker-relay user and group ---"
if ! getent group "$RELAY_GROUP" >/dev/null; then
    addgroup --system "$RELAY_GROUP"
fi

if ! id "$RELAY_USER" >/dev/null 2>&1; then
    adduser --system --ingroup "$RELAY_GROUP" --home /nonexistent --shell /usr/sbin/nologin --no-create-home "$RELAY_USER"
fi

# 3. Build the relay
echo "--- Cloning and building the relay ---"
if [ -d "$RELAY_BUILD_DIR/.git" ]; then
    echo "Updating existing repository..."
    cd "$RELAY_BUILD_DIR"
    git remote set-url origin "$RELAY_REPO_URL"
    git fetch
    git reset --hard "origin/$RELAY_REPO_VERSION"
    if git submodule status --recursive | grep -qE '^[+-U]'; then
        git submodule update --init --recursive
    fi
    make -j$(nproc)
else
    echo "Cloning fresh repository..."
    rm -rf "$RELAY_BUILD_DIR"
    git clone --branch "$RELAY_REPO_VERSION" "$RELAY_REPO_URL" "$RELAY_BUILD_DIR"
    cd "$RELAY_BUILD_DIR"
    git submodule update --init --recursive
    make setup-golpe
    make -j$(nproc)
fi

# 4. Install the relay
echo "--- Installing the relay binary ---"
# Renamed into place, because the running instance keeps using the old file
install -m 755 "$RELAY_BUILD_DIR/bunker-relay" "$RELAY_BINARY_PATH.new"
mv -f "$RELAY_BINARY_PATH.new" "$RELAY_BINARY_PATH"

# 5. Create config file
echo "--- Creating config file ---"
# nofiles can't be higher than LimitNOFILE in the systemd service
sed -e "s|^\( *\)nofiles = .*|\1nofiles = 65536|" \
    -e "s|^\( *\)pubkey = .*|\1pubkey = \"${ADMIN_PUBKEY}\"|" \
    -e "s|^\( *\)contact = .*|\1contact = \"${ADMIN_EMAIL}\"|" \
    "$RELAY_BUILD_DIR/bunker-relay.conf" > "$RELAY_CONFIG"
chown root:"$RELAY_GROUP" "$RELAY_CONFIG"
chmod 640 "$RELAY_CONFIG"

# 6. Create systemd service
# Two instances, a and b, take turns, so that the relay can be upgraded without downtime
echo "--- Creating systemd service ---"
cat > /etc/systemd/system/bunker-relay@.service << 'SERVICE_EOF'
[Unit]
Description=nostr-bunker-relay (instance %i)
After=network.target

[Service]
User=bunker-relay
Group=bunker-relay
ExecStart=/usr/local/bin/bunker-relay relay --config /etc/bunker-relay.conf
Restart=on-failure
RestartSec=5
LimitNOFILE=65536
NoNewPrivileges=yes
ProtectSystem=full
ProtectHome=yes

[Install]
WantedBy=multi-user.target
SERVICE_EOF

# 7. Start the relay, or move its clients to the new version
echo "--- Starting the relay ---"
systemctl daemon-reload
"$RELAY_BUILD_DIR/scripts/restart-without-downtime.sh"

# 8. Configure nginx and SSL
echo "--- Configuring nginx and SSL ---"
apt-get install -y nginx socat curl

# Signers stay connected all the time, and each one uses two nginx connections
sed -i 's/worker_connections .*/worker_connections 32768;/' /etc/nginx/nginx.conf
grep -q worker_rlimit_nofile /etc/nginx/nginx.conf || sed -i '1i worker_rlimit_nofile 65536;' /etc/nginx/nginx.conf

# Install acme.sh for root user
if [ ! -f /root/.acme.sh/acme.sh ]; then
    echo "Installing acme.sh..."
    curl -o /root/acme.sh https://raw.githubusercontent.com/Neilpang/acme.sh/master/acme.sh
    chmod +x /root/acme.sh
    cd /root
    ./acme.sh --install --home /root/.acme.sh --accountemail "${ADMIN_EMAIL}"
    rm ./acme.sh
    /root/.acme.sh/acme.sh --upgrade --auto-upgrade
    /root/.acme.sh/acme.sh --set-default-ca --server letsencrypt
else
    echo "acme.sh already installed."
fi

# If no cert, configure for http challenge.
if [ ! -f /root/.acme.sh/${HOST}_ecc/${HOST}.cer ]; then
    echo "Creating nginx site config for http challenge"
    cat > /etc/nginx/sites-available/bunker-relay << NGINX_EOF
map \$http_upgrade \$bunker_relay_connection_upgrade {
    default upgrade;
    ''      close;
}

server {
    listen 80;
    server_name ${HOST};

    location /.well-known/acme-challenge/ {
        root /var/www/html;
    }

    location = /metrics {
        deny all;
    }

    location / {
        proxy_pass http://127.0.0.1:7777;
        proxy_http_version 1.1;
        proxy_set_header Upgrade \$http_upgrade;
        proxy_set_header Connection \$bunker_relay_connection_upgrade;
        proxy_set_header Host \$host;
        proxy_set_header x-real-ip \$remote_addr;
        proxy_set_header x-forwarded-for \$proxy_add_x_forwarded_for;
        proxy_set_header x-forwarded-proto \$scheme;
    }
}
NGINX_EOF
    mkdir -p /var/www/html
    ln -sf /etc/nginx/sites-available/bunker-relay /etc/nginx/sites-enabled/
    if [ -f /etc/nginx/sites-enabled/default ]; then
        rm -f /etc/nginx/sites-enabled/default
    fi
    systemctl restart nginx

    echo "Obtaining SSL certificate for ${HOST}"
    /root/.acme.sh/acme.sh --issue -d "${HOST}" -w /var/www/html
fi

# Now that cert should exist, create final config
echo "Creating final nginx config for the relay"
cat > /etc/nginx/sites-available/bunker-relay << NGINX_EOF
limit_conn_zone \$binary_remote_addr zone=bunker_relay_perip:10m;

map \$http_upgrade \$bunker_relay_connection_upgrade {
    default upgrade;
    ''      close;
}

server {
    listen 80;
    server_name ${HOST};
    return 301 https://\$host\$request_uri;
}

server {
    listen 443 ssl http2;
    server_name ${HOST};

    ssl_certificate /root/.acme.sh/${HOST}_ecc/fullchain.cer;
    ssl_certificate_key /root/.acme.sh/${HOST}_ecc/${HOST}.key;
    ssl_trusted_certificate /root/.acme.sh/${HOST}_ecc/ca.cer;

    limit_conn bunker_relay_perip 200;

    location = /metrics {
        deny all;
    }

    location / {
        proxy_pass http://127.0.0.1:7777;
        proxy_http_version 1.1;
        proxy_set_header Upgrade \$http_upgrade;
        proxy_set_header Connection \$bunker_relay_connection_upgrade;
        proxy_set_header Host \$host;
        proxy_set_header x-real-ip \$remote_addr;
        proxy_set_header x-forwarded-for \$proxy_add_x_forwarded_for;
        proxy_set_header x-forwarded-proto \$scheme;
    }
}
NGINX_EOF
ln -sf /etc/nginx/sites-available/bunker-relay /etc/nginx/sites-enabled/
if [ -f /etc/nginx/sites-enabled/default ]; then
    rm -f /etc/nginx/sites-enabled/default
fi
systemctl restart nginx

echo "--- nostr-bunker-relay deployment complete ---"
echo
echo "File locations:"
echo "  - Binary:      ${RELAY_BINARY_PATH}"
echo "  - Config:      ${RELAY_CONFIG}"
echo "  - Service:     /etc/systemd/system/bunker-relay@.service"
echo
echo "Two instances, bunker-relay@a and bunker-relay@b, take turns. See which one runs with:"
echo "  systemctl list-units 'bunker-relay@*'"
echo
echo "View logs with: journalctl -u 'bunker-relay@*' -f"
echo "To upgrade without downtime, run this script again."

EOF
