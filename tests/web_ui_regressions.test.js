'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const html = fs.readFileSync(path.join(__dirname, '..', 'web-ui', 'vjlink-control.html'), 'utf8');

function extractFunction(name) {
  const marker = `function ${name}(`;
  let start = html.indexOf(marker);
  assert.notStrictEqual(start, -1, `function ${name} must exist in Web UI`);
  if (html.slice(start - 6, start) === 'async ') start -= 6;
  const bodyStart = html.indexOf('{', start);
  let depth = 0;
  let quote = null;
  let escaped = false;
  for (let i = bodyStart; i < html.length; i++) {
    const ch = html[i];
    if (quote) {
      if (escaped) escaped = false;
      else if (ch === '\\') escaped = true;
      else if (ch === quote) quote = null;
      continue;
    }
    if (ch === "'" || ch === '"' || ch === '`') { quote = ch; continue; }
    if (ch === '{') depth++;
    else if (ch === '}' && --depth === 0) return html.slice(start, i + 1);
  }
  throw new Error(`unterminated function ${name}`);
}

async function testReconnectBackoffStopsAfterSixAttempts() {
  let nextTimerId = 1;
  const timers = new Map();
  const sockets = [];
  const button = { textContent: '', disabled: false };
  class FakeWebSocket {
    constructor(url) { this.url = url; sockets.push(this); }
    close() {}
  }
  const context = {
    console: { log() {}, error() {} },
    document: { getElementById(id) { return id === 'wsUrl' ? { value: 'ws://test' } : button; } },
    WebSocket: FakeWebSocket,
    connected: false,
    ws: null,
    pollInterval: null,
    reconnectTimer: null,
    reconnectAttempts: 0,
    userDisconnectRequested: false,
    connectTimeout: null,
    setConnected(value) { context.connected = value; },
    updateConnStatus() {},
    handleMessage() {},
    clearInterval() {},
    setTimeout(callback, delay) {
      const id = nextTimerId++;
      timers.set(id, { callback, delay });
      return id;
    },
    clearTimeout(id) { timers.delete(id); },
  };
  vm.createContext(context);
  vm.runInContext(extractFunction('connect'), context);

  context.connect();
  const observed = [];
  for (let attempt = 0; attempt < 6; attempt++) {
    const socket = sockets[sockets.length - 1];
    socket.onclose({ code: 1006, reason: 'test' });
    const retryId = context.reconnectTimer;
    const retry = timers.get(retryId);
    assert(retry, `reconnect attempt ${attempt + 1} must be scheduled`);
    observed.push(retry.delay);
    timers.delete(retryId);
    retry.callback();
  }
  sockets[sockets.length - 1].onclose({ code: 1006, reason: 'test' });
  assert.strictEqual(context.reconnectTimer, null,
    'reconnect must stop after six attempts');
  assert.deepStrictEqual(observed, [1000, 2000, 4000, 8000, 16000, 30000]);
}

async function testSetParamTargetsSelectedChainSlot() {
  let sent = null;
  const context = {
    parseFloat,
    ws: {},
    connected: true,
    activeChainIndex: 2,
    effectChain: [
      { effect: 'a' }, { effect: 'b' }, { effect: 'c' },
    ],
    setMainParamValue() {},
    getActiveChainBackendIndex() { return context.activeChainIndex; },
    document: { getElementById() { return null; } },
    setTimeout() {},
    async sendRequest(op, payload) { sent = { op, payload }; return {}; },
  };
  vm.createContext(context);
  vm.runInContext(extractFunction('setParam'), context);
  await context.setParam('speed', '1.5');
  assert.strictEqual(sent.op, 'SetParam');
  assert.strictEqual(sent.payload.chain_index, 2,
    'SetParam must include the selected effect-chain slot');
}

