#include "object_ota.h"
#include "ota_channel_config.h"
#include "ota_gate.h"
#include "print_server.h"
#include "usb_printer.h"
#include "wifi_manager.h"
#include "config.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_ota_ops.h>
#include <mbedtls/sha256.h>
#include <mbedtls/pk.h>
#include <time.h>

namespace {
bool channelConfigured() {
  return strlen(OTA_MANIFEST_URL) && strlen(OTA_ROOT_CA_PEM) &&
         strlen(OTA_SIGNING_PUBLIC_KEY_PEM);
}

// Only the exact configured HTTPS origin; no credentials, query, fragment,
// redirect, scheme downgrade, or arbitrary URL from a web management client.
bool parseOrigin(const String& url,String& origin) {
  if(!url.startsWith("https://")||url.length()>500) return false;
  int slash=url.indexOf('/',8);
  if(slash<9) return false;
  String host=url.substring(8,slash);
  if(host[0]=='.'||host[host.length()-1]=='.'||host.indexOf("..")>=0) return false;
  for(unsigned i=0;i<host.length();++i) if(!OtaPolicy::alnum(host[i])&&host[i]!='.'&&host[i]!='-') return false;
  if(!OtaPolicy::safePath(url.c_str()+slash)) return false;
  origin=url.substring(0,slash);
  return true;
}

bool hasNetwork() { return WiFi.status()==WL_CONNECTED; }

bool ensureClock() {
  // TLS must validate dates; fail closed if the device cannot obtain valid time.
  constexpr time_t minTrustedTime=1704067200; // 2024-01-01
  if(time(nullptr)>=minTrustedTime) return true;
  configTime(0,0,OTA_NTP_SERVER);
  uint32_t start=millis();
  while(hasNetwork() && millis()-start<12000 && time(nullptr)<minTrustedTime) delay(100);
  return time(nullptr)>=minTrustedTime;
}

struct HttpsObject {
  WiFiClientSecure tls;
  HTTPClient http;
  ~HttpsObject() { http.end(); tls.stop(); }
  bool open(const String& url) {
    tls.setCACert(OTA_ROOT_CA_PEM);
    tls.setHandshakeTimeout(12);
    http.setConnectTimeout(5000);
    http.setTimeout(OTA_IO_TIMEOUT_MS);
    http.setReuse(false);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    if(!http.begin(tls,url)) return false;
    const char* headers[]={"Content-Encoding","Transfer-Encoding"};
    http.collectHeaders(headers,2);
    http.addHeader("Accept-Encoding","identity");
    if(http.GET()!=HTTP_CODE_OK) return false;
    String encoding=http.header("Content-Encoding");
    // Static objects must have a positive exact Content-Length. No gzip or chunking.
    return (encoding.isEmpty()||encoding.equalsIgnoreCase("identity")) &&
      http.header("Transfer-Encoding").isEmpty() && http.getSize()>0;
  }
  // Return one positive block, or -1 when interrupted / stalled / timed out.
  int readBlock(uint8_t* buffer,size_t limit,uint32_t start,uint32_t deadline) {
    auto* stream=http.getStreamPtr();
    if(!stream) return -1;
    uint32_t idle=millis();
    while(hasNetwork() && millis()-start<deadline && millis()-idle<OTA_IO_TIMEOUT_MS) {
      int ready=stream->available();
      if(ready>0) {
        size_t n=(size_t)ready<limit?(size_t)ready:limit;
        int got=stream->read(buffer,n);
        if(got>0) return got;
        if(got<0 && !stream->connected()) return -1;
      } else if(!stream->connected()) return -1;
      delay(10);
    }
    return -1;
  }
};

bool verifySignature(const char* manifest,const OtaPolicy::Manifest& m) {
  uint8_t digest[32];
  if(mbedtls_sha256((const unsigned char*)manifest,m.signedLen,digest,0)!=0) return false;
  mbedtls_pk_context key;
  mbedtls_pk_init(&key);
  const unsigned char* pem=(const unsigned char*)OTA_SIGNING_PUBLIC_KEY_PEM;
  int rc=mbedtls_pk_parse_public_key(&key,pem,strlen((const char*)pem)+1);
  bool ok=rc==0 && mbedtls_pk_can_do(&key,MBEDTLS_PK_ECDSA) && mbedtls_pk_get_bitlen(&key)==256 &&
    mbedtls_pk_verify(&key,MBEDTLS_MD_SHA256,digest,sizeof(digest),m.signature,m.signatureLen)==0;
  mbedtls_pk_free(&key);
  return ok;
}

const char* readManifest(OtaPolicy::Manifest& result) {
  String origin;
  if(!parseOrigin(OTA_MANIFEST_URL,origin)) return "升级通道配置不正确（需要固定 HTTPS 地址）";
  if(!hasNetwork()) return "设备未连接互联网 Wi-Fi";
  if(!ensureClock()) return "无法校准设备时间，不能验证 HTTPS 证书";
  uint32_t start=millis();
  HttpsObject object;
  if(!object.open(OTA_MANIFEST_URL)) return "无法访问升级清单，请检查网络、证书和对象存储";
  int length=object.http.getSize();
  if(length<100 || length>OTA_MANIFEST_MAX_SIZE) return "升级清单长度错误";
  char bytes[OTA_MANIFEST_MAX_SIZE+1];
  size_t done=0;
  while(done<(size_t)length) {
    int n=object.readBlock((uint8_t*)bytes+done,(size_t)length-done,start,OTA_CHECK_TIMEOUT_MS);
    if(n<=0) return "读取升级清单超时或中断";
    done+=(size_t)n;
  }
  bytes[done]=0;
  if(!OtaPolicy::parse(bytes,done,OTA_PRODUCT_MODEL,OTA_RELEASE_CHANNEL,result))
    return "升级清单格式、产品型号或通道不匹配";
  if(!verifySignature(bytes,result)) return "升级清单签名校验失败";
  OtaPolicy::Version current;
  if(!OtaPolicy::parseVersion(FW_VERSION,current,true)) return "设备当前版本格式不受支持";
  // Do not advertise a firmware image that cannot fit in this unit's OTA slot.
  const esp_partition_t* partition=esp_ota_get_next_update_partition(nullptr);
  if(!partition || result.size>partition->size) return "该设备没有足够的 OTA 分区空间";
  return nullptr;
}
} // namespace

