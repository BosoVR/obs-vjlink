import { createHash } from "node:crypto";
import { mkdir, readFile, writeFile } from "node:fs/promises";
import { join } from "node:path";

const cfg = JSON.parse(await readFile(`${process.env.APPDATA}\\obs-studio\\plugin_config\\obs-websocket\\config.json`, "utf8"));
const ws = new WebSocket(`ws://127.0.0.1:${cfg.server_port || 4455}`);
const digest = (value) => createHash("sha256").update(value, "utf8").digest("base64");
const pending = new Map();
let sequence = 0;
const connected = new Promise((resolve, reject) => {
  const timeout = setTimeout(() => reject(new Error("OBS WebSocket unavailable")), 10000);
  ws.addEventListener("error", () => reject(new Error("OBS WebSocket unavailable")));
  ws.addEventListener("message", (event) => {
    const message = JSON.parse(String(event.data));
    if (message.op === 0) {
      const identify = { rpcVersion: 1 };
      if (message.d?.authentication) {
        const secret = digest((cfg.server_password || "") + message.d.authentication.salt);
        identify.authentication = digest(secret + message.d.authentication.challenge);
      }
      ws.send(JSON.stringify({ op: 1, d: identify }));
    } else if (message.op === 2) {
      clearTimeout(timeout);
      resolve();
    } else if (message.op === 7) {
      const item = pending.get(message.d.requestId);
      if (item) {
        pending.delete(message.d.requestId);
        item(message.d);
      }
    }
  });
});
function request(requestType, requestData = {}) {
  const requestId = `halo_capture_${++sequence}`;
  return new Promise((resolve, reject) => {
    const timeout = setTimeout(() => {
      pending.delete(requestId);
      reject(new Error(`${requestType} timed out`));
    }, 10000);
    pending.set(requestId, (response) => {
      clearTimeout(timeout);
      if (!response.requestStatus?.result) reject(new Error(`${requestType}: ${response.requestStatus?.comment}`));
      else resolve(response.responseData || {});
    });
    ws.send(JSON.stringify({ op: 6, d: { requestType, requestId, requestData } }));
  });
}
const vendor = async (requestType, requestData = {}) =>
  (await request("CallVendorRequest", { vendorName: "obs-vjlink", requestType, requestData })).responseData || {};
