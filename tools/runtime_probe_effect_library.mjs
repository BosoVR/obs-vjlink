import { createHash } from "node:crypto";
import { readFile, readdir } from "node:fs/promises";

const configPath = `${process.env.APPDATA}\\obs-studio\\plugin_config\\obs-websocket\\config.json`;
const config = JSON.parse(await readFile(configPath, "utf8"));
const url = `ws://127.0.0.1:${config.server_port || 4455}`;
const password = config.server_password || "";
const metadataRoot = new URL("../effects_meta/", import.meta.url);
const logsRoot = `${process.env.APPDATA}\\obs-studio\\logs`;
const activationTimeoutMs = Number(process.env.VJLINK_EFFECT_ACTIVATION_TIMEOUT_MS || 35000);

const sha256Base64 = (text) =>
  createHash("sha256").update(text, "utf8").digest("base64");
const delay = (milliseconds) => new Promise((resolve) => setTimeout(resolve, milliseconds));

const metadataNames = await readdir(metadataRoot, { recursive: true });
const effectIds = [];
for (const name of metadataNames.filter((value) => value.endsWith(".json"))) {
  const text = await readFile(new URL(name.replaceAll("\\", "/"), metadataRoot), "utf8");
  const metadata = JSON.parse(text.replace(/^\uFEFF/, ""));
  const id = metadata.effect_id || metadata.id;
  if (id && !effectIds.includes(id)) effectIds.push(id);
}

const requestedEffectIds = process.argv.slice(2);
if (requestedEffectIds.length) {
  const unknown = requestedEffectIds.filter((id) => !effectIds.includes(id));
  if (unknown.length) throw new Error(`Unknown effect id(s): ${unknown.join(", ")}`);
  effectIds.splice(0, effectIds.length, ...requestedEffectIds);
}

const logNames = (await readdir(logsRoot)).filter((name) => name.endsWith(".txt")).sort();
if (!logNames.length) throw new Error(`No OBS log found below ${logsRoot}`);
const logPath = `${logsRoot}\\${logNames.at(-1)}`;

const ws = new WebSocket(url);
const pending = new Map();
let requestNumber = 0;

const connected = new Promise((resolve, reject) => {
  const timer = setTimeout(() => reject(new Error("OBS WebSocket connection timed out")), 10000);
  ws.addEventListener("error", () => reject(new Error("OBS WebSocket connection failed")));
  ws.addEventListener("message", (event) => {
    const message = JSON.parse(String(event.data));
    if (message.op === 0) {
      const identify = { rpcVersion: 1 };
      if (message.d?.authentication) {
        const secret = sha256Base64(password + message.d.authentication.salt);
        identify.authentication = sha256Base64(secret + message.d.authentication.challenge);
      }
      ws.send(JSON.stringify({ op: 1, d: identify }));
    } else if (message.op === 2) {
      clearTimeout(timer);
      resolve();
    } else if (message.op === 7) {
      const entry = pending.get(message.d.requestId);
      if (entry) {
        pending.delete(message.d.requestId);
        entry.resolve(message.d);
      }
    }
  });
});

const vendorRequest = (requestType, requestData = {}) => {
  const requestId = `library_probe_${++requestNumber}`;
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      pending.delete(requestId);
      reject(new Error(`${requestType} response timed out`));
    }, 5000);
    pending.set(requestId, {
      resolve: (value) => {
        clearTimeout(timer);
        resolve(value);
      },
    });
    ws.send(JSON.stringify({
      op: 6,
      d: {
        requestType: "CallVendorRequest",
        requestId,
        requestData: { vendorName: "obs-vjlink", requestType, requestData },
      },
    }));
  });
};

const responsePayload = (response) => response.responseData?.responseData || {};
const getState = async () => responsePayload(await vendorRequest("GetState"));

await connected;
const initialState = await getState();
const originalEffect = initialState.effect_id || "";
let shaderErrorCount = Number(initialState.shader_error_count || 0);
const failures = [];

console.log(`Probing ${effectIds.length} effects; restoring '${originalEffect || "none"}' afterwards.`);
try {
  for (const effectId of effectIds) {
    const logBefore = await readFile(logPath, "utf8");
    const setResponse = await vendorRequest("SetEffect", { effect_id: effectId, quantize: 0 });
    if (!setResponse.requestStatus?.result || responsePayload(setResponse).success === false) {
      failures.push(`${effectId}: SetEffect rejected`);
      console.log(`FAIL ${effectId}: SetEffect rejected`);
      continue;
    }

    let state = {};
    const deadline = Date.now() + activationTimeoutMs;
    do {
      await delay(100);
      state = await getState();
    } while (state.effect_id !== effectId && Date.now() < deadline);

    await delay(250);
    state = await getState();
    const newLogText = (await readFile(logPath, "utf8")).slice(logBefore.length);
    const nextErrorCount = Number(state.shader_error_count || 0);
    if (state.effect_id !== effectId) {
      failures.push(`${effectId}: did not become active`);
      console.log(`FAIL ${effectId}: did not become active`);
    } else if (nextErrorCount > shaderErrorCount) {
      const messages = (state.shader_errors || []).map((entry) => entry.msg).join(" | ");
      failures.push(`${effectId}: shader compile error: ${messages}`);
      console.log(`FAIL ${effectId}: shader compile error`);
    } else if (/Invalid constant data size given to shader|Not all shader parameters were set/i.test(newLogText)) {
      failures.push(`${effectId}: D3D parameter binding warning`);
      console.log(`FAIL ${effectId}: D3D parameter binding warning`);
    } else {
      console.log(`PASS ${effectId}`);
    }
    shaderErrorCount = nextErrorCount;
  }
} finally {
  await vendorRequest("SetEffect", { effect_id: originalEffect, quantize: 0 });
  await delay(300);
  ws.close();
}

if (failures.length) {
  console.error(`\n${failures.length} runtime effect probe failure(s):`);
  for (const failure of failures) console.error(`- ${failure}`);
  process.exitCode = 1;
} else {
  console.log(`\nAll ${effectIds.length} effects activated without new shader compile errors.`);
}
