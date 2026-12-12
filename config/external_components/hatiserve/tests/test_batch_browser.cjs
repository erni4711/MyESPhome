const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const test = require('node:test');

function browser() {
  const source = fs.readFileSync(path.join(__dirname, '..', 'hatiserve.cpp'), 'utf8');
  const match = source.match(/R"JS\(<\/section><script>([\s\S]*?)<\/script>\)JS"/);
  assert.ok(match);
  const state = {calls: [], alerts: [], removed: [], reloads: 0, downloads: 0, maxActive: 0,
    active: 0, failAt: -1, status: {textContent: ''}, controls: [{disabled: false}], files: []};
  state.items = ['a #.txt', 'b &.txt'].map((name, index) => ({
    checked: true, dataset: {name, url: `/sdcard/${encodeURIComponent(name)}`, file: '1'},
    closest: () => ({remove: () => state.removed.push(index)}),
  }));
  const form = {
    addEventListener: (_, handler) => state.submit = handler,
    querySelector: () => ({files: state.files}),
  };
  const context = vm.createContext({
    document: {
      querySelector: () => form,
      querySelectorAll: selector => selector === 'button,input' ? state.controls :
        selector === '.selection:checked' ? state.items.filter(item => item.checked) : state.items,
      getElementById: () => state.status,
      createElement: () => ({click: () => state.downloads++, remove: () => {}}),
      body: {appendChild: () => {}},
    },
    location: {pathname: '/sdcard/', reload: () => state.reloads++},
    alert: text => state.alerts.push(text), confirm: () => true, setTimeout: () => {},
    URL: {createObjectURL: () => 'blob:test', revokeObjectURL: () => {}},
    URLSearchParams, Blob, FormData: class {
      append(name, file) { this.name = name; this.file = file; }
    },
    fetch: async (url, options) => {
      const index = state.calls.length;
      state.calls.push({url, ...options});
      state.active++; state.maxActive = Math.max(state.maxActive, state.active);
      await new Promise(resolve => setImmediate(resolve)); state.active--;
      return {ok: index !== state.failAt, status: index === state.failAt ? 500 : 200,
        text: async () => 'Server error', blob: async () => ({})};
    },
  });
  vm.runInContext(match[1], context);
  return {state, context, form};
}

test('multiple uploads use separate sequential requests and refresh only after success', async () => {
  const {state, form} = browser();
  state.files = [{name: 'a.txt'}, {name: 'b.txt'}];
  await state.submit({preventDefault() {}, currentTarget: form});
  assert.equal(state.calls.length, 2);
  assert.equal(state.calls[0].body.file, state.files[0]);
  assert.equal(state.calls[1].body.file, state.files[1]);
  assert.ok(state.calls.every(call => call.url === '/sdcard/?upload=1'));
  assert.equal(state.maxActive, 1);
  assert.equal(state.reloads, 1);
  assert.equal(state.controls[0].disabled, false);
});

test('batch deletion confirms, deletes selected items sequentially, then refreshes', async () => {
  const {state, context} = browser();
  await context.deleteSelected();
  assert.deepEqual(state.calls.map(call => call.url),
    ['/sdcard/a%20%23.txt?delete=1', '/sdcard/b%20%26.txt?delete=1']);
  assert.deepEqual(state.removed, [0, 1]);
  assert.equal(state.maxActive, 1);
  assert.equal(state.reloads, 1);
});

test('empty files use the explicit upload route rather than an unfinished multipart request', async () => {
  const {state, form} = browser();
  state.files = [{name: 'empty.txt', size: 0}];
  await state.submit({preventDefault() {}, currentTarget: form});
  assert.equal(state.calls[0].body.get('empty'), 'empty.txt');
  assert.equal(state.calls[0].url, '/sdcard/?upload=1');
  assert.equal(state.reloads, 1);
});

test('selected downloads request one ZIP and preserve special characters in file names', async () => {
  const {state, context} = browser();
  await context.downloadSelected();
  assert.equal(state.calls.length, 1);
  assert.equal(state.calls[0].url, '/sdcard/?download=1');
  assert.equal(state.calls[0].body.type, 'application/octet-stream');
  assert.equal(await state.calls[0].body.text(), 'a #.txt\0b &.txt\0');
  assert.equal(state.downloads, 1);
  assert.equal(state.reloads, 0);
});

test('batch errors remain visible and stop further requests instead of refreshing', async () => {
  for (const operation of ['upload', 'delete', 'download']) {
    const {state, context, form} = browser();
    state.failAt = 0;
    state.files = [{name: 'a'}, {name: 'b'}];
    if (operation === 'upload') await state.submit({preventDefault() {}, currentTarget: form});
    else if (operation === 'delete') await context.deleteSelected();
    else await context.downloadSelected();
    assert.equal(state.calls.length, 1);
    assert.equal(state.reloads, 0);
    assert.equal(state.downloads, 0);
    assert.deepEqual(state.alerts, ['Server error']);
    assert.match(state.status.textContent, /Failed:/);
    assert.equal(state.controls[0].disabled, false);
  }
});

test('ZIP download rejects folders and deletion cancellation sends no requests', async () => {
  const {state, context} = browser();
  state.items[0].dataset.file = '0';
  await context.downloadSelected();
  assert.equal(state.calls.length, 0);
  assert.match(state.alerts[0], /files only/);
  context.confirm = () => false;
  await context.deleteSelected();
  assert.equal(state.calls.length, 0);
});
