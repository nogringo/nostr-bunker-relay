import os from "node:os";
import path from "node:path";
import { spawn } from "node:child_process";
import { execSync } from "node:child_process";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { setTimeout as delay } from "node:timers/promises";
import { finalizeEvent, generateSecretKey, getPublicKey } from "@nostr/tools";
import WebSocket from "ws";
import { openWebSocket, waitForRelay, WsClient } from "../utils/websocketClient.js";
import { bytesToHex, hexToBytes } from "../utils/events.js";
import ids from "../utils/dummyIds.json" with { type: "json" };

// Runs against the shipped bunker-relay.conf, so that config regressions are caught too.

const workDir = path.join(os.tmpdir(), "bunker-relay-tests");
const cfgPath = path.join(workDir, "bunker.conf");
const port = 40554;
const wsUrl = `ws://127.0.0.1:${port}`;
let relayPid = null;

async function metric(name) {
  const text = await (await fetch(`http://127.0.0.1:${port}/metrics`)).text();
  return Number(text.match(new RegExp(`^${name} (-?\\d+)`, "m"))[1]);
}

const slowClientTerminations = () => metric("bunker_relay_slow_client_terminations_total");
const pendingOutbound = () => metric("bunker_relay_pending_outbound_bytes");
const storedBytes = () => metric("bunker_relay_remote_signing_stored_bytes");

function relayRssMB() {
  try {
    return Math.round(Number(execSync(`ps -o rss= -p ${relayPid}`)) / 1024);
  } catch {
    return 0;
  }
}

const [app, signer, otherSigner] = ids;
const now = () => Math.floor(Date.now() / 1000);

function expect(cond, msg) {
  if (!cond) throw new Error(msg);
}

function writeConfig(conf) {
  mkdirSync(workDir, { recursive: true });
  writeFileSync(cfgPath, conf);
}

function replaceSetting(conf, from, to) {
  expect(conf.includes(from), `bunker-relay.conf does not contain: ${from}`);
  return conf.replace(from, to);
}

function rpcEvent(from, to, { content = "x", skew = 0, kind = 24133 } = {}) {
  return finalizeEvent(
    { kind, created_at: now() + skew, tags: [["p", to.pub]], content: content + Math.random() },
    hexToBytes(from.sec),
  );
}

async function connect() {
  return new WsClient(await openWebSocket(wsUrl));
}

async function connectFrom(ip) {
  const ws = new WebSocket(wsUrl, { headers: { "X-Real-IP": ip } });
  await new Promise((resolve, reject) => {
    ws.once("open", resolve);
    ws.once("error", reject);
  });
  return new WsClient(ws);
}

function newKey() {
  const sec = generateSecretKey();
  return { sec: bytesToHex(sec), pub: getPublicKey(sec) };
}

const maxTotalPending = 2_097_152;
const large = { content: "x".repeat(250_000) };

async function floodUntilLimited(client, makeEvent, max) {
  for (let i = 0; i < max; i++) {
    const ok = await publish(client, makeEvent());
    if (!ok[2]) return ok[3];
  }
  throw new Error(`no limit after ${max} events`);
}

async function publish(client, event) {
  client.send(["EVENT", event]);
  return await client.waitFor((m) => m[0] === "OK" && m[1] === event.id);
}

// A client that stops reading, with a sender that can write to it without any stranger limit
async function connectStalled(ip, senderIp) {
  const [key, senderKey] = [newKey(), newKey()];
  const client = await connectFrom(ip);
  const sender = await connectFrom(senderIp);
  await publish(client, rpcEvent(key, senderKey));
  await subscribe(client, { ...inbox(key), limit: 0 });
  client.ws._socket.pause();

  const sent = [];
  const send = async (size = 60_000) => {
    const event = rpcEvent(senderKey, key, { content: "x".repeat(size) });
    const ok = await publish(sender, event);
    expect(ok[2], `event rejected: ${ok[3]}`);
    sent.push(event.id);
    await delay(5);
  };

  return { client, send, sent };
}

