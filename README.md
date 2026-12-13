# nostr-bunker-relay

A relay dedicated to [NIP-46](https://github.com/nostr-protocol/nips/blob/master/46.md) remote signing (Nostr Connect, "bunkers"). It started as a fork of [strfry](https://github.com/hoytech/strfry), and only keeps what NIP-46 needs. Its binary and config file are named `bunker-relay`, so it can run next to strfry on the same machine.

* Only kind 24133 is accepted, with events of up to 256 KiB
* Events are kept in memory and never written to disk. A signer that is briefly offline gets the requests of the last 10 minutes when it reconnects
* Clients can't list who talks to whom: a filter must name the keys it is about
* Rate limits apply per IP, and per recipient for messages from unknown keys. Responses to requests are free, so a hosted signer can answer thousands of users from one IP
* Memory stays bounded when many slow clients are connected
* Prometheus metrics are available at `/metrics`

To put it online, follow the [deployment guide](docs/DEPLOYMENT.md). Rate limits depend on the reverse proxy setup described there.

## Compile

A C++20 compiler is required, along with a few other common dependencies.

On Debian/Ubuntu use these commands:

    sudo apt install -y git g++ make libssl-dev zlib1g-dev libsecp256k1-dev
    git clone https://github.com/nogringo/nostr-bunker-relay && cd nostr-bunker-relay/
    git submodule update --init
    make setup-golpe
    make -j4

macOS commands (using Homebrew):

    brew install pkg-config libtool openssl zlib secp256k1 libuv perl
    git clone https://github.com/nogringo/nostr-bunker-relay && cd nostr-bunker-relay/
    git submodule update --init
    make setup-golpe
    make -j4

To upgrade, do the following:

    git pull
    make update-submodules
    make -j4

## Running

    ./bunker-relay relay

By default, it listens on port 7777 and only accepts connections from localhost. In production, put it behind a reverse proxy such as nginx, which handles TLS and passes the client's IP, as described in the [deployment guide](docs/DEPLOYMENT.md).

## Docker

An image is published at `ghcr.io/nogringo/nostr-bunker-relay`, tagged `latest` for the master branch, and with the version for releases. Its config listens on all interfaces, since connections to a container never come from its own localhost. To use your own config, mount it at `/etc/bunker-relay.conf` and keep `bind = "0.0.0.0"` in it.

The relay trusts the `X-Real-IP` header, so only publish its port to a reverse proxy that overwrites it, for example on localhost: `-p 127.0.0.1:7777:7777`. See [sample-docker-compose.yaml](sample-docker-compose.yaml).

## Configuration

The config file is searched in the following locations, and the first one found is used:

1. The `--config` option, for example: `bunker-relay --config /path/to/bunker-relay.conf relay`
1. The `BUNKER-RELAY_CONFIG` environment variable. Shells don't accept a dash in a variable name, so set it with `env`: `env BUNKER-RELAY_CONFIG=/path/to/bunker-relay.conf bunker-relay relay`
1. `/etc/bunker-relay.conf`
1. `./bunker-relay.conf`

A single setting can also be overridden on the command line, for example: `bunker-relay --set relay.port=7778 relay`

The [bunker-relay.conf](bunker-relay.conf) of this repo lists every setting with a description. Its values are also the defaults, used for settings left out of a config file. Changes to the config file apply without a restart, except for settings marked "restart required".

These are commonly changed settings:

* `relay.bind`: By default it only listens for connections from localhost, which is what you want behind a reverse proxy. Use `0.0.0.0` to accept connections from any IP.
* `relay.port`: By default this is `7777`.
* `relay.realIpHeader`: The HTTP header that contains the client's IP, set by the reverse proxy. Rate limits are applied per IP, so the proxy must overwrite this header, and clients must not be able to reach the relay without going through the proxy. If they can, set it to an empty string. The relay warns at startup when it listens on another interface than localhost and trusts this header.
* `relay.info.name`, `relay.info.description`, etc: These are shown in the NIP-11 output and the HTML landing page. They tell users who runs this relay, and its policies.
* `relay.rateLimit`: How much each IP can send, and how many messages a signer can get from keys it doesn't know.

## Restarting without downtime

On Linux, several relay processes can listen on the same port, thanks to the `REUSE_PORT` socket option. To upgrade the binary, or to change a setting that requires a restart:

1. Start a new process with the same config: `bunker-relay relay`
1. As soon as it listens, send `SIGUSR1` to the old one: `kill -USR1 $OLD_PID`

On `SIGUSR1`, the old process closes all its connections with code 1012 (service restart), and exits 3 seconds later. Clients can reconnect immediately, to the new process.

With systemd, the old process exits cleanly, so its service stops, and a process started by hand would not be supervised. The [deployment guide](docs/DEPLOYMENT.md) uses a template unit instead, `bunker-relay@.service`, with two instances that take turns. [scripts/restart-without-downtime.sh](scripts/restart-without-downtime.sh) starts the instance that isn't running, waits until it listens, sends `SIGUSR1` to the other one, and makes the new one start at boot.

Each process keeps its own events in memory, so:

* Send `SIGUSR1` as soon as the new process has started, because until then clients and signers can end up on different processes.
* Requests waiting for an offline signer are lost, as with a normal restart.
* Don't run several processes permanently on the same port, or behind a load balancer.

## Monitoring

Prometheus metrics are served at `/metrics`, on the same port as the websocket server.

* `nostr_client_messages_total{verb}`: messages received from clients, by verb (EVENT, REQ, CLOSE)
* `nostr_relay_messages_total{verb}`: messages sent to clients, by verb (EVENT, OK, EOSE, CLOSED, NOTICE)
* `bunker_relay_write_events_total`: events accepted
* `bunker_relay_write_dups_total`: events that were already stored
* `bunker_relay_connections_current`: open websocket connections
* `bunker_relay_slow_client_terminations_total`: connections closed because they didn't read what the relay sent them
* `bunker_relay_pending_outbound_bytes`: bytes waiting to be sent, across all connections
* `bunker_relay_rate_limited_total{limit}`: messages refused by `relay.rateLimit`, by limit (`ip` or `recipient`)
* `bunker_relay_remote_signing_stored_bytes`: memory used by stored events

The nginx config of the [deployment guide](docs/DEPLOYMENT.md) doesn't serve `/metrics` to the outside, so scrape them from the machine itself. Add a job to your `prometheus.yml`:

```yaml
scrape_configs:
  - job_name: 'nostr-bunker-relay'
    static_configs:
      - targets: ['localhost:7777']
    metrics_path: '/metrics'
```

Metrics are reset when the process restarts.

## Tests

See [test/README.md](test/README.md).

## Author and Copyright

nostr-bunker-relay is a fork of strfry © 2023-2026 Doug Hoyte and contributors.

GPLv3 license. See the LICENSE file.
