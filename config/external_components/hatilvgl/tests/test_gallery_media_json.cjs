const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {spawnSync} = require('node:child_process');
const test = require('node:test');
const assert = require('node:assert/strict');

const config = path.resolve(__dirname, '..', '..', '..');
const arduinoJson = path.join(config, '.esphome', 'build', 'esp32p4-10i1-rev1',
  'managed_components', 'bblanchon__arduinojson', 'src');
const compiler = spawnSync('g++', ['--version'], {encoding: 'utf8'});

test('large Home Assistant folders retain every image while dropping thumbnails',
  {skip: compiler.error || !fs.existsSync(arduinoJson)}, () => {
    const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'hati-media-test-'));
    try {
      const executable = path.join(temp, 'media-json-test');
      const build = spawnSync('g++', ['-std=c++17', '-O2', '-I', arduinoJson,
        path.join(__dirname, 'gallery_media_json_test.cpp'), '-o', executable],
      {encoding: 'utf8'});
      assert.equal(build.status, 0, build.stderr);
      const run = spawnSync(executable, [], {encoding: 'utf8'});
      assert.equal(run.status, 0, run.stderr);
    } finally {
      fs.rmSync(temp, {recursive: true, force: true});
    }
  });