async function subscribe(client, ...filters) {
  client.send(["REQ", "sub", ...filters]);
  return await client.collectUntil((m) => m[0] === "EOSE" || m[0] === "CLOSED");
}

const inbox = (...who) => ({ kinds: [24133], "#p": who.map((w) => w.pub) });

const tests = {
  async "live round trip is fast"() {
    const appConn = await connect();
    const signerConn = await connect();
    await subscribe(appConn, { ...inbox(app), limit: 0 });
    await subscribe(signerConn, { ...inbox(signer), limit: 0 });

    const times = [];
    for (let i = 0; i < 20; i++) {
      const start = performance.now();
      appConn.send(["EVENT", rpcEvent(app, signer)]);
      await signerConn.waitFor((m) => m[0] === "EVENT");
      signerConn.send(["EVENT", rpcEvent(signer, app)]);
      await appConn.waitFor((m) => m[0] === "EVENT");
      times.push(performance.now() - start);
    }

    const median = times.sort((a, b) => a - b)[10];
    expect(median < 100, `median round trip took ${median.toFixed(1)}ms`);
  },

  async "request survives an immediate disconnect"() {
    const signerConn = await connect();
    await subscribe(signerConn, { ...inbox(signer), limit: 0 });

    for (let i = 0; i < 20; i++) {
      const event = rpcEvent(app, signer);
      const appConn = await connect();
      appConn.send(["EVENT", event]);
      appConn.ws.close();
      await signerConn.waitFor((m) => m[0] === "EVENT" && m[2].id === event.id);
    }
  },

  async "offline signer gets the request when it connects"() {
    const event = rpcEvent(app, otherSigner);
    await publish(await connect(), event);
    const msgs = await subscribe(await connect(), inbox(otherSigner));
    expect(msgs.some((m) => m[0] === "EVENT" && m[2].id === event.id), "request not delivered");
  },

  async "duplicates are only delivered once"() {
    const target = newKey();
    const signerConn = await connect();
    await subscribe(signerConn, inbox(target));
    const event = rpcEvent(app, target);
    const client = await connect();
    await publish(client, event);
    const ok = await publish(client, event);
    expect(ok[2] && ok[3].startsWith("duplicate:"), `unexpected response: ${ok}`);

    const last = rpcEvent(app, target);
    await publish(client, last);
    const msgs = await signerConn.collectUntil((m) => m[0] === "EVENT" && m[2].id === last.id);
    expect(msgs.length === 2, `got ${msgs.length} messages instead of 2`);
  },

  async "subscribing during a stream of events neither loses nor repeats any"() {
    const target = newKey();
    const events = Array.from({ length: 90 }, () => rpcEvent(app, target));
    // Several connections, so that events are added by different threads
    const publishers = await Promise.all(Array.from({ length: 6 }, connect));
    const conns = await Promise.all(Array.from({ length: 60 }, connect));

    const received = conns.map(() => []);
    conns.forEach((c, i) => {
      c.ws.addEventListener("message", (ev) => {
        const msg = JSON.parse(String(ev.data));
        if (msg[0] === "EVENT") received[i].push(msg[2].id);
      });
    });

    for (let i = 0; i < events.length; i++) {
      publishers[i % publishers.length].send(["EVENT", events[i]]);
      if (i < conns.length) conns[i].send(["REQ", "sub", inbox(target)]);
      if (i % 5 === 0) await delay(1);
    }
    await delay(500);

    const expected = events.map((e) => e.id).sort().join();
    received.forEach((got, i) => {
      expect(got.sort().join() === expected, `subscriber ${i} got ${got.length} events, ${new Set(got).size} unique`);
    });
  },

  async "stored events respect limit and come newest first"() {
    const target = newKey();
    const client = await connect();
    const events = [-30, -10, -20, 0].map((skew) => rpcEvent(app, target, { skew }));
    for (const event of events) await publish(client, event);

    const msgs = await subscribe(await connect(), { ...inbox(target), limit: 3 }, { ...inbox(target), limit: 1 });
    const got = msgs.filter((m) => m[0] === "EVENT").map((m) => m[2].id);
    expect(got.join() === [events[3], events[1], events[2]].map((e) => e.id).join(), `wrong events or order`);
  },

  async "one IP can't download stored events in a loop, is told so, and can still listen"() {
    const target = newKey();
    const sender = await connectFrom("192.0.2.10");
    for (let i = 0; i < 10; i++) await publish(sender, rpcEvent(app, target, large));

    const client = await connectFrom("192.0.2.11");
    let numEvents = 0;
    let refused;
    for (let i = 0; i < 15 && !refused; i++) {
      const msgs = await subscribe(client, inbox(target));
      if (msgs.at(-1)[0] === "CLOSED") refused = msgs;
      else numEvents += msgs.length - 1;
    }
    expect(refused, "never refused");
    expect(refused.length === 1 && refused[0][2].startsWith("rate-limited:"), `refused REQ got: ${JSON.stringify(refused).slice(0, 80)}`);
    expect(numEvents >= 80 && numEvents % 10 === 0, `downloaded ${numEvents} events`);

    // The refused REQ also closed the subscription it replaced
    await publish(sender, rpcEvent(app, target));
    const live = await subscribe(client, { ...inbox(target), limit: 0 });
    expect(live.length === 1 && live[0][0] === "EOSE", "event delivered to the closed subscription");

    const event = rpcEvent(app, target);
    await publish(sender, event);
    await client.waitFor((m) => m[0] === "EVENT" && m[2].id === event.id);
  },

  async "tolerates clock skew"() {
    const client = await connect();
    for (const skew of [-240, 600]) {
      const ok = await publish(client, rpcEvent(app, signer, { skew }));
      expect(ok[2], `skew of ${skew}s rejected: ${ok[3]}`);
    }
  },

  async "accepts large payloads"() {
    const ok = await publish(await connect(), rpcEvent(app, signer, large));
    expect(ok[2], `large event rejected: ${ok[3]}`);
  },

  async "only accepts kind 24133"() {
    const client = await connect();
    for (const kind of [1, 22242, 24134]) {
      const ok = await publish(client, rpcEvent(app, signer, { kind }));
      expect(!ok[2] && ok[3].startsWith("blocked:"), `kind ${kind} was not blocked`);
    }
  },

  async "can't enumerate who talks to whom"() {
    const manyKeys = Array.from({ length: 101 }, (_, i) => i.toString(16).padStart(64, "0"));
    for (const filter of [{}, { kinds: [24133] }, { kinds: [24133], "#p": manyKeys }]) {
      const [msg] = await subscribe(await connect(), filter);
      expect(msg[0] === "CLOSED", `filter was allowed: ${JSON.stringify(filter).slice(0, 80)}`);
    }

    for (const cmd of [["COUNT", "c", { kinds: [24133] }], ["NEG-OPEN", "n", { kinds: [24133] }, "61"]]) {
      const client = await connect();
      client.send(cmd);
      const reply = await client.nextMessage();
      expect(["CLOSED", "NOTICE"].includes(reply[0]), `${cmd[0]} was allowed`);
    }
  },

  async "requires exactly one recipient"() {
    const client = await connect();
    for (const tags of [[], [["p", app.pub], ["p", signer.pub]]]) {
      const ok = await publish(
        client,
        finalizeEvent({ kind: 24133, created_at: now(), tags, content: "x" }, hexToBytes(app.sec)),
      );
      expect(!ok[2], `${tags.length} recipients accepted`);
    }
  },

  async "strangers can't flood a signer or cut it off from known clients"() {
    const [knownApp, target] = [newKey(), newKey()];
    const appConn = await connectFrom("192.0.2.1");
    await publish(appConn, rpcEvent(knownApp, target));
    await publish(await connectFrom("192.0.2.2"), rpcEvent(target, knownApp));

    const attacker = await connectFrom("192.0.2.3");
    const reason = await floodUntilLimited(attacker, () => rpcEvent(newKey(), target, large), 20);
    expect(reason.startsWith("rate-limited: recipient"), `unexpected reason: ${reason}`);

    const known = await publish(appConn, rpcEvent(knownApp, target, large));
    expect(known[2], `known client was cut off: ${known[3]}`);
    const other = await publish(attacker, rpcEvent(newKey(), newKey(), large));
    expect(other[2], `other signers are affected: ${other[3]}`);
  },

  async "one IP can't flood the relay, but a hosted signer can always reply"() {
    const [client, hostedSigner] = [newKey(), newKey()];
    const clientConn = await connectFrom("198.51.100.1");
    const signerConn = await connectFrom("198.51.100.2");
    const request = await publish(clientConn, rpcEvent(client, hostedSigner, large));
    expect(request[2], `request rejected: ${request[3]}`);

    const reason = await floodUntilLimited(signerConn, () => rpcEvent(newKey(), newKey(), large), 100);
    expect(reason.startsWith("rate-limited: too many messages from your IP"), `unexpected reason: ${reason}`);

    const replies = [];
    for (let i = 0; i < 3; i++) replies.push(await publish(signerConn, rpcEvent(hostedSigner, client, large)));
    expect(replies[0][2] && replies[1][2], "reply was rate limited");
    expect(!replies[2][2], "one request prepaid more than two replies");

    for (let i = 0; i < 500; i++) signerConn.send(["REQ", "flood", inbox(hostedSigner)]);
    const closed = await signerConn.waitFor((m) => m[0] === "CLOSED");
    expect(closed[2].startsWith("rate-limited:"), `unexpected reason: ${closed[2]}`);
  },

  async "a single IP can't prevent a signer from getting new clients"() {
    const target = newKey();
    const attacker = await connectFrom("192.0.2.30");
    for (const options of [large, {}]) {
      const reason = await floodUntilLimited(attacker, () => rpcEvent(newKey(), target, options), 100);
      expect(reason.startsWith("rate-limited: recipient"), `unexpected reason: ${reason}`);
    }

    for (let i = 0; i < 10; i++) {
      const ok = await publish(await connectFrom(`192.0.2.${31 + i}`), rpcEvent(newKey(), target));
      expect(ok[2], `new client was rejected: ${ok[3]}`);
    }
  },

  async "a signer that answers can get any number of new clients"() {
    const hostedSigner = newKey();
    const clientConn = await connectFrom("192.0.2.50");
    const signerConn = await connectFrom("192.0.2.51");

    for (let i = 0; i < 40; i++) {
      const client = newKey();
      const request = await publish(clientConn, rpcEvent(client, hostedSigner, large));
      expect(request[2], `client ${i} was rejected: ${request[3]}`);
      await publish(signerConn, rpcEvent(hostedSigner, client));
    }
  },

  async "one IP can't send rejected events forever"() {
    const duplicate = rpcEvent(newKey(), newKey(), large);
    const rejected = {
      "bad signature": () => ({ ...rpcEvent(app, signer, large), sig: "00".repeat(64) }),
      duplicate: () => duplicate,
      "wrong kind": () => rpcEvent(app, signer, { ...large, kind: 1 }),
    };

    for (const [i, [name, makeEvent]] of Object.entries(rejected).entries()) {
      const client = await connectFrom(`198.51.100.${10 + i}`);
      let count = 0;
      while (!(await publish(client, makeEvent()))[3].startsWith("rate-limited: too many rejected")) {
        expect(++count < 100, `no limit for: ${name}`);
      }
      expect(count > 50, `${name}: limited after only ${count} events`);
    }

    const ok = await publish(await connectFrom("198.51.100.20"), rpcEvent(newKey(), newKey()));
    expect(ok[2], `other IPs are affected: ${ok[3]}`);
  },

  async "events refused by the IP limit can't be resent forever"() {
    const client = await connectFrom("198.51.100.30");
    await floodUntilLimited(client, () => rpcEvent(newKey(), newKey(), large), 100);
    const event = rpcEvent(newKey(), newKey(), large);
    let count = 0;
    while (!(await publish(client, event))[3].startsWith("rate-limited: too many rejected")) {
      expect(++count < 100, "still verifying its signature after 100 times");
    }
  },

  async "unparseable messages stop being answered and logged"() {
    const client = await connectFrom("198.51.100.40");
    for (let i = 0; i < 100; i++) client.ws.send("x".repeat(300_000));
    await subscribe(client, inbox(newKey()));
    await delay(200);
    client.ws.send("x");
    const extra = await client.nextMessage(500).catch(() => null);
    expect(extra === null, `still answered: ${extra}`);
  },

  async "IPv6 limits apply to the whole /64, IPv4-mapped addresses stay separate"() {
    const flood = async (ip) =>
      await floodUntilLimited(await connectFrom(ip), () => rpcEvent(newKey(), newKey(), large), 100);
    const tryFrom = async (ip) => (await publish(await connectFrom(ip), rpcEvent(newKey(), newKey(), large)))[2];

    await flood("2001:db8:0:1::1");
    expect(!(await tryFrom("2001:db8:0:1:ffff::2")), "same /64 has its own budget");
    expect(await tryFrom("2001:db8:0:2::1"), "other /64 is limited");

    await flood("::ffff:203.0.113.1");
    expect(!(await tryFrom("203.0.113.1")), "mapped address has its own budget");
    expect(await tryFrom("::ffff:203.0.113.2"), "other mapped address is limited");
  },

  async "filter that also asks for other kinds still works"() {
    const msgs = await subscribe(await connect(), { ...inbox(signer), kinds: [24133, 24134], limit: 0 });
    expect(msgs.at(-1)[0] === "EOSE", "subscription was closed");
  },

  async "signer can listen for several keys in one filter"() {
    const signerConn = await connect();
    await subscribe(signerConn, { ...inbox(signer, otherSigner), limit: 0 });
    for (const target of [signer, otherSigner]) {
      const event = rpcEvent(app, target);
      await publish(await connect(), event);
      await signerConn.waitFor((m) => m[0] === "EVENT" && m[2].id === event.id);
    }
  },
};

