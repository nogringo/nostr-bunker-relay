import { spawnSync } from "node:child_process";
import { mkdirSync, rmSync, writeFileSync } from "node:fs";
import path from "node:path";
import { buildEvent } from "./events.js";
import ids from "./dummyIds.json" with { type: "json" };

let ts = 1_700_000_000;

export function runStrfry(args, opts = {}) {
  const res = spawnSync("./strfry", args, {
    encoding: "utf-8",
    ...opts,
  });
  if (res.error) throw res.error;
  return res;
}

export function cleanDb(dir) {
  rmSync(dir, { recursive: true, force: true });
  mkdirSync(dir, { recursive: true });
}

export function writeConfig(config, configPath) {
  mkdirSync(path.dirname(configPath), { recursive: true });
  writeFileSync(configPath, config.trim() + "\n", "utf-8");
}

export function addEvent(configPath, evInput) {
  const event = buildEvent({
    sec: ids[evInput.from ?? 0].sec,
    pub: ids[evInput.from ?? 0].pub,
    content: evInput.content ?? "",
    kind: evInput.kind ?? 1,
    tags: evInput.tags ?? [],
    created_at: evInput.created_at ?? ts++,
  });

  const res = runStrfry(["--config", configPath, "import", "--no-verify"], {
    input: JSON.stringify(event) + "\n",
    stdio: ["pipe", "ignore", "pipe"],
  });

  if (res.status !== 0) {
    throw new Error(`import failed: ${res.stderr}`);
  }

  if (process.env.DUMP_EVENTS) {
    console.log(event);
  }

  return event;
}
