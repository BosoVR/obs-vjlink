import { readFile } from "node:fs/promises";
import { isAbsolute, resolve } from "node:path";

const fixture = await readFile(resolve(process.argv[2] || "halo-frame-study/logo-runtime-fixture.vjmesh"));
const response = await fetch("http://localhost:8088/api/logo-mesh", {
  method: "POST",
  headers: {
    Origin: "http://localhost:8088",
    "Content-Type": "application/octet-stream",
  },
  body: fixture,
});
const result = await response.json();
if (response.status !== 200 || !result.success || !isAbsolute(result.path || ""))
  throw new Error(`Production logo upload failed: status=${response.status} result=${JSON.stringify(result)}`);
if (!/[/\\]obs-studio[/\\]plugin_config[/\\]obs-vjlink[/\\]logos[/\\]/i.test(result.path))
  throw new Error(`Upload did not use OBS's normal logo directory: ${result.path}`);
const saved = await readFile(result.path);
if (!saved.equals(fixture)) throw new Error("Production logo file differs from submitted VJMESH1 bytes");
console.log(`production_upload=200 bytes=${saved.length} path=${result.path}`);