const testsWithTightLimits = {
  async "drops the oldest events when memory is full, but keeps delivering"() {
    const [target, watcher] = [newKey(), await connect()];
    await subscribe(watcher, inbox(target));

    const client = await connectFrom("192.0.2.20");
    const events = Array.from({ length: 6 }, () => rpcEvent(app, target, large));
    for (const event of events) {
      await publish(client, event);
      await watcher.waitFor((m) => m[0] === "EVENT" && m[2].id === event.id);
    }

    const msgs = await subscribe(await connectFrom("192.0.2.21"), inbox(target));
    const got = msgs.filter((m) => m[0] === "EVENT").map((m) => m[2].id).sort();
    expect(got.join() === events.slice(-3).map((e) => e.id).sort().join(), `${got.length} events left instead of the last 3`);
  },

  async "stored events expire, even when dated in the future"() {
    const target = newKey();
    const client = await connect();
    for (const skew of [0, 600]) await publish(client, rpcEvent(app, target, { skew }));
    await delay(3_100);
    const msgs = await subscribe(await connect(), inbox(target));
    expect(msgs.length === 1 && msgs[0][0] === "EOSE", "expired event was served");
  },

  async "an event dated in the future is still a duplicate after it expires"() {
    const client = await connect();
    const event = rpcEvent(app, newKey(), { skew: 600 });
    await publish(client, event);
    await delay(3_100);

    // Expired events are only removed every 9 seconds
    const before = await storedBytes();
    let bytes = before;
    for (let i = 0; i < 60 && bytes >= before; i++) {
      await delay(200);
      bytes = await storedBytes();
    }
    expect(bytes < before, "expired events were never removed");

    const ok = await publish(client, event);
    expect(ok[2] && ok[3].startsWith("duplicate:"), `replay accepted: ${ok}`);
  },
};

