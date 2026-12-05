const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const test = require('node:test');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(
  __dirname, '..', '..', 'hatiadmin', 'assets', 'admin.js'), 'utf8');
const start = source.indexOf('  async function fetchGalleryMediaFolder(');
const end = source.indexOf('\n  function openGalleryMediaBrowser(', start);
assert.ok(start >= 0 && end > start);
const functionSource = source.slice(start, end);

function browserWithResponses(responses, requests) {
  const context = {
    URLSearchParams,
    setTimeout: callback => callback(),
    fetch: async url => {
      requests.push(url);
      assert.ok(responses.length, 'unexpected request');
      const response = responses.shift();
      return {ok: response.ok, json: async () => response.body};
    },
  };
  vm.createContext(context);
  vm.runInContext(functionSource, context);
  return context.fetchGalleryMediaFolder;
}

test('polls pending requests before returning the media folder', async () => {
  const requests = [];
  const folder = {children: [], can_expand: true};
  const browse = browserWithResponses([
    {ok: true, body: {token: 42}},
    {ok: true, body: {pending: true}},
    {ok: true, body: {result: folder}},
  ], requests);
  assert.equal(await browse('media-source://example/a b'), folder);
  assert.equal(requests.length, 3);
  assert.equal(new URLSearchParams(requests[0].split('?')[1]).get('browse'),
    'media-source://example/a b');
  assert.equal(new URLSearchParams(requests[1].split('?')[1]).get('token'), '42');
});

test('surfaces a polling failure', async () => {
  const browse = browserWithResponses([
    {ok: true, body: {token: 42}},
    {ok: false, body: {error: 'Media request failed'}},
  ], []);
  await assert.rejects(browse(''), /Media request failed/);
});