async function testHaloGifLookPreservesCustomName() {
  const rings = ['MY NAME', 'MY NAME', 'MY NAME', 'MY NAME'];
  const sent = [];
  const context = {
    activeEffect: 'screen_ring',
    haloRingTextState: { enabled: true, mode: 1, rings: [...rings] },
    applyHaloRingTextState() { throw new Error('GIF Look replaced the chosen name'); },
    async setParam(name, value) { sent.push([name, value]); },
    async pushHaloRingTextToShader() {},
    renderParams() {},
    scheduleAutosave() {},
  };
  vm.createContext(context);
  vm.runInContext(extractFunction('applyHaloGifLook'), context);
  await context.applyHaloGifLook();
  assert.deepStrictEqual(context.haloRingTextState.rings, rings);
  assert(sent.length > 0, 'GIF Look should still apply visual settings');
}

function testHaloEmptyNameDefaultsToBoso() {
  const context = {};
  vm.createContext(context);
  vm.runInContext("let haloRingTextState = { enabled: true, mode: 1, rings: ['OLD', 'OLD', 'OLD', 'OLD'] };", context);
  vm.runInContext(extractFunction('sanitizeHaloText'), context);
  vm.runInContext(extractFunction('normalizeHaloRingTextState'), context);
  const actual = vm.runInContext(
    "normalizeHaloRingTextState({ mode: 1, rings: ['', 'NEON', '', ''] })", context);
  assert.strictEqual(actual.enabled, true);
  assert.deepStrictEqual(Array.from(actual.rings), ['BOSO', 'NEON', 'BOSO', 'BOSO']);
}

function testHaloChosenNameAppliesToEveryRing() {
  let applied;
  const context = { applyHaloRingTextState(value) { applied = value; } };
  vm.createContext(context);
  vm.runInContext(extractFunction('sanitizeHaloText'), context);
  vm.runInContext(extractFunction('applyHaloNameToAllRings'), context);
  assert.strictEqual(context.applyHaloNameToAllRings('NOVA'), 'NOVA');
  assert.deepStrictEqual(Array.from(applied.rings), ['NOVA', 'NOVA', 'NOVA', 'NOVA']);
  assert.strictEqual(applied.enabled, true);
  assert.strictEqual(applied.mode, 1);
  assert.strictEqual(context.applyHaloNameToAllRings(''), 'BOSO');
  assert.deepStrictEqual(Array.from(applied.rings), ['BOSO', 'BOSO', 'BOSO', 'BOSO']);
}

function testHaloGermanNamesRemainReadable() {
  const context = {};
  vm.createContext(context);
  vm.runInContext(extractFunction('sanitizeHaloText'), context);
  assert.strictEqual(context.sanitizeHaloText('BÖSE'), 'BOESE');
  assert.strictEqual(context.sanitizeHaloText('GRÜßE'), 'GRUESSE');
}

async function testHaloNameInputAppliesWithoutChangingOtherSettings() {
  const nameInput = { value: 'NOVA' };
  const applyButton = {};
  let applied = null;
  let pushes = 0;
  const context = {
    document: { getElementById(id) {
      if (id === 'haloNameText') return nameInput;
      if (id === 'haloApplyNameBtn') return applyButton;
      return null;
    } },
    haloRingTextState: { enabled: true, mode: 1, rings: ['BOSO', 'BOSO', 'BOSO', 'BOSO'] },
    applyHaloNameToAllRings(name) { applied = name; return name; },
    async pushHaloRingTextToShader() { pushes++; },
    scheduleAutosave() {},
  };
  vm.createContext(context);
  vm.runInContext(extractFunction('initHaloRingTextPanel'), context);
  context.initHaloRingTextPanel();
  assert.strictEqual(typeof applyButton.onclick, 'function', 'name button should apply the visible name');
  const initialPushes = pushes;
  await applyButton.onclick();
  assert.strictEqual(applied, 'NOVA');
  assert.strictEqual(pushes, initialPushes + 1);
}

(async () => {
  await testReconnectBackoffStopsAfterSixAttempts();
  await testSetParamTargetsSelectedChainSlot();
  await testHaloGifLookPreservesCustomName();
  testHaloEmptyNameDefaultsToBoso();
  testHaloChosenNameAppliesToEveryRing();
  testHaloGermanNamesRemainReadable();
  await testHaloNameInputAppliesWithoutChangingOtherSettings();
  console.log('All Web UI regression tests passed.');
})().catch(error => {
  console.error(error.stack || error);
  process.exit(1);
});
