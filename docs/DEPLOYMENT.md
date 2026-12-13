# Deployment

This document will explain how to get an instance of nostr-bunker-relay installed on its own VM, for example on a cloud provider like DigitalOcean, Linode, AWS or Vultr. [scripts/idempotent-vps-deploy.sh](../scripts/idempotent-vps-deploy.sh) does all of it from your machine, over ssh.

## Starting & Endpoint

We'll assume you have a running VPS that you have access to:

- You can ssh to the node
- You have the IP address of the node
- You can use some kind of DNS registrar to point some domain at the node

The goal is to have:

- A running nostr-bunker-relay
- With a letsencrypt certificate

## Provision your server

The remainder of the document assumes a plain VPS.

Vultr - $12/mo
- High performance Intel
- 1 vCPU
- 2048 MB Ram
- 50 GB NVMe SSD
- OS: a current Ubuntu LTS
- Disable automatic backup

## Point DNS at your server

While you wait for your server to provision, go to your DNS provider and point an address at it.  An A record of `relay.yourdomain.com` should point to the IP address of your VPS.

## Connect to your server


        # Update deps
        sudo apt update

        # Download the relay
        git clone https://github.com/nogringo/nostr-bunker-relay.git
        cd nostr-bunker-relay

        # Install compilation dependencies
        sudo apt install -y git g++ make libssl-dev zlib1g-dev libsecp256k1-dev ufw

        # Build it
        git submodule update --init
        make setup-golpe
        make -j2

        # Go get coffee, this takes a few minutes on a single vCPU

        # Install the relay
        sudo cp bunker-relay /usr/local/bin

        # Install web hosting dependencies
        sudo apt install nginx certbot python3-certbot-nginx

        # Remove the default nginx file
        sudo rm -rf /etc/nginx/sites-available/default

        # Provide the following settings file
        sudo vim /etc/nginx/sites-available/default

        sudo service nginx restart

Note, at this point your nginx will just try to pass all connections to a nonexistent relay endpoint, get frustrated, and refuse the connection.

### Create the user

        sudo useradd -M -s /usr/sbin/nologin bunker-relay


### Sample NGINX Starter Config

Note here you'll use the DNS name you configured above

        limit_conn_zone $binary_remote_addr zone=bunker_relay_perip:10m;

        server{
            server_name relay.yourdomain.com;
            limit_conn bunker_relay_perip 200;

            location = /metrics {
                deny all;
            }

            location / {
                proxy_set_header X-Real-IP $remote_addr;
                proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
                proxy_set_header Host $host;
                proxy_pass http://127.0.0.1:7777;
                proxy_http_version 1.1;
                proxy_set_header Upgrade $http_upgrade;
                proxy_set_header Connection "upgrade";
            }
        }

The `X-Real-IP` line is required: the relay applies `relay.rateLimit` per client IP, and without this header all clients would share the budget of the proxy. If you use another reverse proxy, make sure it overwrites `X-Real-IP` instead of passing on the value sent by the client.

The `/metrics` block keeps the Prometheus metrics private. Scrape them from the server itself, on `localhost:7777`.

Signers stay connected all the time, and each one uses two nginx connections (client and upstream). Raise the limits in `/etc/nginx/nginx.conf`, otherwise a few hundred users are enough to fill them:

        worker_rlimit_nofile 65536;

        events {
            worker_connections 32768;
        }

### Install bunker-relay.conf

Copy the bunker-relay.conf file to /etc, and let the relay read it:

        sudo cp bunker-relay.conf /etc/bunker-relay.conf
        sudo chown root:bunker-relay /etc/bunker-relay.conf
        sudo chmod 640 /etc/bunker-relay.conf

The systemd unit below allows 65536 open files, so set `nofiles = 65536` in `/etc/bunker-relay.conf`, otherwise the relay can't start.

### Install Systemd File

Two instances of the same template unit, `bunker-relay@a` and `bunker-relay@b`, take turns, so that the relay can be upgraded without downtime. Put the following file at /etc/systemd/system/bunker-relay@.service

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

Now enable the first instance and start it

        sudo systemctl daemon-reload
        sudo systemctl enable --now bunker-relay@a

        sudo systemctl status 'bunker-relay@*'

You can curl to ensure things are running:

        curl localhost:7777

Tells you that the relay is running

        curl localhost:80

Tells you that nginx is running

### Firewall and Certificate

Now let's open the port to the outside world:


        sudo ufw allow 'Nginx Full'
        sudo ufw status
        sudo ufw default deny incoming  
        sudo ufw default allow outgoing
        ufw allow 22/tcp # allow incoming SSH traffic  
        sudo ufw enable

For added security you can `sudo apt install -y fail2ban`

        sudo certbot --nginx -d relay.yourdomain.com

### Upgrading without downtime

Build the new version, then replace the binary and move the clients to a new instance:

        git pull
        make update-submodules
        make -j2

        sudo install -m 755 bunker-relay /usr/local/bin/bunker-relay.new
        sudo mv -f /usr/local/bin/bunker-relay.new /usr/local/bin/bunker-relay
        sudo ./scripts/restart-without-downtime.sh

The script starts the instance that isn't running, waits until it listens, and tells the other one to close its connections. Clients reconnect to the new instance right away.

### Next steps 

At this point you should have a running relay. Point your signer and apps at it, as their NIP-46 relay.
