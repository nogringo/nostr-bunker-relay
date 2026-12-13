# nostr-bunker-relay

A relay dedicated to [NIP-46](https://github.com/nostr-protocol/nips/blob/master/46.md) remote signing (Nostr Connect, "bunkers"). It started as a fork of [strfry](https://github.com/hoytech/strfry), and the binary and its config file keep the `strfry` name.

With the `strfry.conf` of this repo:

* Only kind 24133 is accepted, with events of up to 256 KiB
* Events are kept in memory and never written to disk. A signer that is briefly offline gets the requests of the last 10 minutes when it reconnects
* Clients can't list who talks to whom: a filter must name the keys it is about
* Rate limits apply per IP, and per recipient for messages from unknown keys. Responses to requests are free, so a hosted signer can answer thousands of users from one IP
* Memory stays bounded when many slow clients are connected
* Prometheus metrics are available at `/metrics`

To put it online, follow the [deployment guide](docs/DEPLOYMENT.md). Rate limits depend on the reverse proxy setup described there.

## Setup

### Compile

A C++20 compiler is required, along with a few other common dependencies.

On Debian/Ubuntu use these commands:

    sudo apt install -y git g++ make libssl-dev zlib1g-dev liblmdb-dev libflatbuffers-dev libsecp256k1-dev libzstd-dev
    git clone https://github.com/nogringo/nostr-bunker-relay && cd nostr-bunker-relay/
    git submodule update --init
    make setup-golpe
    make -j4

macOS commands (using Homebrew):

    brew install pkg-config libtool openssl zlib lmdb flatbuffers secp256k1 zstd libuv perl
    git clone https://github.com/nogringo/nostr-bunker-relay && cd nostr-bunker-relay/
    git submodule update --init
    make setup-golpe
    make -j4

To upgrade, do the following:

    git pull
    make update-submodules
    make -j4


## Operating

### Running a relay

Here is how to run the relay:

    ./strfry relay

For dev/testing, the config file `./strfry.conf` is used by default. It stores data in the `./strfry-db/` directory.

By default, it listens on port 7777 and only accepts connections from localhost. In production, you'll probably want a systemd unit file and a reverse proxy such as nginx to support SSL and other features.

### Configuration

In order to operate, strfry needs a `strfry.conf` config file. It searches in the following locations, using the first one it finds:

1. The `--config` option, for example: `strfry --config /path/to/strfry.conf relay`
1. The `STRFRY_CONFIG` environment variable
1. `/etc/strfry.conf`
1. `./strfry.conf`

Start from the `strfry.conf` of this repo, which contains the NIP-46 settings. All parameters are optional except for `db`, but those you leave out get strfry's defaults, which are made for a general-purpose relay: all kinds accepted, events written to disk, and no rate limits.

These are commonly used config parameters:

* `relay.bind`: By default it only listens for connections from localhost. This is fine during development and testing, or if you are putting a reverse proxy in front of strfry, but if you want the outside world to connect directly to your relay, you should change this to `0.0.0.0` (which means any IP can connect).
* `relay.port`: By default this is `7777`, but you may want to listen on a different port.
* `relay.auth.serviceUrl`: This is the external address of your relay to the outside world. It must be set for NIP-42 AUTH to work, typically something like `wss://my-relay.com`.
* `relay.info.name`, `relay.info.description`, etc: These are shown in the NIP-11 output and the HTML landing page served by strfry. They provide users extra information about who runs this relay, and its policies.

## Monitoring

### Prometheus Metrics

strfry includes built-in Prometheus metrics support for monitoring relay activity. Metrics are exposed via HTTP at the `/metrics` endpoint on the same port as the relay WebSocket server.

For example, if your relay is running on `localhost:7777`, you can access metrics at `http://localhost:7777/metrics`

The following metrics are available:

* **`nostr_client_messages_total{verb}`** - Total number of messages received from clients, broken down by verb (EVENT, REQ, CLOSE, NEG-OPEN, NEG-MSG, NEG-CLOSE)
* **`nostr_relay_messages_total{verb}`** - Total number of messages sent to clients, broken down by verb (EVENT, OK, EOSE, NOTICE, NEG-MSG, NEG-ERR)
* **`nostr_events_total{kind}`** - Total number of events processed, broken down by event kind (0, 1, 3, 4, etc.)

To scrape these metrics with Prometheus, add a job to your `prometheus.yml`:

```yaml
scrape_configs:
  - job_name: 'strfry'
    static_configs:
      - targets: ['localhost:7777']
    metrics_path: '/metrics'
```

Note that the prometheus metrics are global only per strfry process. So, if you are running multiple strfry processes on the same port (`REUSE_PORT`) then the metrics will not be comprehensive. In addition, metrics are reset whenever the strfry process is restarted.


## Restarting without downtime

strfry can have multiple different running instances simultaneously listening on the same port because it uses the `REUSE_PORT` linux socket option. One of the reasons you may want to do this is to restart the relay without impacting currently connected users. This allows you to upgrade the strfry binary, or perform major configuration changes (for the subset of config options that require a restart).

If you send a `SIGUSR1` signal to a strfry process, it will initiate a "graceful shutdown". This means that it will no longer accept new websocket connections, and after its last existing websocket connection is closed, it will exit.

So, the typical flow for a zero downtime restart is:

* Record the PID of the currently running strfry instance.

* Start a new relay process using the same configuration as the currently running instance:

      strfry relay

  At this point, both instances will be accepting new connections.

* Initiate the graceful shutdown:

      kill -USR1 $OLD_PID

  Now only the new strfry instance will be accepting connections. The old one will exit once all its connections have been closed.

With `relay.remoteSigning.inMemory` (enabled in the `strfry.conf` of this repo), NIP-46 events are not shared between processes: a signer connected to the old instance would never see requests sent to the new one. So in this mode the old instance doesn't wait. On `SIGUSR1` it closes all its connections with code 1012 (service restart), and exits 3 seconds later. Clients can reconnect immediately since the new instance is already listening, but:

* Send `SIGUSR1` as soon as the new instance has started, because until then clients and signers can end up on different instances.
* Requests waiting for an offline signer are lost, as with a normal restart.
* Don't run several instances permanently on the same port, or behind a load balancer.


## Author and Copyright

nostr-bunker-relay is a fork of strfry © 2023-2026 Doug Hoyte and contributors.

GPLv3 license. See the LICENSE file.
