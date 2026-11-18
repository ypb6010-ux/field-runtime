import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import test from "node:test";
import ts from "typescript";

async function load(relative) {
  const url = new URL(relative, import.meta.url);
  const source = await readFile(url, "utf8");
  const { outputText } = ts.transpileModule(source, {
    compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.ESNext },
  });
  return import(`data:text/javascript;base64,${Buffer.from(outputText).toString("base64")}`);
}

test("a late HTTP snapshot cannot replace a newer WS sample", async () => {
  const { isNewerPoint } = await load("../src/app/liveFreshness.ts");
  assert.equal(isNewerPoint({ revision: 10, ts: 100 }, { revision: 11, ts: 101 }), false);
  assert.equal(isNewerPoint({ revision: 11, ts: 102 }, { revision: 11, ts: 101 }), false);
  assert.equal(isNewerPoint({ revision: 12, ts: 100 }, { revision: 11, ts: 101 }), true);
});

test("non-JSON 401 invalidates only the session used by that request", async () => {
  const stored = new Map();
  globalThis.sessionStorage = {
    getItem: (key) => stored.get(key),
    setItem: (key, value) => stored.set(key, value),
    removeItem: (key) => stored.delete(key),
  };
  const window = new EventTarget();
  window.setTimeout = setTimeout;
  window.clearTimeout = clearTimeout;
  globalThis.window = window;
  let invalidations = 0;
  window.addEventListener("field-console:unauthorized", () => ++invalidations);
  const { apiGet, getToken, setToken } = await load("../src/app/api.ts");
  const unauthorized = () => new Response("<html>login required</html>", { status: 401 });
  globalThis.fetch = async () => unauthorized();
  setToken("old");
  await assert.rejects(apiGet("/data/latest"), { status: 401 });
  assert.equal(getToken(), "");
  assert.equal(invalidations, 1);
  setToken("old");
  globalThis.fetch = async () => {
    setToken("new");
    return unauthorized();
  };
  await assert.rejects(apiGet("/data/latest"), { status: 401 });
  assert.equal(getToken(), "new");
  assert.equal(invalidations, 1);
});
