const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {spawnSync} = require('node:child_process');
const test = require('node:test');

test('ZIP download preserves file names and bytes and rejects invalid selections and stream failures', () => {
  const source = fs.readFileSync(path.join(__dirname, '..', 'hatiserve.cpp'), 'utf8');
  const start = source.indexOf('void HATiServe::serve_zip(');
  const end = source.indexOf('void HATiServe::serve_root(', start);
  const bodyStart = source.indexOf('void HATiServe::handleBody(');
  const encodeStart = source.indexOf('std::string HATiServe::url_encode_path(');
  const encodeEnd = source.indexOf('std::string HATiServe::mime_type(', encodeStart);
  assert.ok(start >= 0 && end > start);
  const program = `
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <memory>
#include <functional>
#include <string>
#include <map>
#include <vector>
#include <sys/stat.h>
#include "zip_stream.h"
constexpr int ESP_OK = 0, MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2;
constexpr size_t FILE_STREAM_BUFFER_SIZE = 16384;
static const char *TAG = "test";
static bool fail_allocation = false, fail_send = false, ended = false, closed = false;
static size_t largest_chunk = 0;
static int warnings = 0;
static std::vector<uint8_t> output;
static std::string TEST_DIRECTORY;
#define ESP_LOGW(...) (++warnings)
#define ESP_LOGE(...) (++warnings)
static void *heap_caps_malloc(size_t n, int) { return fail_allocation ? nullptr : malloc(n); }
static void heap_caps_free(void *p) { free(p); }
struct httpd_req_t { void *handle = nullptr; };
static int httpd_resp_send_chunk(httpd_req_t *, const char *data, size_t size) {
  if(fail_send)return -1;
  if(!data)ended=true;
  else{output.insert(output.end(),data,data+size);largest_chunk=std::max(largest_chunk,size);}
  return ESP_OK;
}
static int httpd_resp_set_type(httpd_req_t *, const char *) { return ESP_OK; }
static int httpd_resp_set_hdr(httpd_req_t *, const char *, const char *) { return ESP_OK; }
static int httpd_req_to_sockfd(httpd_req_t *) { return 1; }
static int httpd_sess_trigger_close(void *, int) { closed=true;return ESP_OK; }
struct Param { std::string text;const std::string &value() const{return text;} };
struct AsyncWebServerRequest {
  std::map<std::string,Param> params;
  httpd_req_t raw;
  int status = 200;
  std::function<void()> disconnect;
  bool hasParam(const char *) { return true; }
  void onDisconnect(std::function<void()> callback) { disconnect=std::move(callback); }
  Param *getParam(const std::string &name) {
    auto it=params.find(name);return it==params.end()?nullptr:&it->second;
  }
  operator httpd_req_t *(){return &raw;}
  void send(int code,const char *,const char *){status=code;}
};
static bool request_url(AsyncWebServerRequest *,std::string *url){*url="/sdcard/";return true;}
namespace esphome { namespace spiffs { static bool ensure_mounted(){return true;} } }
namespace hatiserve {
class HATiServe {
 public:
  void serve_zip(AsyncWebServerRequest *,const std::string &,const std::string &,const std::string &,
                 const char *,size_t) const;
  void handleBody(AsyncWebServerRequest *,uint8_t *,size_t,size_t,size_t);
  uint8_t *zip_selection_=nullptr;
  AsyncWebServerRequest *zip_body_request_=nullptr;
  std::string sd_prefix_="sdcard",spiffs_prefix_="spiffs";
  std::string prefix(const std::string &s){return "/"+s;}
  static std::string url_encode_path(const std::string &);
  static bool safe_relative_path(const std::string &name) {
    return name.find("..")==std::string::npos && name.find('\\\\')==std::string::npos &&
           name.find('\\0')==std::string::npos;
  }
};
${source.slice(bodyStart, start)
    .replace('url.starts_with(sd_prefix + "/")', 'url.rfind(sd_prefix + "/", 0) == 0')
    .replace('const std::string mount_path = is_sd ? "/sdcard" : "/spiffs";',
      'const std::string mount_path = TEST_DIRECTORY;')}
${source.slice(start, end)}
${source.slice(encodeStart, encodeEnd)}
}
int main(int argc,char **argv){
  assert(argc==2);const std::string directory=argv[1];
  hatiserve::HATiServe server;
  assert(server.url_encode_path("/sdcard/a # &.txt")=="/sdcard/a%20%23%20%26.txt");
  AsyncWebServerRequest request;
  const auto names=[](std::initializer_list<std::string> list){
    std::string result;for(const auto &name:list){result+=name;result+='\\0';}return result;
  };
  const auto download=[&](const std::string &selection){
    server.serve_zip(&request,"/sdcard/","/sdcard",directory,selection.data(),selection.size());
  };
  const auto selection=names({"plain.txt","empty.txt","photo # &.bin"});
  download(selection);
  assert(request.status==200 && ended && largest_chunk<=FILE_STREAM_BUFFER_SIZE && warnings==0);
  FILE *archive=fopen((directory+"/result.zip").c_str(),"wb");assert(archive);
  assert(fwrite(output.data(),1,output.size(),archive)==output.size());fclose(archive);
  for(const std::string &name:{"../plain.txt","missing.txt","folder","."}){
    request.status=200;download(names({name}));
    assert(request.status==400);
  }
  request.status=200;download("");assert(request.status==400);
  request.status=200;fail_allocation=true;download(selection);assert(request.status==503);
  fail_allocation=false;fail_send=true;ended=false;closed=false;
  download(selection);assert(!ended && closed);
  fail_send=false;
  FILE *file=fopen((directory+"/plain.txt").c_str(),"rb");assert(file);
  hatiserve::ZipEntry truncated{};strcpy(truncated.name,"truncated.txt");truncated.size=99;
  uint8_t buffer[32];
  hatiserve::StoredZipWriter writer([](void *,const uint8_t *,size_t){return true;},nullptr);
  assert(!writer.add(truncated,file,buffer,sizeof(buffer)));fclose(file);
  TEST_DIRECTORY=directory;std::string large_selection;
  for(int i=0;i<80;++i)large_selection+="many"+std::to_string(i)+std::string(80,'x')+".txt"+'\\0';
  assert(large_selection.size()>1024);ended=false;output.clear();request.status=200;
  for(size_t offset=0;offset<large_selection.size();){
    const size_t length=std::min<size_t>(777,large_selection.size()-offset);
    server.handleBody(&request,reinterpret_cast<uint8_t *>(&large_selection[offset]),
                       length,offset,large_selection.size());offset+=length;
  }
  assert(request.status==200 && ended && server.zip_selection_ && request.disconnect);
  request.disconnect();assert(!server.zip_selection_);
  ended=false;
  server.handleBody(&request,reinterpret_cast<uint8_t *>(large_selection.data()),
                     777,0,large_selection.size());
  assert(!ended && server.zip_selection_);
  request.disconnect();assert(!server.zip_selection_ && !server.zip_body_request_);
  fail_allocation=true;request.status=200;
  server.handleBody(&request,reinterpret_cast<uint8_t *>(large_selection.data()),
                     777,0,large_selection.size());
  assert(request.status==503 && !server.zip_selection_);
  request.disconnect();assert(!server.zip_body_request_);
}
`;
  const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'zip-download-test-'));
  try {
    fs.writeFileSync(path.join(temp, 'plain.txt'), 'abc');
    fs.writeFileSync(path.join(temp, 'empty.txt'), '');
    fs.writeFileSync(path.join(temp, 'photo # &.bin'), Buffer.alloc(40000, 0x5a));
    fs.mkdirSync(path.join(temp, 'folder'));
    for (let i = 0; i < 80; i++) {
      fs.writeFileSync(path.join(temp, `many${i}${'x'.repeat(80)}.txt`), '');
    }
    const cpp = path.join(temp, 'test.cpp');
    const exe = path.join(temp, process.platform === 'win32' ? 'test.exe' : 'test');
    fs.writeFileSync(cpp, program);
    const build = spawnSync('g++', ['-std=c++17', '-I', path.join(__dirname, '..'),
      cpp, '-o', exe], {encoding: 'utf8'});
    assert.equal(build.status, 0, build.error?.message || build.stderr);
    const run = spawnSync(exe, [temp], {encoding: 'utf8'});
    assert.equal(run.status, 0, run.error?.message || run.stderr);
    const verify = spawnSync('python', ['-c', `
import sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as archive:
    assert archive.namelist() == ['plain.txt', 'empty.txt', 'photo # &.bin']
    assert archive.read('plain.txt') == b'abc'
    assert archive.read('empty.txt') == b''
    assert archive.read('photo # &.bin') == b'Z' * 40000
    assert all(info.flag_bits & 0x800 for info in archive.infolist())
    assert archive.testzip() is None
`, path.join(temp, 'result.zip')], {encoding: 'utf8'});
    assert.equal(verify.status, 0, verify.error?.message || verify.stderr);
  } finally {
    fs.rmSync(temp, {recursive: true, force: true});
  }
});