ObjectOta::ObjectOta(PrintServer& printSvr,UsbPrinter& printer,WiFiManager& wifi)
 : _print(printSvr),_printer(printer),_wifi(wifi),_lock(xSemaphoreCreateMutex()) {
  _status.configured=channelConfigured();
  _status.state=_status.configured?"idle":"unconfigured";
  _status.message=_status.configured?"请检查更新":"厂商尚未配置在线升级通道，可使用手工升级";
}

ObjectOta::Status ObjectOta::status() {
  if(!_lock || xSemaphoreTake(_lock,pdMS_TO_TICKS(100))!=pdTRUE) {
    Status s; s.configured=channelConfigured(); s.busy=true; s.state="error"; s.message="升级状态暂不可用"; return s;
  }
  // TTL protects against an old tab offering an outdated candidate.
  if(_status.available && !_status.busy && millis()-_checkedAt>OTA_CANDIDATE_TTL_MS) {
    _status.available=false; _status.state="idle"; _status.message="检查结果已过期，请重新检查更新";
  }
  Status out=_status;
  xSemaphoreGive(_lock);
  return out;
}

bool ObjectOta::busy() {
  if(!_lock || xSemaphoreTake(_lock,pdMS_TO_TICKS(10))!=pdTRUE) return true;
  bool busy=_status.busy; xSemaphoreGive(_lock); return busy;
}