const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
await connected;
const debugParamArg = process.argv.find((arg) => arg.startsWith("--set-halo-param="));
if (debugParamArg) {
  const match = /^--set-halo-param=(data_corruption_amount|grain_glitch_amount):([0-9.]+)$/.exec(debugParamArg);
  if (!match || !Number.isFinite(Number(match[2])) || Number(match[2]) < 0 || Number(match[2]) > 2)
    throw new Error("--set-halo-param requires a supported layer control from 0 to 2");
  const result = await vendor("SetParam", {
    param: match[1], value: Number(match[2]), chain_index: 0,
  });
  if (result.success === false) throw new Error(`SetParam rejected: ${result.error || "unknown"}`);
  console.log(`${match[1]}=${match[2]}`);
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--inspect-obs-output")) {
  const record = await request("GetRecordStatus");
  const stream = await request("GetStreamStatus");
  console.log(`record_active=${record.outputActive === true} stream_active=${stream.outputActive === true}`);
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--verify-upload-persistence")) {
  const name = "VJLink Compositor";
  const before = ((await request("GetInputSettings", { inputName: name })).inputSettings || {}).logo_mesh_path || "";
  const fixture = await readFile(new URL("../halo-frame-study/logo-runtime-fixture.vjmesh", import.meta.url));
  try {
    const response = await fetch("http://localhost:8088/api/logo-mesh", {
      method: "POST",
      headers: { Origin: "http://localhost:8088", "Content-Type": "application/octet-stream" },
      body: fixture,
      signal: AbortSignal.timeout(15000),
    });
    const uploaded = await response.json();
    if (response.status !== 200 || !uploaded.success || !uploaded.path)
      throw new Error(`Logo upload failed: ${JSON.stringify(uploaded)}`);
    let actual = "";
    for (let i = 0; i < 40; i++) {
      await wait(100);
      actual = ((await request("GetInputSettings", { inputName: name })).inputSettings || {}).logo_mesh_path || "";
      if (actual === uploaded.path) break;
    }
    console.log(`uploaded=${JSON.stringify(uploaded.path)} source_property=${JSON.stringify(actual)}`);
    if (actual !== uploaded.path)
      throw new Error("One-click upload did not persist the logo path on the OBS compositor source");
  } finally {
    await request("SetInputSettings", {
      inputName: name, inputSettings: { logo_mesh_path: before }, overlay: true,
    });
    await vendor("SetLogoMesh", { path: before });
  }
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--inspect-halo-text")) {
  const settings = (await request("GetInputSettings", {
    inputName: "VJLink Compositor",
  })).inputSettings || {};
  const values = settings._vjlink_values_screen_ring || {};
  for (let lane = 1; lane <= 4; lane++) {
    const codes = Array.from({ length: 12 }, (_, i) =>
      Number(values[`ep_ring${lane}_char_${i}`] || 0));
    console.log(`ring${lane}_codes=${codes.join(",")}`);
  }
  console.log(`source_effect=${settings.effect || "<none>"}`);
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--inspect-halo-flat")) {
  const settings = (await request("GetInputSettings", {
    inputName: "VJLink Compositor",
  })).inputSettings || {};
  const names = ["screen_count", "screen_text_scale", "ring_text_active",
    "ring_text_mode", "main_text", "screen_orbit_speed", "screen_tilt",
    "ring1_char_0", "ring1_char_1", "ring1_char_2", "ring1_char_3",
    "data_corruption_amount", "grain_glitch_amount", "ring_audio_band",
    "ring_audio_response", "logo_audio_brightness"];
  for (const name of names)
    console.log(`${name}: flat=${JSON.stringify(settings[`ep_${name}`])} nested=${JSON.stringify(settings._vjlink_values_screen_ring?.[`ep_${name}`])}`);
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--reapply-current-settings")) {
  const name = "VJLink Compositor";
  const before = (await request("GetInputSettings", { inputName: name })).inputSettings || {};
  if (before.effect !== "screen_ring")
    throw new Error("Reapply test requires Halo selected in OBS");
  await request("SetInputSettings", {
    inputName: name,
    inputSettings: { effect: before.effect },
    overlay: true,
  });
  const after = (await request("GetInputSettings", { inputName: name })).inputSettings || {};
  if (after.effect !== before.effect || after.logo_mesh_path !== before.logo_mesh_path)
    throw new Error("Reapply changed effect or logo settings");
  console.log("reapplied_same_effect_property=true");
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--inspect-halo-motion")) {
  const settings = (await request("GetInputSettings", {
    inputName: "VJLink Compositor",
  })).inputSettings || {};
  const values = settings._vjlink_values_screen_ring || {};
  for (const name of ["screen_orbit_speed", "screen_y_motion", "screen_swing", "ring_speed", "screen_count", "screen_tilt", "screen_depth", "ring_text_active", "ring_text_mode", "screen_text_scale", "glitch_amount", "smoke", "mono_contrast", "logo_size"]) {
    console.log(`${name}=${values[`ep_${name}`] ?? "<default>"}`);
  }
  console.log(`effect=${settings.effect || "<none>"} logo_mesh=${settings.logo_mesh_path || "<none>"}`);
  ws.close();
  process.exit(0);
}
const orbitPropertyArg = process.argv.find((arg) => arg.startsWith("--orbit-property="));
if (orbitPropertyArg) {
  const expected = Number(orbitPropertyArg.slice("--orbit-property=".length));
  if (!Number.isFinite(expected) || Math.abs(expected) > 2)
    throw new Error("--orbit-property must be a finite speed from -2 to 2");
  const name = "VJLink Compositor";
  const before = (await request("GetInputSettings", { inputName: name })).inputSettings || {};
  const values = before._vjlink_values_screen_ring || {};
  const previous = Number(values.ep_screen_orbit_speed ?? 0.45);
  if (Math.abs(previous - 0.45) > 0.001 && Math.abs(previous - expected) > 0.001)
    throw new Error(`Refusing to replace a custom orbit speed: ${previous}`);
  if (Math.abs(previous - expected) > 0.001)
    await request("SetInputSettings", {
      inputName: name,
      inputSettings: { _vjlink_values_screen_ring: { ...values, ep_screen_orbit_speed: expected } },
      overlay: true,
    });
  const after = (await request("GetInputSettings", { inputName: name })).inputSettings || {};
  const actual = Number(after._vjlink_values_screen_ring?.ep_screen_orbit_speed);
  if (Math.abs(actual - expected) > 0.001 || after.effect !== before.effect ||
      after.logo_mesh_path !== before.logo_mesh_path)
    throw new Error("Orbit persistence changed unrelated OBS source settings");
  console.log(`orbit_property=${actual} effect=${after.effect || "<none>"} logo_mesh=${after.logo_mesh_path || "<none>"}`);
  ws.close();
  process.exit(0);
}
const logoPropertyArg = process.argv.find((arg) => arg.startsWith("--logo-property="));
if (logoPropertyArg) {
  const name = "VJLink Compositor";
  const expected = logoPropertyArg.slice("--logo-property=".length);
  const verifyOnly = process.argv.includes("--verify-logo-property");
  if (!verifyOnly) {
    await request("SetInputSettings", {
      inputName: name, inputSettings: { logo_mesh_path: expected }, overlay: true,
    });
  }
  let actual = "";
  for (let i = 0; i < 30; i++) {
    const settings = (await request("GetInputSettings", { inputName: name })).inputSettings || {};
    actual = settings.logo_mesh_path || "";
    if (actual === expected) break;
    await wait(100);
  }
  console.log(`logo_property=${JSON.stringify(actual)} verified=${actual === expected}`);
  if (actual !== expected) throw new Error("Logo mesh source property mismatch");
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--remove-runtime-probe")) {
  const name = "VJLink Runtime Probe 25328";
  const inputs = (await request("GetInputList")).inputs || [];
  const probe = inputs.find((item) => item.inputName === name);
  if (!probe) {
    console.log("runtime_probe=already_absent");
  } else {
    if (probe.inputKind !== "vjlink_compositor_source")
      throw new Error("Runtime probe name belongs to a different source kind");
    const items = (await request("GetSceneItemList", { sceneName: "DJ" })).sceneItems || [];
    const sceneItem = items.find((item) => item.sourceName === name);
    if (!sceneItem || sceneItem.sceneItemEnabled)
      throw new Error("Runtime probe is not an inactive DJ scene item");
    await request("RemoveInput", { inputName: name });
    let after;
    for (let i = 0; i < 30; i++) {
      await wait(100);
      after = (await request("GetInputList")).inputs || [];
      if (!after.some((item) => item.inputName === name)) break;
    }
    if (after.some((item) => item.inputName === name))
      throw new Error("Runtime probe remained after removal");
    console.log("runtime_probe=removed");
  }
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--disable-visible-vjlink-filters")) {
  const owners = ["Bild", "Bild 2"];
  const changed = [];
  for (const owner of owners) {
    const filters = (await request("GetSourceFilterList", { sourceName: owner })).filters || [];
    const target = filters.find((filter) => filter.filterName === "VJLink FX");
    if (!target || target.filterKind !== "vjlink_effect_filter")
      throw new Error(`Expected VJLink FX filter missing on ${owner}`);
    if (target.filterEnabled) {
      await request("SetSourceFilterEnabled", {
        sourceName: owner, filterName: target.filterName, filterEnabled: false,
      });
      changed.push(owner);
    }
  }
  for (const owner of owners) {
    let target;
    for (let i = 0; i < 30; i++) {
      await wait(100);
      const filters = (await request("GetSourceFilterList", { sourceName: owner })).filters || [];
      target = filters.find((filter) => filter.filterName === "VJLink FX");
      if (target && !target.filterEnabled) break;
    }
    if (!target || target.filterEnabled)
      throw new Error(`VJLink FX filter remained enabled on ${owner}`);
  }
  console.log(`disabled_visible_filters=${changed.join(",") || "already_disabled"}`);
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--diagnose-only")) {
  const state = await vendor("GetState");
  const inputs = (await request("GetInputList")).inputs || [];
  console.log(`vjlink_active_effect=${state.effect_id || "<none>"} inputs=${inputs.length}`);
  const program = await request("GetCurrentProgramScene");
  const sceneName = program.currentProgramSceneName || "";
  if (sceneName) {
    const items = (await request("GetSceneItemList", { sceneName })).sceneItems || [];
    console.log(`program_scene=${JSON.stringify(sceneName)} visible_items=${items.filter((item) => item.sceneItemEnabled).map((item) => item.sourceName).join(" | ")}`);
  }
  for (const input of inputs) {
    if (input.inputKind === "vjlink_compositor_source") {
      const settings = (await request("GetInputSettings", { inputName: input.inputName })).inputSettings || {};
      console.log(`compositor=${JSON.stringify(input.inputName)} source_effect=${settings.effect || "<none>"}`);
    }
    const filters = (await request("GetSourceFilterList", { sourceName: input.inputName })).filters || [];
    for (const filter of filters) {
      if (filter.filterKind === "vjlink_effect_filter")
        console.log(`filter_owner=${JSON.stringify(input.inputName)} filter=${JSON.stringify(filter.filterName)} enabled=${filter.filterEnabled} effect=${filter.filterSettings?.effect || "<none>"}`);
    }
  }
  const diagnosticDir = new URL("../halo-frame-study/diagnostics/", import.meta.url);
  await mkdir(diagnosticDir, { recursive: true });
  for (const sourceName of ["VJLink Compositor", "Bild 2", sceneName].filter(Boolean)) {
    const shot = await request("GetSourceScreenshot", {
      sourceName, imageFormat: "png", imageWidth: 600, imageHeight: 338,
    });
    const encoded = shot.imageData?.split(",", 2)[1];
    if (!encoded) continue;
    const path = new URL(`${sourceName.replace(/[^a-z0-9]+/gi, "-")}.png`, diagnosticDir);
    await writeFile(path, Buffer.from(encoded, "base64"));
    console.log(`snapshot=${path.pathname}`);
  }
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--clear-visible-selection")) {
  const name = "VJLink Compositor";
  const before = (await request("GetInputSettings", { inputName: name })).inputSettings || {};
  const dir = new URL("../halo-frame-study/diagnostics/", import.meta.url);
  await mkdir(dir, { recursive: true });
  await writeFile(new URL("before-clear-selection.json", dir), JSON.stringify({
    inputName: name,
    effect: before.effect || "",
    transparent_bg: before.transparent_bg === true,
  }, null, 2));
  await request("SetInputSettings", {
    inputName: name,
    inputSettings: { effect: "" },
    overlay: true,
  });
  const cleared = await vendor("SetEffect", { effect_id: "", quantize: 0 });
  if (cleared.success === false) throw new Error("VJLink effect clear was rejected");
  const deadline = Date.now() + 5000;
  let current;
  do {
    await wait(100);
    current = await vendor("GetState");
  } while (current.effect_id && Date.now() < deadline);
  const source = (await request("GetInputSettings", { inputName: name })).inputSettings || {};
  console.log(`effect=${current.effect_id || "<none>"} source_effect=${source.effect || "<none>"} transparent_bg=${source.transparent_bg === true}`);
  if (current.effect_id || source.effect) throw new Error("Effect remained selected after clear");
  const shot = await request("GetSourceScreenshot", {
    sourceName: "DJ", imageFormat: "png", imageWidth: 600, imageHeight: 338,
  });
  const encoded = shot.imageData?.split(",", 2)[1];
  if (encoded) {
    const path = new URL("DJ-after-clear.png", dir);
    await writeFile(path, Buffer.from(encoded, "base64"));
    console.log(`snapshot=${path.pathname}`);
  }
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--exercise-effect-clear")) {
  const name = "VJLink Compositor";
  const readEffect = async () => ({
    state: (await vendor("GetState")).effect_id || "",
    source: ((await request("GetInputSettings", { inputName: name })).inputSettings || {}).effect || "",
  });
  const before = await readEffect();
  if (before.state || before.source)
    throw new Error(`Expected no effect before test: ${JSON.stringify(before)}`);
  try {
    await vendor("SetEffect", { effect_id: "spectrum_radial", quantize: 0 });
    let selected;
    for (let i = 0; i < 50; i++) {
      await wait(100);
      selected = await readEffect();
      if (selected.state === "spectrum_radial" && selected.source === "spectrum_radial") break;
    }
    console.log(`selected=${JSON.stringify(selected)}`);
    if (selected.state !== "spectrum_radial" || selected.source !== "spectrum_radial")
      throw new Error("Selected effect did not sync to OBS source settings");
  } finally {
    await vendor("SetEffect", { effect_id: "", quantize: 0 });
    let cleared;
    for (let i = 0; i < 50; i++) {
      await wait(100);
      cleared = await readEffect();
      if (!cleared.state && !cleared.source) break;
    }
    console.log(`cleared=${JSON.stringify(cleared)}`);
    if (cleared.state || cleared.source)
      throw new Error("Cleared effect did not sync to OBS source settings");
  }
  ws.close();
  process.exit(0);
}
const original = await vendor("GetState");
const originalEffect = original.effect_id || "";
if (process.argv.includes("--capture-logo-orientation")) {
  if (originalEffect) throw new Error("Logo orientation capture requires no active effect");
  const source = (await request("GetInputSettings", {
    inputName: "VJLink Compositor",
  })).inputSettings || {};
  if (!source.logo_mesh_path) throw new Error("No approved 3D logo mesh selected");
  const output = new URL("../halo-frame-study/approved-boso-logo-orientation.png", import.meta.url);
  try {
    await vendor("SetEffect", { effect_id: "logo_extrude_3d", quantize: 0 });
    for (let i = 0; i < 50; i++) {
      if ((await vendor("GetState")).effect_id === "logo_extrude_3d") break;
      await wait(100);
    }
    if ((await vendor("GetState")).effect_id !== "logo_extrude_3d")
      throw new Error("Logo Extrude 3D did not activate");
    await wait(400);
    const screenshot = await request("GetSourceScreenshot", {
      sourceName: "VJLink Compositor", imageFormat: "png",
      imageWidth: 1200, imageHeight: 675,
    });
    const encoded = screenshot.imageData?.split(",", 2)[1];
    if (!encoded) throw new Error("OBS returned no logo screenshot");
    await writeFile(output, Buffer.from(encoded, "base64"));
    console.log(`logo_orientation_capture=${output.pathname}`);
  } finally {
    await vendor("SetEffect", { effect_id: "", quantize: 0 });
  }
  let after = {};
  for (let i = 0; i < 50; i++) {
    after = (await request("GetInputSettings", {
      inputName: "VJLink Compositor",
    })).inputSettings || {};
    if (!after.effect && (await vendor("GetState")).effect_id === "") break;
    await wait(100);
  }
  if (after.effect || after.logo_mesh_path !== source.logo_mesh_path)
    throw new Error("Logo orientation capture did not restore source settings");
  ws.close();
  process.exit(0);
}
if (process.argv.includes("--verify-only")) {
  const source = (await request("GetInputSettings", {
    inputName: "VJLink Compositor",
  })).inputSettings || {};
  console.log(`effect=${originalEffect} source_effect=${source.effect || ""} transparent_bg=${source.transparent_bg === true} mesh_property=${source.logo_mesh_path || ""} ring1_first=${source._vjlink_values_screen_ring?.ep_ring1_char_0 ?? "unknown"}`);
  ws.close();
  process.exit(0);
}
const gifLook = process.argv.includes("--gif-look");
const ringsArg = process.argv.find((arg) => arg.startsWith("--rings="));
const ringsOverride = ringsArg ? Number(ringsArg.slice(8)) : 0;
if (ringsArg && (!Number.isInteger(ringsOverride) || ringsOverride < 1 || ringsOverride > 5))
  throw new Error("--rings must be an integer from 1 to 5");
