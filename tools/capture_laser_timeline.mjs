import { createHash } from "node:crypto";
import { mkdir, readFile, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";

const configPath = `${process.env.APPDATA}\\obs-studio\\plugin_config\\obs-websocket\\config.json`;
const config = JSON.parse(await readFile(configPath, "utf8"));
const url = `ws://127.0.0.1:${config.server_port || 4455}`;
const password = config.server_password || "";
const outputDirectory = join(tmpdir(), `vjlink-laser-timeline-${Date.now()}`);
await mkdir(outputDirectory, { recursive: true });

const sha256Base64 = (text) =>
  createHash("sha256").update(text, "utf8").digest("base64");
const delay = (milliseconds) => new Promise((resolve) => setTimeout(resolve, milliseconds));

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

const request = (requestType, requestData = {}) => {
  const requestId = `laser_timeline_${++requestNumber}`;
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      pending.delete(requestId);
      reject(new Error(`${requestType} response timed out`));
    }, 10000);
    pending.set(requestId, {
      resolve: (value) => {
        clearTimeout(timer);
        if (!value.requestStatus?.result) {
          reject(new Error(`${requestType} failed: ${value.requestStatus?.comment || "unknown error"}`));
          return;
        }
        resolve(value.responseData || {});
      },
    });
    ws.send(JSON.stringify({ op: 6, d: { requestType, requestId, requestData } }));
  });
};

const vendorRequest = async (requestType, requestData = {}) => {
  const response = await request("CallVendorRequest", {
    vendorName: "obs-vjlink",
    requestType,
    requestData,
  });
  return response.responseData || {};
};

await connected;
const initialState = await vendorRequest("GetState");
const originalEffect = initialState.effect_id || "";

try {
  await vendorRequest("SetEffect", { effect_id: "laser_fan_rig_3d", quantize: 0 });
  const activationDeadline = Date.now() + 35000;
  let state;
  do {
    await delay(100);
    state = await vendorRequest("GetState");
  } while (state.effect_id !== "laser_fan_rig_3d" && Date.now() < activationDeadline);
  if (state.effect_id !== "laser_fan_rig_3d") {
    throw new Error("Laser Fan Rig did not become active within 35 seconds");
  }

  const activatedAt = Date.now();
  for (const second of [0.5, 6, 12]) {
    const remaining = activatedAt + second * 1000 - Date.now();
    if (remaining > 0) await delay(remaining);

    const screenshot = await request("GetSourceScreenshot", {
      sourceName: "VJLink Compositor",
      imageFormat: "png",
      imageWidth: 640,
      imageHeight: 360,
    });
    const encoded = screenshot.imageData?.split(",", 2)[1];
    if (!encoded) throw new Error(`OBS returned no screenshot at t=${second}s`);

    const image = Buffer.from(encoded, "base64");
    const path = join(outputDirectory, `laser-${String(second).replace(".", "_")}s.png`);
    await writeFile(path, image);
    console.log(`${second}|${path}|${image.length}|${createHash("sha256").update(image).digest("hex")}`);
  }
} finally {
  await vendorRequest("SetEffect", { effect_id: originalEffect, quantize: 0 });
  await delay(300);
  ws.close();
}