bool ObjectOta::_startTask(TaskFunction_t fn,const char* name) {
  return xTaskCreate(fn,name,16384,this,1,nullptr)==pdPASS;
}

void ObjectOta::_fail(const char* message) {
  if(!_lock) return;
  xSemaphoreTake(_lock,portMAX_DELAY);
  _status.busy=false; _status.available=false; _status.state="error"; _status.progress=0;
  _status.message=message;
  xSemaphoreGive(_lock);
  Serial.printf("[OTA] %s\n",message);
}

bool ObjectOta::requestCheck(String& error) {
  if(!channelConfigured()) {error="厂商尚未配置在线升级通道"; return false;}
  if(!_wifi.isConnected()||_wifi.radioBusy()) {error="请先连接互联网 Wi-Fi，等待网络空闲"; return false;}
  if(_print.channelBusy()) {error="有打印任务或维护操作，请空闲后检查更新"; return false;}
  if(!_lock||xSemaphoreTake(_lock,pdMS_TO_TICKS(100))!=pdTRUE) {error="升级状态暂不可用";return false;}
  if(_status.busy) {xSemaphoreGive(_lock);error="有升级操作进行中";return false;}
  _status.busy=true; _status.available=false; _status.latestVersion="";
  _status.state="checking"; _status.message="正在检查签名升级清单"; _status.progress=0;
  xSemaphoreGive(_lock);
  if(!_startTask(_checkTask,"ota_check")) { _fail("设备内存不足，无法启动升级检查");error="设备内存不足";return false; }
  return true;
}

bool ObjectOta::requestInstall(const String& expectedVersion,String& error) {
  if(!channelConfigured()) {error="厂商尚未配置在线升级通道"; return false;}
  if(!_wifi.isConnected()||_wifi.radioBusy()) {error="请先连接互联网 Wi-Fi，等待网络空闲";return false;}
  if(_printer.needsRecovery() || _printer.closePending()) {error="打印设备待恢复，请先处理";return false;}
  if(_print.testPageState()==OP_PENDING || _print.resetState()==OP_PENDING) {error="有待执行的维护操作";return false;}
  if(!_lock||xSemaphoreTake(_lock,pdMS_TO_TICKS(100))!=pdTRUE) {error="升级状态暂不可用";return false;}
  if(_status.busy || !_status.available || expectedVersion!=String(_candidate.version) ||
     millis()-_checkedAt>OTA_CANDIDATE_TTL_MS) {
    xSemaphoreGive(_lock); error="版本信息已变化、过期或没有可用更新，请重新检查"; return false;
  }
  // Atomic reservation before web response; no new USB/IP, RAW or IPP job can win a race.
  if(!_print.reserveOta()) {xSemaphoreGive(_lock);error="有打印作业或维护操作，请空闲后升级";return false;}
  _status.busy=true; _status.available=false; _status.state="installing";
  _status.message="准备升级，暂时停止接收打印任务"; _status.progress=0;
  xSemaphoreGive(_lock);
  if(!_startTask(_installTask,"ota_install")) {
    _print.releaseOta(); _fail("设备内存不足，无法启动升级");error="设备内存不足";return false;
  }
  return true;
}

void ObjectOta::_checkTask(void* self) {
  static_cast<ObjectOta*>(self)->_runCheck();
  vTaskDelete(nullptr);
}
void ObjectOta::_installTask(void* self) {
  static_cast<ObjectOta*>(self)->_runInstall();
  vTaskDelete(nullptr);
}
void ObjectOta::_runCheck() {
  OtaPolicy::Manifest m;
  const char* error=readManifest(m);
  if(error) { _fail(error); return; }
  bool available=OtaPolicy::newer(m.version,FW_VERSION);
  xSemaphoreTake(_lock,portMAX_DELAY);
  _candidate=m; _checkedAt=millis();
  _status.busy=false; _status.available=available; _status.latestVersion=m.version;
  _status.state=available?"available":"current";
  _status.message=available?"发布签名已验证，有可用更新":"当前版本无需更新（不会降级安装）";
  xSemaphoreGive(_lock);
}