const textArg = process.argv.find((arg) => arg.startsWith("--text="));
const customWord = textArg ? textArg.slice(7).toUpperCase().replace(/[^A-Z0-9 ?]/g, "").slice(0, 12) : "";
if (textArg && !customWord) throw new Error("--text requires a supported nonempty name");
const customLook = gifLook || !!customWord;
const meshPath = process.argv.find((arg) => arg.startsWith("--mesh="))?.slice(7) || "";
const meshViaProperty = process.argv.includes("--mesh-property");
const orbitArg = process.argv.find((arg) => arg.startsWith("--orbit="));
const orbitOverride = orbitArg ? Number(orbitArg.slice("--orbit=".length)) : null;
if (orbitArg && (!Number.isFinite(orbitOverride) || Math.abs(orbitOverride) > 2))
  throw new Error("--orbit must be a finite speed from -2 to 2");
const textScaleArg = process.argv.find((arg) => arg.startsWith("--text-scale="));
const textScaleOverride = textScaleArg ? Number(textScaleArg.slice("--text-scale=".length)) : null;
if (textScaleArg && (!Number.isFinite(textScaleOverride) || textScaleOverride < 0.35 || textScaleOverride > 2.25))
  throw new Error("--text-scale must be from 0.35 to 2.25");
const savedSourceSettings = meshViaProperty
  ? (await request("GetInputSettings", { inputName: "VJLink Compositor" })).inputSettings || {}
  : {};