const testsUnderPressure = {
  async "a fan-out flood of paused readers stays bounded and doesn't disturb others"() {
    const [v, w] = [newKey(), newKey()];
    const victimIn = await connectFrom("203.0.113.1");
    const victimOut = await connectFrom("203.0.113.2");
    await subscribe(victimIn, inbox(w));

    const [evil, floodKey] = [newKey(), newKey()];
    const attackers = await Promise.all(
      Array.from({ length: 30 }, () => connectFrom("203.0.113.9")),
    );
    for (const a of attackers) a.send(["REQ", "s", { ...inbox(evil), limit: 0 }]);
    await delay(200);
    for (const a of attackers) a.ws._socket.pause();

    const terminationsBefore = await slowClientTerminations();
    const baseline = relayRssMB();
    let peak = baseline;
    const sender = await connectFrom("203.0.113.10");
    await publish(sender, rpcEvent(evil, floodKey)); // so that the strangers limit doesn't stop the flood
    // Linux can buffer several MB per socket before anything is queued in the relay
    for (let i = 0; i < 300; i++) {
      sender.send(["EVENT", rpcEvent(floodKey, evil, { content: "x".repeat(60_000) })]);
      if (i % 4 === 0) {
        await delay(20);
        peak = Math.max(peak, relayRssMB());
      }
    }
    await delay(500);
    peak = Math.max(peak, relayRssMB());

    expect(peak - baseline < 300, `relay grew by ${peak - baseline}MB under the flood`);
    expect((await slowClientTerminations()) > terminationsBefore, "the global cap never shed a backlogged reader");

    const ping = rpcEvent(v, w);
    await publish(victimOut, ping);
    await victimIn.waitFor((m) => m[0] === "EVENT" && m[2].id === ping.id);

    const probe = await connect();
    expect((await subscribe(probe, inbox(newKey()))).at(-1)[0] === "EOSE", "relay stopped answering");
    for (const a of attackers) a.ws.terminate();
  },

  async "bytes queued for a client that closes are counted until they are gone"() {
    await waitForNoBacklog();
    const { client, send } = await connectStalled("203.0.113.30", "203.0.113.31");
    while ((await pendingOutbound()) < 500_000) await send();

    const closed = new Promise((resolve) => client.ws.once("close", resolve));
    client.ws.close();
    await delay(200);
    const whileClosing = await pendingOutbound();
    client.ws._socket.resume();
    await closed;
    await delay(200);

    const afterClose = await pendingOutbound();
    expect(afterClose === 0, `${afterClose} bytes pending after the close`);
    expect(whileClosing >= 500_000, `only ${whileClosing} bytes counted during the close`);
  },

  async "an IP hoarding the outbound budget is cut, not a client that is briefly slow"() {
    await waitForNoBacklog();
    const slow = await connectStalled("203.0.113.40", "203.0.113.41");
    while ((await pendingOutbound()) < 500_000) await slow.send();

    // Each attacking connection has less backlog than the slow client, but together they have more
    const terminationsBefore = await slowClientTerminations();
    const isOverBudget = async () => (await pendingOutbound()) > maxTotalPending || (await slowClientTerminations()) > terminationsBefore;
    const attackers = [];
    while (!(await isOverBudget())) {
      const attacker = await connectStalled("203.0.113.50", `203.0.113.${51 + attackers.length}`);
      attackers.push(attacker);
      const target = (await pendingOutbound()) + 250_000;
      while ((await pendingOutbound()) < target && !(await isOverBudget())) await attacker.send();
    }
    expect(attackers.length > 3, `budget exceeded by ${attackers.length} attacking connections`);

    await slow.send(100);
    slow.client.ws._socket.resume();
    await slow.client.waitFor((m) => m[0] === "EVENT" && m[2].id === slow.sent.at(-1));
    for (const a of attackers) a.client.ws.terminate();
  },
};

