import { readFile } from "node:fs/promises";
import { resolve } from "node:path";

const endpoint = "http://localhost:8088/api/logo-mesh";
const origin = "http://localhost:8088";
const fixture = await readFile(resolve("halo-frame-study/logo-runtime-fixture.vjmesh"));
const send = async (body, submittedOrigin = origin) => {
  const response = await fetch(endpoint, {
    method: "POST",
    headers: { Origin: submittedOrigin, "Content-Type": "application/octet-stream" },
    body,
  });
  return { status: response.status, data: await response.json() };
};
const valid = await send(fixture);
if (valid.status !== 200 || !valid.data.success || !valid.data.path)
  throw new Error(`Valid mesh upload failed: ${JSON.stringify(valid)}`);
const saved = await readFile(valid.data.path);
if (!saved.equals(fixture)) throw new Error("Saved mesh differs from uploaded bytes");
const invalid = await send(Buffer.alloc(16));
if (invalid.status !== 400 || invalid.data.success !== false)
  throw new Error(`Invalid mesh was not rejected: ${JSON.stringify(invalid)}`);
const nonFinite = Buffer.from(fixture);
nonFinite.writeFloatLE(Number.NaN, 16);
const nanResult = await send(nonFinite);
if (nanResult.status !== 400 || nanResult.data.success !== false)
  throw new Error(`Non-finite vertex was not rejected: ${JSON.stringify(nanResult)}`);
const invalidIndex = Buffer.from(fixture);
const vertexCount = invalidIndex.readUInt32LE(8);
invalidIndex.writeUInt32LE(vertexCount, 16 + vertexCount * 32);
const indexResult = await send(invalidIndex);
if (indexResult.status !== 400 || indexResult.data.success !== false)
  throw new Error(`Out-of-range index was not rejected: ${JSON.stringify(indexResult)}`);
const foreign = await send(Buffer.alloc(16), "https://example.invalid");
if (foreign.status !== 403 || foreign.data.success !== false)
  throw new Error(`Foreign browser origin was not rejected: ${JSON.stringify(foreign)}`);
console.log(`upload=200 bytes=${saved.length} invalid=400 nan=400 index=400 foreign_origin=403 path=${valid.data.path}`);