const savedMeshProperty = savedSourceSettings.logo_mesh_path || "";
const savedSourceEffect = savedSourceSettings.effect || "";
const savedSettings = customLook || orbitArg || ringsArg || textScaleArg
  ? (await request("GetInputSettings", { inputName: "VJLink Compositor" })).inputSettings?._vjlink_values_screen_ring || {}
  : {};
const modified = [];
const setParam = async (param, value) => {
  const result = await vendor("SetParam", { param, value, chain_index: 0 });
  if (result.success === false) throw new Error(`SetParam ${param}: ${result.error || "rejected"}`);
  modified.push(param);
};
console.log(`initial_effect=${originalEffect} shader_errors=${original.shader_error_count ?? "unknown"}`);
if (process.argv.includes("--inspect-state"))
  console.log(`state_keys=${Object.keys(original).filter((key) => /param|ring|logo|width|height/.test(key)).join(",")}`);
if (process.argv.includes("--inspect-state")) {
  const source = await request("GetInputSettings", { inputName: "VJLink Compositor" });
  console.log(`input_keys=${Object.keys(source.inputSettings || {}).filter((key) => /ring|width|height|effect/.test(key)).slice(0, 20).join(",")}`);
}
const outputDir = new URL("../halo-frame-study/obs-current/", import.meta.url);
const captureWidth = Number(process.env.VJLINK_HALO_CAPTURE_WIDTH || 600);
const captureHeight = Number(process.env.VJLINK_HALO_CAPTURE_HEIGHT || 240);
const programSceneCapture = process.argv.includes("--program-scene");
const selectedProgramScene = programSceneCapture
  ? (await request("GetCurrentProgramScene")).currentProgramSceneName || ""
  : "";
