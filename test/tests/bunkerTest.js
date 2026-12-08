import os from "node:os";
import path from "node:path";
import { spawn } from "node:child_process";
import { readFileSync } from "node:fs";
import { setTimeout as delay } from "node:timers/promises";
import { finalizeEvent, generateSecretKey, getPublicKey } from "@nostr/tools";
import WebSocket from "ws";
import { openWebSocket, waitForRelay, WsClient } from "../utils/websocketClient.js";
import { addEvent, cleanDb, writeConfig } from "../utils/relay.js";
import { bytesToHex, hexToBytes } from "../utils/events.js";
import ids from "../utils/dummyIds.json" with { type: "json" };

// Runs against the shipped strfry.conf, so that config regressions are caught too.

const workDir = path.join(os.tmpdir(), "strfry-bunker-tests");
const dbDir = path.join(workDir, "db");
const cfgPath = path.join(workDir, "bunker.conf");
const port = 40554;
const wsUrl = `ws://127.0.0.1:${port}`;

const [app, signer, otherSigner] = ids;
const sleepingSigner = { pub: "ab".repeat(32) };
const now = () => Math.floor(Date.now() / 1000);

function expect(cond, msg) {
  if (!cond) throw new Error(msg);
}

function replaceSetting(conf, from, to) {
  expect(conf.includes(from), `strfry.conf does not contain: ${from}`);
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

  async "expired request is not served, even as the last event in the DB"() {
    addEvent(cfgPath, {
      kind: 24133,
      tags: [["p", sleepingSigner.pub]],
      created_at: now() - 3600,
    });
    const msgs = await subscribe(await connect(), inbox(sleepingSigner));
    expect(msgs.length === 1 && msgs[0][0] === "EOSE", "stale request was served");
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

async function main() {
  cleanDb(dbDir);

  let conf = readFileSync("./strfry.conf", "utf-8");
  conf = replaceSetting(conf, 'db = "./strfry-db/"', `db = "${dbDir}/"`);
  conf = replaceSetting(conf, "port = 7777", `port = ${port}`);
  conf = replaceSetting(conf, "nofiles = 524288", "nofiles = 0");
  writeConfig(conf, cfgPath);

  const relay = spawn("./strfry", ["--config", cfgPath, "relay"], { stdio: "ignore" });
  let failed = 0;

  try {
    await waitForRelay(wsUrl);

    for (const [name, test] of Object.entries(tests)) {
      try {
        await test();
        console.log(`Pass: ${name}`);
      } catch (e) {
        failed++;
        console.error(`FAIL: ${name}: ${e.message}`);
      }
    }
  } finally {
    relay.kill("SIGTERM");
    await Promise.race([new Promise((resolve) => relay.once("exit", resolve)), delay(2_000)]);
  }

  process.exit(failed ? 1 : 0);
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