void ObjectOta::_progress(unsigned percentage) {
  xSemaphoreTake(_lock,portMAX_DELAY);
  _status.progress=percentage;
  _status.message=percentage>=100?"镜像校验与写入完成，正在准备重启":"正在下载、校验并写入升级分区，请勿断电";
  xSemaphoreGive(_lock);
}

void ObjectOta::_runInstall() {
  // Only the checked signed immutable path and exact expected version are reused.
  OtaPolicy::Manifest m;
  xSemaphoreTake(_lock,portMAX_DELAY); m=_candidate; xSemaphoreGive(_lock);
  const char* error=nullptr;
  esp_ota_handle_t handle=0;
  bool begun=false;
  if(!otaPauseHardware()) error="USB/打印任务未能安全暂停，已取消升级";
  if(!error && (!hasNetwork()||!ensureClock())) error="网络断开或时间无法校准";
  const esp_partition_t* partition=esp_ota_get_next_update_partition(nullptr);
  if(!error && (!partition||m.size>partition->size)) error="OTA 分区空间不足";
  String origin;
  if(!error && !parseOrigin(OTA_MANIFEST_URL,origin)) error="升级地址配置错误";
  {
    HttpsObject object;
    if(!error && (!object.open(origin+String(m.path)) || object.http.getSize()!=(int)m.size))
      error="下载地址不可用或镜像长度与签名清单不一致";
    if(!error) {
      if(esp_ota_begin(partition,m.size,&handle)!=ESP_OK) error="无法写入备用固件分区";
      else begun=true;
    }
    if(!error) {
      mbedtls_sha256_context sha;
      mbedtls_sha256_init(&sha);
      if(mbedtls_sha256_starts(&sha,0)!=0) error="初始化 SHA-256 校验失败";
      uint8_t buffer[2048],digest[32];
      uint32_t done=0,start=millis();
      unsigned old=101;
      while(!error && done<m.size) {
        size_t need=m.size-done<sizeof(buffer)?m.size-done:sizeof(buffer);
        int n=object.readBlock(buffer,need,start,OTA_DOWNLOAD_TIMEOUT_MS);
        if(n<=0) {error="固件下载中断或超时，已保留原固件"; break;}
        if(mbedtls_sha256_update(&sha,buffer,(size_t)n)!=0 ||
           esp_ota_write(handle,buffer,(size_t)n)!=ESP_OK) {error="固件写入或校验失败";break;}
        done+=(uint32_t)n;
        unsigned pct=(unsigned)((uint64_t)done*99/m.size);
        if(pct!=old) { _progress(pct); old=pct; }
        delay(1);
      }
      if(!error && (done!=m.size || mbedtls_sha256_finish(&sha,digest)!=0 ||
          memcmp(digest,m.sha256,sizeof(digest)))) error="固件 SHA-256 与签名清单不一致";
      mbedtls_sha256_free(&sha);
    }
    // ESP-IDF validates chip/image/partition format. Only after both that and
    // the signed digest succeed is the boot partition switched.
    if(!error) {
      esp_err_t rc=esp_ota_end(handle); begun=false; // handle consumed regardless of result
      if(rc!=ESP_OK) error="镜像格式或芯片校验失败";
      else if(esp_ota_set_boot_partition(partition)!=ESP_OK) error="无法设置新固件启动分区";
    }
    if(begun) esp_ota_abort(handle);
  }
  if(error) {
    otaResumeHardware(_print); _fail(error);
    return;
  }
  // No accidental printing between committing the boot slot and reboot.
  _progress(100);
  xSemaphoreTake(_lock,portMAX_DELAY);
  _status.state="rebooting"; _status.message="镜像已验证，设备即将重启"; _status.busy=true;
  xSemaphoreGive(_lock);
  delay(1800);
  ESP.restart();
}