if (programSceneCapture && selectedProgramScene !== "DJ")
  throw new Error(`Halo program-scene capture requires DJ visible; current scene is ${JSON.stringify(selectedProgramScene)}`);
const captureSource = programSceneCapture ? selectedProgramScene : "VJLink Compositor";
const assertSceneUnchanged = async () => {
  if (!programSceneCapture) return;
  const current = (await request("GetCurrentProgramScene")).currentProgramSceneName || "";
  if (current !== selectedProgramScene)
    throw new Error(`OBS scene changed during Halo capture: ${JSON.stringify(current)}`);
};
const captureTag = process.argv.find((arg) => arg.startsWith("--tag="))?.slice(6) || "";
if (captureTag && !/^[a-z0-9-]+$/i.test(captureTag))
  throw new Error("--tag requires letters, digits, or hyphens");
await mkdir(outputDir, { recursive: true });
try {
  if (process.argv.includes("--reload-effect") && originalEffect === "screen_ring") {
    await vendor("SetEffect", { effect_id: "", quantize: 0 });
    for (let i = 0; i < 50; i++) {
      if ((await vendor("GetState")).effect_id === "") break;
      await wait(100);
    }
  }
  if (originalEffect !== "screen_ring") {
    await vendor("SetEffect", { effect_id: "screen_ring", quantize: 0 });
    const deadline = Date.now() + 35000;
    while ((await vendor("GetState")).effect_id !== "screen_ring" && Date.now() < deadline)
      await wait(100);
  } else if (process.argv.includes("--reload-effect")) {
    await vendor("SetEffect", { effect_id: "screen_ring", quantize: 0 });
    for (let i = 0; i < 50; i++) {
      if ((await vendor("GetState")).effect_id === "screen_ring") break;
      await wait(100);
    }
  }
  const active = await vendor("GetState");
  console.log(`active_effect=${active.effect_id} shader_errors=${active.shader_error_count ?? "unknown"}`);
  if (active.effect_id !== "screen_ring") throw new Error("screen_ring did not activate");
  if (meshPath) {
    if (meshViaProperty) {
      await request("SetInputSettings", {
        inputName: "VJLink Compositor",
        inputSettings: { logo_mesh_path: meshPath, effect: "screen_ring" }, overlay: true,
      });
    } else {
      const result = await vendor("SetLogoMesh", { path: meshPath });
      if (result.success === false) throw new Error("SetLogoMesh rejected fixture");
    }
    await wait(500);
  }
  if (gifLook) {
    const controls = {
      ring_text_active: 1, ring_text_mode: 1, screen_count: ringsOverride || 3,
      mono_contrast: 1.35, scanlines: 0.24, barcode_columns: 0.12,
      glitch_amount: 0.20, slit_scan: 0.18, bloom_amount: 0.22,
    };
    for (const [name, value] of Object.entries(controls)) await setParam(name, value);
  }
  if (ringsArg && !gifLook) await setParam("screen_count", ringsOverride);
  if (orbitArg) await setParam("screen_orbit_speed", orbitOverride);
  if (textScaleArg) await setParam("screen_text_scale", textScaleOverride);
  if (customLook) {
    const word = customWord || "HALO WHO?";
    const code = (character) => character === " " ? 27 : character === "?" ? 38 : character.charCodeAt(0) - 64;
    for (let lane = 1; lane <= 4; lane++)
      for (let index = 0; index < 12; index++)
        await setParam(`ring${lane}_char_${index}`, index < word.length ? code(word[index]) : 0);
  }
  /* OBS compiles the mesh shader on its first render. Warm it before the
   * phase reset, otherwise that first request can return seconds late and
   * silently give the wrong GIF timestamp to its screenshot. */
  const warmStarted = Date.now();
  await assertSceneUnchanged();
  const warm = await request("GetSourceScreenshot", {
    sourceName: captureSource, imageFormat: "png",
    imageWidth: captureWidth, imageHeight: captureHeight,
  });
  if (!warm.imageData) throw new Error("Halo shader warm-up screenshot missing");
  console.log(`shader_warmup_ms=${Date.now() - warmStarted}`);
  /* SetParam is queued for OBS's render thread. Reset the effect clock
   * after the many text edits instead of comparing an arbitrary later
   * phase with the GIF's first few seconds. The render tick adds at most
   * about one frame of uncertainty to this synchronization point. */
  const resetRequestedAt = Date.now();
  const reset = await vendor("SetParam", {
    param: "halo_clock_reset", value: 1, chain_index: 0,
  });
  if (reset.success === false) throw new Error("Halo clock reset rejected");
  await wait(100);
  const started = resetRequestedAt + 33;
  console.log("phase_sync=render-thread-reset estimated_tick_ms=33");
  const timeline12 = process.argv.includes("--timeline-12");
  const timeline32 = process.argv.includes("--timeline-32");
  const timelinePrefix = timeline32 ? "timeline32-" : timeline12 ? "timeline-" : "";
  const captureTimes = timeline32
    ? Array.from({ length: 32 }, (_, index) => Number((0.07 + index * 0.148).toFixed(2)))
    : timeline12
      ? Array.from({ length: 12 }, (_, index) => Number((0.08 + index * 0.39).toFixed(2)))
      : [0.5, 1.5, 3.0, 4.5];
  const captures = await Promise.allSettled(captureTimes.map(async (second) => {
    await wait(Math.max(0, started + second * 1000 - Date.now()));
    await assertSceneUnchanged();
    const requestedAt = Date.now() - started;
    const image = await request("GetSourceScreenshot", {
      sourceName: captureSource, imageFormat: "png",
      imageWidth: captureWidth, imageHeight: captureHeight,
    });
    const returnedAt = Date.now() - started;
    const encoded = image.imageData?.split(",", 2)[1];
    if (!encoded) throw new Error("OBS returned no screenshot");
    const path = new URL(`obs-${captureTag ? `${captureTag}-` : ""}${timelinePrefix}${gifLook ? "gif-" : customWord ? "custom-" : ""}${orbitArg ? `orbit${String(orbitOverride).replace(".", "_")}-` : ""}${textScaleArg ? `scale${String(textScaleOverride).replace(".", "_")}-` : ""}${ringsOverride ? `rings${ringsOverride}-` : ""}${meshPath ? "mesh-" : ""}${captureWidth}x${captureHeight}-${String(second).replace(".", "_")}s.png`, outputDir);
    return { path, second, requestedAt, returnedAt, bytes: Buffer.from(encoded, "base64") };
  }));
  const failed = captures.find((capture) => capture.status === "rejected");
  if (failed) throw failed.reason;
  const late = captures.map((capture) => capture.value)
    .find((capture) => capture.returnedAt - capture.requestedAt > 250);
  if (late) throw new Error(`Halo capture at ${late.second}s returned ${late.returnedAt - late.requestedAt}ms late; comparison images were not replaced`);
  for (const capture of captures.map((result) => result.value)) {
    await writeFile(capture.path, capture.bytes);
    console.log(`${capture.path.pathname}|target_ms=${capture.second * 1000}|requested_ms=${capture.requestedAt}|returned_ms=${capture.returnedAt}`);
  }
} finally {
  if (process.argv.includes("--clear-mesh-after"))
    await vendor("SetLogoMesh", { path: "" });
  if (meshPath && meshViaProperty)
    await request("SetInputSettings", {
      inputName: "VJLink Compositor",
      inputSettings: { logo_mesh_path: savedMeshProperty, effect: savedSourceEffect }, overlay: true,
    });
  else if (meshPath) await vendor("SetLogoMesh", { path: "" });
  if (customLook || orbitArg || ringsArg || textScaleArg)
    for (const name of modified.reverse()) {
      const originalValue = savedSettings[`ep_${name}`];
      if (typeof originalValue === "number")
        await vendor("SetParam", { param: name, value: originalValue, chain_index: 0 });
    }
  if (originalEffect !== "screen_ring") await vendor("SetEffect", { effect_id: originalEffect, quantize: 0 });
  ws.close();
}