// uWS only shares a port between processes on Linux
const canSharePort = process.platform === "linux";

async function testRestart() {
  const oldRelay = await startRelay();
  const oldExit = new Promise((resolve) => oldRelay.once("exit", resolve));
  let newRelay;

  try {
    const signerConn = await connect();
    await subscribe(signerConn, { ...inbox(signer), limit: 0 });
    const closeCode = new Promise((resolve) => signerConn.ws.addEventListener("close", (ev) => resolve(ev.code)));

    if (canSharePort) newRelay = await startRelay();
    oldRelay.kill("SIGUSR1");
    oldRelay.kill("SIGUSR1");

    const code = await Promise.race([closeCode, delay(2_000)]);
    expect(code === 1012, `signer still on the old relay, or closed with another code (${code})`);

    if (!canSharePort) {
      await Promise.race([oldExit, delay(6_000)]);
      newRelay = await startRelay();
    }

    const reconnected = await connect();
    await subscribe(reconnected, { ...inbox(signer), limit: 0 });
    const event = rpcEvent(app, signer);
    await publish(await connect(), event);
    await reconnected.waitFor((m) => m[0] === "EVENT" && m[2].id === event.id);

    expect((await Promise.race([oldExit, delay(6_000, "timeout")])) === 0, "old relay didn't exit cleanly");
  } finally {
    oldRelay.kill("SIGKILL");
    newRelay?.kill("SIGKILL");
  }
}

async function startRelay() {
  const relay = spawn("./bunker-relay", ["--config", cfgPath, "relay"], { stdio: ["ignore", "ignore", "pipe"] });
  let logs = "";
  await new Promise((resolve, reject) => {
    relay.stderr.on("data", (d) => {
      logs = (logs + d).slice(-5_000);
      if (logs.includes("Started websocket server")) resolve();
    });
    relay.once("exit", () => reject(new Error(`relay did not start: ${logs}`)));
  });
  return relay;
}

async function waitForNoBacklog() {
  for (let i = 0; i < 50 && (await pendingOutbound()) !== 0; i++) await delay(100);
  const left = await pendingOutbound();
  expect(left === 0, `${left} bytes still pending from earlier tests`);
}

async function runTests(tests) {
  let failed = 0;

  for (const [name, test] of Object.entries(tests)) {
    try {
      await test();
      console.log(`Pass: ${name}`);
    } catch (e) {
      failed++;
      console.error(`FAIL: ${name}: ${e.message}`);
    }
  }

  return failed;
}

async function main() {
  let conf = readFileSync("./bunker-relay.conf", "utf-8");
  conf = replaceSetting(conf, "port = 7777", `port = ${port}`);
  conf = replaceSetting(conf, "nofiles = 524288", "nofiles = 0");
  writeConfig(conf);

  const relay = spawn("./bunker-relay", ["--config", cfgPath, "relay"], { stdio: "ignore" });
  relayPid = relay.pid;
  let failed = 0;

  try {
    await waitForRelay(wsUrl);

    failed += await runTests(tests);

    conf = replaceSetting(conf, "maxMemoryBytes = 268435456", "maxMemoryBytes = 800000");
    conf = replaceSetting(conf, "ephemeralEventsLifetimeSeconds = 600", "ephemeralEventsLifetimeSeconds = 3");
    writeConfig(conf);
    await delay(3_000);

    failed += await runTests(testsWithTightLimits);

    conf = replaceSetting(conf, "maxTotalPendingOutboundBytes = 268435456", `maxTotalPendingOutboundBytes = ${maxTotalPending}`);
    conf = replaceSetting(conf, "maxMemoryBytes = 800000", "maxMemoryBytes = 268435456");
    conf = replaceSetting(conf, "ephemeralEventsLifetimeSeconds = 3", "ephemeralEventsLifetimeSeconds = 600");
    writeConfig(conf);
    await delay(3_000);

    failed += await runTests(testsUnderPressure);
  } finally {
    relay.kill("SIGTERM");
    await Promise.race([new Promise((resolve) => relay.once("exit", resolve)), delay(2_000)]);
  }

  failed += await runTests({ "graceful restart moves everyone to the new relay": testRestart });

  process.exit(failed ? 1 : 0);
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
