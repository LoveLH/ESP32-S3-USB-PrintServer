#include "web_ui.h"
#include <errno.h>
#include "crashlog.h"
#include "esp_task_wdt.h"

#include "ota_gate.h"

static String hex4(uint16_t v) { char b[8]; snprintf(b, sizeof(b), "%04X", v); return String(b); }
static String hex2(uint8_t v)  { char b[4]; snprintf(b, sizeof(b), "%02X", v); return String(b); }

String WebUI::_jsonEscape(const String& s) {
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if (c == '\n') o += "\\n";
    else if (c == '\r') o += "\\r";
    else if (c == '\t') o += "\\t";
    else if ((uint8_t)c < 0x20) { /* 忽略控制字符 */ }
    else o += c;
  }
  return o;
}

WebUI::WebUI(WiFiManager& wifi, UsbPrinter& printer, PrintServer& printSvr)
  : _server(WEB_SERVER_PORT), _wifi(wifi), _printer(printer), _printSvr(printSvr),
    _otaRejected(false), _objectOta(printSvr, printer, wifi) {}

// ===============================================================
//  鉴权
// ===============================================================
String WebUI::_reqToken() {
  if (_server.hasHeader("Cookie")) {
    String c = "; " + _server.header("Cookie");
    // 前面带分隔符匹配，避免把 XPSID= 之类的别家 cookie 当成我们的
    int i = c.indexOf("; " AUTH_SESSION_COOKIE "=");
    if (i < 0) i = c.indexOf(";" AUTH_SESSION_COOKIE "=") - 1;
    if (i >= 0) {
      String t = c.substring(i + 2 + strlen(AUTH_SESSION_COOKIE) + 1);
      int e = t.indexOf(';');
      if (e >= 0) t = t.substring(0, e);
      t.trim();
      if (t.length()) return t;
    }
  }
  if (_server.hasHeader("Authorization")) {
    String a = _server.header("Authorization");
    if (a.startsWith("Bearer ")) return a.substring(7);
  }
  // ⚠️ v2.6.7 兜底：WebServer 会把请求里的 cookie 自动解析进 arg() 集合，
  // 这条路**不受 collectHeaders 限制**。在 multipart upload 回调里，
  // hasHeader("Cookie") 偶尔取不到值（实测：带 Cookie 头上传固件会被判成
  // "未登录"），但 arg("PSID") 一直都在 —— 浏览器发起的 OTA 正是靠 Cookie 鉴权，
  // 走不通就等于网页上的固件上传按钮完全不能用。
  if (_server.hasArg(AUTH_SESSION_COOKIE)) {
    String t = _server.arg(AUTH_SESSION_COOKIE);
    t.trim();
    if (t.length()) return t;
  }
  return String();
}

// 简易 CSRF 防护：跨站请求一定带 Origin，这里要求它和 Host 一致。
// v2.9.7：再加 Host 白名单挡 DNS 重绑定——重绑定时 Origin 和 Host 都是
// attacker.com，只比较两者会放行；配合出厂 admin/admin 可整机接管。
bool WebUI::_hostOk() {
  String h = _server.hostHeader();
  if (!h.length()) return true;                      // HTTP/1.0 无 Host：只可能是直连
  int c = h.indexOf(':');
  if (c >= 0) h = h.substring(0, c);
  if (h == WiFi.localIP().toString() || h == WiFi.softAPIP().toString()) return true;
  if (h.equalsIgnoreCase(MDNS_HOSTNAME ".local") || h.equalsIgnoreCase(MDNS_HOSTNAME)) return true;
  String hn = _wifi.getHostname();
  if (hn.length() && (h.equalsIgnoreCase(hn) || h.equalsIgnoreCase(hn + ".local"))) return true;
  return false;
}

bool WebUI::_sameOrigin() {
  if (!_hostOk()) return false;
  if (!_server.hasHeader("Origin")) return true;
  // Host 用专门的接口读，不依赖 collectHeaders 里是否登记了该名字
  String host = _server.hostHeader();
  if (!host.length())                return true;   // 老式请求没有 Host：不放行反而不合理
  String rest = _server.header("Origin");
  int sl = rest.indexOf("//");
  if (sl >= 0) rest = rest.substring(sl + 2);
  int sp = rest.indexOf('/');
  if (sp > 0) rest = rest.substring(0, sp);
  return rest.equalsIgnoreCase(host);
}

bool WebUI::_requireAuth(bool allowDefaultPass) {
#if !AUTH_ENABLED
  (void)allowDefaultPass;
  return true;
#else
  if (!_hostOk() || (_server.method() != HTTP_GET && !_sameOrigin())) {
    _server.send(403, "application/json; charset=utf-8", "{\"error\":\"cross-origin\"}");
    return false;
  }
  String tok = _reqToken();
  if (!_auth.validate(tok)) {
    _server.send(401, "application/json; charset=utf-8", "{\"error\":\"unauthorized\"}");
    return false;
  }
  // 出厂默认密码还挂着：除了"配 WiFi"和"改密码"之外一律拒绝，
  // 逼着用户先把默认口令换掉再上线。
  if (!allowDefaultPass && !_auth.hasCustomPassword()) {
    _server.send(403, "application/json; charset=utf-8",
                 "{\"error\":\"default-password\",\"needChange\":true}");
    return false;
  }
  return true;
#endif
}

// ===============================================================
void WebUI::begin() {
  _auth.begin();

  // 关键：WebServer 默认只收集 Authorization / ETag 两个请求头，
  // 其余一律 _collectHeader 里被 "header skipped" 丢掉。
  // 不在这里登记 Cookie / Origin，hasHeader("Cookie") 永远为假 →
  // 登录成功但之后每个请求都 401。
  static const char* kCollect[] = {"Cookie", "Origin"};
  _server.collectHeaders(kCollect, 2);

  _server.on("/",                     HTTP_GET,  [this]() { _handleRoot(); });
  _server.on("/api/auth/state",       HTTP_GET,  [this]() { _handleAuthState(); });
  _server.on("/api/auth/login",       HTTP_POST, [this]() { _handleLogin(); });
  _server.on("/api/auth/logout",      HTTP_POST, [this]() { _handleLogout(); });
  _server.on("/api/auth/passwd",      HTTP_POST, [this]() { _handleChangePass(); });
  _server.on("/api/status",           HTTP_GET,  [this]() { _handleStatus(); });
  _server.on("/api/queue/cancel",     HTTP_POST, [this]() { _handleQueueCancel(); });
  _server.on("/api/wifi/scan",        HTTP_GET,  [this]() { _handleWifiScan(); });
  _server.on("/api/wifi/connect",     HTTP_POST, [this]() { _handleWifiConnect(); });
  _server.on("/api/wifi/connect-state", HTTP_GET, [this]() { _handleWifiConnectState(); });
  _server.on("/api/restart",          HTTP_POST, [this]() { _handleRestart(); });
  _server.on("/api/printer/reset",    HTTP_POST, [this]() { _handlePrinterReset(); });
  _server.on("/api/testpage",         HTTP_POST, [this]() { _handleTestPage(); });
  _server.on("/api/factory-reset",    HTTP_POST, [this]() { _handleFactoryReset(); });
  _server.on("/api/ota",              HTTP_POST,
             [this]() { _handleOta(); },
             [this]() { _handleOtaUpload(); });
  _server.on("/api/ota/status", HTTP_GET, [this]() { _handleObjectOtaStatus(); });
  _server.on("/api/ota/check", HTTP_POST, [this]() { _handleObjectOtaCheck(); });
  _server.on("/api/ota/install", HTTP_POST, [this]() { _handleObjectOtaInstall(); });
  _server.on("/api/debug",            HTTP_GET,  [this]() { _handleDebug(); });
  _server.onNotFound([this]() { _handleNotFound(); });

  _server.begin();
  Serial.printf("[Web] 管理界面已启动 :%d（写操作需登录）\n", WEB_SERVER_PORT);
}

void WebUI::task() {
  _server.handleClient();
  // Arduino ESP32 WebServer 3.3.10 parses multipart and executes the final
  // request handler within one handleClient() call. If parsing failed after
  // upload callbacks, there is no later request handler; release this request.
  if(_otaFileSeen || _otaRejected || _manualOtaOwnsGate) {
    if(_manualOtaOwnsGate) Update.abort();
    _finishManualOta();
    _otaFileSeen=false; _otaFileComplete=false; _otaRejected=false; _otaError="";
  }
  _auth.task();
}

// 读取 RTC 崩溃日志（reset 不清零，断电才清），用于无串口时定位崩溃点
void WebUI::_handleDebug() {
  if (!_requireAuth()) return;
  String j = "{";
  j += "\"bootCount\":" + String(g_crash.bootCount) + ",";
  j += "\"rebootReason\":" + String(g_crash.rebootReason) + ",";
  j += "\"stageSeq\":" + String(g_crash.stageSeq) + ",";
  // ⚠️ 这些 stage 字符串必须走 _jsonEscape —— 它们来自 RTC（结构体布局变更后
  //    可能残留旧数据），里面可能有控制字符。直接塞进 JSON 会让整个响应
  //    变成**非法 JSON**，所有排障脚本都解析失败（v2.7.3 踩过）。
  j += "\"stage\":\"" + _jsonEscape(String(g_crash.stageStr)) + "\",";
  j += "\"stageLine\":" + String(g_crash.stageLine) + ",";
  j += "\"lastCrashStage\":\"" + _jsonEscape(String(g_crash.lastCrashStage)) + "\",";
  j += "\"lastCrashLine\":" + String(g_crash.lastCrashLine) + ",";
  // bootStage：本次启动走到哪一步（只由 markBootStage 写，热路径不碰）。
  // 固件启动到一半崩溃 + bootloader 回退后，lastCrashStage 就是上一轮的 bootStage，
  // 直接指向崩溃点。
  j += "\"bootStage\":\"" + _jsonEscape(String(g_crash.bootStage)) + "\",";
  j += "\"bootStageLine\":" + String(g_crash.bootStageLine) + ",";
  j += "\"ippDiag\":\"" + _jsonEscape(String(g_crash.ippDiag)) + "\",";
  j += "\"uptimeAtStage\":" + String(g_crash.uptimeAtStage) + ",";
  j += "\"ctrlHung\":" + String(_printer.isCtrlHung() ? "true" : "false") + ",";
  j += "\"leakedXfers\":" + String(_printer.getLeakedXfers()) + ",";
  j += "\"uptime\":" + String(millis() / 1000) + ",";
  j += "\"freeHeap\":" + String(ESP.getFreeHeap()) + ",";
  j += "\"fw\":\"" FW_VERSION "\"";
  j += "}";
  _server.send(200, "application/json; charset=utf-8", j);
}

// ---------------------------------------------------------------
void WebUI::_handleRoot() {
  _sendPage();
}

void WebUI::_handleAuthState() {
  String tok = _reqToken();
  bool ok = _auth.validate(tok);
  String j = "{";
  j += "\"authRequired\":" + String(AUTH_ENABLED ? "true" : "false") + ",";
  j += "\"authenticated\":" + String(ok ? "true" : "false") + ",";
  j += "\"needChange\":" + String(_auth.hasCustomPassword() ? "false" : "true") + ",";
  j += "\"user\":\"" + _jsonEscape(_auth.getUser()) + "\",";
  j += "\"sessions\":" + String(_auth.activeSessions()) + ",";
  j += "\"locked\":" + String(_auth.isLockedOut() ? "true" : "false") + ",";
  j += "\"lockMs\":" + String(_auth.lockoutRemainingMs()) + ",";
  j += "\"failCount\":" + String(_auth.failCount());
  j += "}";
  _server.send(200, "application/json; charset=utf-8", j);
}

// 会话 Cookie：HttpOnly 挡 JS 读取，SameSite=Strict 挡跨站自动带上
static String psCookie(const String& tok, bool drop = false) {
  return String(AUTH_SESSION_COOKIE) + "=" + tok +
         "; Path=/; HttpOnly; SameSite=Strict; Max-Age=" +
         String(drop ? 0 : AUTH_SESSION_TIMEOUT_MS / 1000);
}

void WebUI::_handleLogin() {
  if (!_sameOrigin()) { _server.send(403, "application/json", "{\"success\":false,\"error\":\"cross-origin\"}"); return; }

  // 已经拿着有效会话的浏览器重复登录（刷新页面、多标签打开）——直接续期，不新占槽位。
  // 否则每次刷新都烧掉一个会话槽，很快就满了。
  String cur = _reqToken();
  if (cur.length() && _auth.validate(cur)) {
    _server.sendHeader("Set-Cookie", psCookie(cur));
    String j2 = "{\"success\":true,\"needChange\":";
    j2 += (_auth.hasCustomPassword() ? "false" : "true");
    j2 += "}";
    _server.send(200, "application/json; charset=utf-8", j2);
    return;
  }

  String tok, err;
  if (_auth.login(_server.arg("user"), _server.arg("pass"), tok, err)) {
    _server.sendHeader("Set-Cookie", psCookie(tok));
    String j = "{\"success\":true,\"needChange\":";
    j += (_auth.hasCustomPassword() ? "false" : "true");
    j += "}";
    _server.send(200, "application/json; charset=utf-8", j);
  } else {
    _server.send(401, "application/json; charset=utf-8",
                 "{\"success\":false,\"error\":\"" + _jsonEscape(err) + "\"}");
  }
}

void WebUI::_handleLogout() {
  if (!_sameOrigin()) { _server.send(403, "application/json", "{\"success\":false,\"error\":\"cross-origin\"}"); return; }
  _auth.logout(_reqToken());
  _server.sendHeader("Set-Cookie", psCookie("", true));
  _server.send(200, "application/json", "{\"success\":true}");
}

void WebUI::_handleChangePass() {
  if (!_sameOrigin()) { _server.send(403, "application/json", "{\"success\":false,\"error\":\"cross-origin\"}"); return; }
  String tok = _reqToken();
  if (!_auth.validate(tok)) {
    _server.send(401, "application/json", "{\"success\":false,\"error\":\"请先登录\"}");
    return;
  }
  String op = _server.arg("oldpass");
  String np = _server.arg("newpass");
  String err;
  if (_server.arg("newpass2") != np) {
    _server.send(400, "application/json; charset=utf-8", "{\"success\":false,\"error\":\"两次输入的新密码不一致\"}");
    return;
  }
  if (!_auth.changePassword(op, np, err)) {
    _server.send(400, "application/json; charset=utf-8",
                 "{\"success\":false,\"error\":\"" + _jsonEscape(err) + "\"}");
    return;
  }
  // 改密会踢掉所有会话，这里顺手给当前浏览器签一个新的，用户不用重新登录
  String tok2, err2;
  if (_auth.login(_auth.getUser(), np, tok2, err2)) {
    _server.sendHeader("Set-Cookie", psCookie(tok2));
  }
  _server.send(200, "application/json; charset=utf-8", "{\"success\":true}");
}

void WebUI::_handleFactoryReset() {
  // 恢复出厂允许在"还没改默认密码"时也执行（本身就是兜底手段）
  if (!_requireAuth(true)) return;
  if (!_allowDuringUpgrade()) return;
  _server.send(200, "application/json", "{\"success\":true}");
  delay(300);
  _wifi.clearCredentials();
  _auth.clearPassword();
  Serial.println("[SYS] 恢复出厂设置，即将重启");
  ESP.restart();
}

void WebUI::_handleStatus() {
  if (!_requireAuth(true)) return;    // 只读数据，登录即可看
  const UsbInfo&     ui = _printer.getUsbInfo();
  // 拷一份再用：USB 任务可能同时在重写这些 String。拿不到锁就沿用上一次的副本。
  static PrinterInfo pi;
  _printer.getPrinterInfoCopy(pi, 50);
  PrintJob job = _printSvr.getCurrentJob();

  String j = "{";
  j += "\"wifi\":{";
  j += "\"connected\":" + String(_wifi.isConnected() ? "true" : "false") + ",";
  j += "\"ssid\":\"" + _jsonEscape(_wifi.getSSID()) + "\",";
  j += "\"ip\":\"" + _wifi.getIP() + "\",";
  j += "\"rssi\":" + String(_wifi.getRSSI()) + ",";
  // v2.5.0：链路质量（排"网络抖动"用）
  j += "\"rssiMin\":" + String(_wifi.getRssiMin()) + ",";
  j += "\"rssiAvg\":" + String(_wifi.getRssiAvg()) + ",";
  j += "\"offlineMs\":" + String(_wifi.getOfflineMs()) + ",";
  j += "\"disconnects\":" + String(_wifi.getDisconnectCount()) + ",";
  j += "\"reconnects\":" + String(_wifi.getReconnectCount()) + ",";
  j += "\"retryMs\":" + String(_wifi.getRetryIntervalMs()) + ",";
  j += "\"fallbackAp\":" + String(_wifi.isFallbackAp() ? "true" : "false") + ",";
  j += "\"mode\":\"" + String(_wifi.getMode() == WSTATE_STATION ? "station" : "ap") + "\"},";

  j += "\"printer\":{";
  j += "\"state\":" + String((int)_printer.getState()) + ",";
  j += "\"stateText\":\"" + _jsonEscape(_printer.getStateText()) + "\",";
  j += "\"connected\":" + String(_printer.isConnected() ? "true" : "false") + ",";
  j += "\"ready\":" + String(_printer.isReady() ? "true" : "false") + ",";
  j += "\"mfg\":\"" + _jsonEscape(pi.mfg) + "\",";
  j += "\"mdl\":\"" + _jsonEscape(pi.mdl) + "\",";
  j += "\"cmd\":\"" + _jsonEscape(pi.cmd) + "\",";
  j += "\"cls\":\"" + _jsonEscape(pi.cls) + "\",";
  j += "\"des\":\"" + _jsonEscape(pi.des) + "\",";
  j += "\"sern\":\"" + _jsonEscape(pi.sern) + "\",";
  j += "\"deviceId\":\"" + _jsonEscape(pi.deviceId) + "\",";
  j += "\"statusText\":\"" + _jsonEscape(_printer.getStatusText()) + "\",";
  j += "\"portStatus\":" + String(_printer.getPortStatus()) + ",";
  j += "\"portStatusValid\":" + String(_printer.portStatusValid() ? "true" : "false") + ",";
  j += "\"statusAge\":" + String(_printer.portStatusAge()) + ",";
  j += "\"paperOut\":" + String(_printer.isPaperOut() ? "true" : "false") + ",";
  j += "\"offline\":" + String(_printer.portStatusValid() && !_printer.isSelected() ? "true" : "false") + ",";
  j += "\"error\":" + String(_printer.hasError() ? "true" : "false") + ",";
  // 连续无响应时进入快速失败保护（此时网页仍然可用），原因直接告诉用户
  j += "\"stalled\":" + String((_printer.isStalled() || _printer.needsRecovery()) ? "true" : "false") + ",";
  j += "\"recoveryRequired\":" + String(_printer.needsRecovery()?"true":"false") + ",";
  j += "\"recoveryPhase\":\"" + _jsonEscape(String(_printer.linkRecoveryText())) + "\",";
  j += "\"recoveryActive\":" + String(recoveryActive(_printer.linkRecoveryState())?"true":"false") + ",";
  j += "\"recoveryError\":" + String(_printer.linkRecoveryError()) + ",";
  j += "\"bidir\":" + String(_printer.isBidirActive() ? "true" : "false") + ",";
  // 回读通道是否处于"暂停、等重试"状态（v2.6.4 起会定时重试）
  j += "\"bidirStalled\":" + String(_printer.isBidirStalled() ? "true" : "false") + ",";
  // 纯透传模式：固件一个字都不往打印机嘴里塞（Epson 1390 等自带收尾协议的机型）
  j += "\"passthrough\":" + String(_printer.passthrough() ? "true" : "false") + ",";
  // 主机型不认纯文本测试页（发过去会把它卡死），网页据此隐藏按钮
  j += "\"stallReason\":\"" + _jsonEscape(_printer.getStallReason()) + "\",";
  j += "\"testPageOk\":" + String(_printer.textTestPageSupported() ? "true" : "false") + "},";

  j += "\"usb\":{";
  j += "\"attached\":" + String(ui.attached ? "true" : "false") + ",";
  j += "\"devAddr\":" + String(ui.devAddr) + ",";
  j += "\"vid\":\"" + hex4(ui.vid) + "\",";
  j += "\"pid\":\"" + hex4(ui.pid) + "\",";
  j += "\"bcdUsb\":\"" + hex4(ui.bcdUsb) + "\",";
  j += "\"iface\":" + String(ui.ifaceNum) + ",";
  j += "\"ifaceClass\":\"" + hex2(ui.ifaceClass) + "\",";
  j += "\"subClass\":\"" + hex2(ui.ifaceSubClass) + "\",";
  j += "\"protocol\":" + String(ui.ifaceProtocol) + ",";
  j += "\"epOut\":\"" + hex2(ui.epOut) + "\",";
  j += "\"epIn\":\"" + hex2(ui.epIn) + "\",";
  j += "\"epOutMps\":" + String(ui.epOutMps) + ",";
  j += "\"epInMps\":" + String(ui.epInMps) + ",";
  // 提示这台机器是标准打印机类还是厂商私有/描述不标准的 IPP 设备
  j += "\"ipp\":" + String(_printer.isIppDevice() ? "true" : "false") + ",";
  j += "\"ippIfaces\":" + String(ui.ippIfaces) + ",";
  j += "\"enumCount\":" + String(ui.enumCount) + ",";
  j += "\"lastError\":" + String(ui.lastError) + "},";
  j += "\"printerError\":\"" + _jsonEscape(_printer.getLastError()) + "\",";

  j += "\"job\":{";
  j += "\"active\":" + String(job.active ? "true" : "false") + ",";
  j += "\"bytesReceived\":" + String(job.bytesReceived) + ",";
  j += "\"bytesSent\":" + String(job.bytesSent) + ",";
  // 打印机经 Bulk IN 回吐、已写回客户端的字节数（>0 说明双向通道通了）
  j += "\"bytesReturned\":" + String(job.bytesReturned) + ",";
  j += "\"client\":\"" + String(job.clientIP) + "\",";
  // 上一份作业最后 24 字节（十六进制）。用来判断驱动有没有自己收尾：
  // UEL "1B 25 2D 31 32 33 34 35 58" / "%%EOF" / "@PJL EOJ" / 以 "0C" 结尾
  // = 已自收尾，固件不该再补 FF。
  j += "\"tailHex\":\"" + _jsonEscape(_printSvr.getJobTailHex()) + "\",";
  // 作业开头 24 字节：%PDF=PCLm、@PJL=PJL 系、%!PS=PostScript、1B 40=ESC/P，一眼看出语言
  j += "\"headHex\":\"" + _jsonEscape(_printSvr.getJobHeadHex()) + "\",";
  j += "\"elapsed\":" + String(job.active ? (millis() - job.startTime) : 0) + "},";

  auto queue=_printSvr.queueSnapshot();
  j += "\"queue\":{\"owner\":" + String((int)queue.active.owner) + ",\"activeId\":" + String(queue.active.id) +
       ",\"capacity\":" + String((unsigned)JobQueue::CAPACITY) + ",\"items\":[";
  for(size_t i=0;i<queue.count;++i) {
    const auto& e=queue.pending[i]; if(i) j+=",";
    j += "{\"id\":" + String(e.id) + ",\"kind\":" + String((int)e.owner) +
         ",\"peer\":\"" + _jsonEscape(String(e.peer)) + "\",\"ageMs\":" + String(millis()-e.since) + "}";
  }
  j += "]},";
  j += "\"diagnostics\":{\"epoch\":" + String(_printSvr.networkEpoch()) +
       ",\"fd\":" + String(_printSvr.diagnosticFd()) +
       ",\"finish\":\"" + String(_printSvr.finishState()) + "\",\"lastRxAgeMs\":" + String(_printSvr.lastRxAge()) +
       ",\"lastUsbAgeMs\":" + String(_printSvr.lastUsbAge()) +
       ",\"lastBackAgeMs\":" + String(_printSvr.lastBackAge()) +
       ",\"tcpBackpressure\":" + String(_printSvr.getBackpressureCount()) +
       ",\"linkAborts\":" + String(_printSvr.getLinkAbortCount()) +
       ",\"lastRawErrno\":" + String(_printSvr.lastRawErrno()) +
       ",\"lastRawDiscarded\":" + String(_printSvr.lastRawDiscarded()) +
       ",\"lastRawHadEof\":" + String(_printSvr.lastRawHadEof()?"true":"false") +
       ",\"lastRawHadTail\":" + String(_printSvr.lastRawHadTail()?"true":"false") +
       ",\"usbRxDropped\":" + String(_printer.getRxDropped()) +
       ",\"recoveryAttempts\":" + String(_printer.getRecoveryAttempts()) +
       ",\"usbPending\":" + String(_printer.pendingTransfers()) +
       ",\"usbDetachedPending\":" + String(_printer.getLeakedXfers()) +
       ",\"usbClosePending\":" + String(_printer.closePending()?"true":"false") + "},";
  j += "\"stats\":{";
  j += "\"totalJobs\":" + String(_printSvr.getTotalJobs()) + ",";
  j += "\"totalBytes\":" + String(_printSvr.getTotalBytes()) + ",";
  j += "\"failedJobs\":" + String(_printSvr.getFailedJobs()) + ",";
  j += "\"txErrors\":" + String(_printer.getTxErrors()) + ",";
  j += "\"recover\":" + String(_printer.getRecoverCount()) + ",";
  j += "\"recoverOk\":" + String(_printer.getRecoverOk()) + ",";
  // 累计从 Bulk IN 读回的字节数（打印机侧 -> 板子，含无客户端时被丢弃的）
  j += "\"rxBytes\":" + String(_printer.getRxBytes()) + ",";
  // 因为已有作业在跑而被拒的连接数（Windows 后台重试时会看到它涨）
  j += "\"rejected\":" + String(_printSvr.getRejectedCount()) + ",";
  j += "\"lastJob\":\"" + _jsonEscape(_printSvr.getLastJob()) + "\",";
  j += "\"uptime\":" + String(millis() / 1000) + ",";
  j += "\"freeHeap\":" + String(ESP.getFreeHeap()) + ",";
  j += "\"freePsram\":" + String(ESP.getFreePsram()) + ",";
  j += "\"fw\":\"" + String(FW_VERSION) + "\"},";

  j += "\"ops\":{";
  j += "\"testpage\":" + String((int)_printSvr.testPageState()) + ",";
  j += "\"testpageMsg\":\"" + _jsonEscape(_printSvr.testPageMsg()) + "\",";
  j += "\"usbReset\":" + String((int)_printSvr.resetState()) + ",";
  j += "\"usbResetMsg\":\"" + _jsonEscape(_printSvr.resetMsg()) + "\"}";

  j += "}";
  _server.send(200, "application/json; charset=utf-8", j);
}

void WebUI::_handleQueueCancel() {
  if(!_requireAuth()) return;
  String value=_server.arg("id"); char* end=nullptr; errno=0;
  unsigned long id=strtoul(value.c_str(),&end,10);
  bool ok=value.length()>0 && value.length()<=10 && value[0]>='0' && value[0]<='9' &&
          errno==0 && end && *end==0 && id && _printSvr.cancelQueuedJob((uint32_t)id);
  _server.send(ok?200:409,"application/json; charset=utf-8",
    ok?"{\"success\":true}":"{\"success\":false,\"error\":\"作业已经开始或不存在\"}");
}
void WebUI::_handleWifiScan() {
  // 配网场景（出厂默认密码）也必须能扫描，否则新设备根本配不了网
  if (!_requireAuth(true)) return;
  bool start = _server.hasArg("start") && _server.arg("start") == "1";
  if(start && (_printSvr.channelBusy() || otaOperationBusy())) {
    _server.send(409,"application/json; charset=utf-8",
      "{\"busy\":true,\"scanning\":false,\"err\":true,\"list\":[]}");
    return;
  }
  _server.send(200, "application/json; charset=utf-8", _wifi.scanNetworks(start));
}

void WebUI::_handleWifiConnect() {
  // 配网是最基础的功能，出厂默认密码状态下也允许（否则新设备根本连不上网）
  if (!_requireAuth(true)) return;
  if(_printSvr.channelBusy() || otaOperationBusy()) {
    _server.send(409,"application/json; charset=utf-8",
      "{\"success\":false,\"error\":\"有打印任务或USB接管，请等空闲再换网络\"}");
    return;
  }
  String ssid = _server.arg("ssid");
  String pass = _server.arg("password");
  if (ssid.length() == 0 || ssid.length() > 32 ||
      (pass.length() > 0 && (pass.length() < 8 || pass.length() > 63))) {
    _server.send(400, "application/json; charset=utf-8",
                 "{\"success\":false,\"error\":\"SSID 1-32 字节；密码留空或 8-63 字节\"}");
    return;
  }
  // 非阻塞：先回响应，task() 里再动射频；热点全程不关，结果走 /api/wifi/connect-state
  if (!_wifi.requestConnect(ssid, pass)) {
    _server.send(409, "application/json; charset=utf-8",
                 "{\"success\":false,\"error\":\"正在连接中，请稍候\"}");
    return;
  }
  _server.send(200, "application/json; charset=utf-8", "{\"success\":true,\"pending\":true}");
}

void WebUI::_handleWifiConnectState() {
  if (!_requireAuth(true)) return;
  String j = "{\"state\":" + String((int)_wifi.getConnectState());
  j += ",\"ip\":\"" + _wifi.getStaIP() + "\"";
  j += ",\"ssid\":\"" + _jsonEscape(_wifi.getSSID()) + "\"}";
  _server.send(200, "application/json; charset=utf-8", j);
}

void WebUI::_handleRestart() {
  if (!_requireAuth()) return;
  if (!_allowDuringUpgrade()) return;
  _server.send(200, "application/json", "{\"success\":true}");
  delay(300);
  ESP.restart();
}

void WebUI::_handlePrinterReset() {
  if (!_requireAuth()) return;
  if (!_allowDuringUpgrade()) return;
  // 只请求 USB Host 重连，绝不发送打印机类 SOFT_RESET 或打印字节。
  // 网页立即返回，前端轮询 ops.usbReset 看新枚举结果。
  _printSvr.requestPrinterReset();
  _server.send(200, "application/json; charset=utf-8", "{\"success\":true,\"pending\":true}");
}

void WebUI::_handleTestPage() {
  if (!_requireAuth()) return;
  if (!_allowDuringUpgrade()) return;
  _printSvr.requestTestPage();
  _server.send(200, "application/json; charset=utf-8", "{\"success\":true,\"pending\":true}");
}

void WebUI::_handleNotFound() {
  _server.send(404, "text/plain", "Not Found");
}

// ---------------------------------------------------------------
//  静态页面（放 flash，不像以前那样每次请求都在堆上拼一个 30KB 的 String）
// ---------------------------------------------------------------
static const char PAGE_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#152942">
<title>PrintServer · 无线打印管理</title>
<style>
:root{
  color-scheme:light;--bg:#f3f6fa;--card:#fff;--card2:#f5f8fb;--line:#dce4ec;--tx:#172c43;--tx2:#40566d;--tx3:#536b83;
  --acc:#146d86;--acc2:#105a70;--ok:#116b4b;--okb:#e9f8f0;--warn:#83530d;--warnb:#fff4d8;
  --err:#aa303c;--errb:#fff0f1;--blue:#155d9a;--blueb:#e8f1ff;--shadow:0 2px 10px rgba(20,40,64,.045);
}
*{box-sizing:border-box}
body{margin:0;font:15px/1.58 -apple-system,BlinkMacSystemFont,"Segoe UI","PingFang SC","Microsoft YaHei","Noto Sans CJK SC",sans-serif;color:var(--tx);background:var(--bg);-webkit-font-smoothing:antialiased}
h1,h2,h3,p{margin:0}button,input,select{font:inherit}
button,input,select,summary,a{-webkit-tap-highlight-color:transparent}
button:focus-visible,input:focus-visible,select:focus-visible,summary:focus-visible,a:focus-visible{outline:3px solid #72c5df;outline-offset:2px}
.shell{display:grid;grid-template-columns:220px minmax(0,1fr);min-height:100vh;max-width:1640px;margin:auto}
.sidebar{background:#152942;color:#dce7f4;padding:26px 16px;display:flex;flex-direction:column;gap:28px;position:sticky;top:0;height:100vh}
.brand{display:flex;align-items:center;gap:10px;min-width:0;padding:0 7px}
.brandmark{display:grid;place-items:center;background:#216783;color:#fff;border-radius:11px;width:40px;height:40px;flex:none}
.brandmark svg{width:25px;height:25px}
.brand strong{font-size:18px;letter-spacing:-.5px;display:block;line-height:1.35}
.brand small{font-size:12px;color:#b1c6dc;display:block}
.nav-label{color:#a4bbd4;font-size:12px;margin:0 10px 9px;letter-spacing:.08em}
.tabs{display:flex;flex-direction:column;gap:4px}
.tab{border:0;background:none;color:#c3d2e4;text-align:left;padding:11px 12px;border-radius:9px;cursor:pointer;min-height:44px;display:flex;align-items:center;gap:11px;font-weight:600;white-space:nowrap}
.tab svg{height:20px;width:20px;flex:none;stroke:currentColor;fill:none;stroke-width:1.7;stroke-linejoin:round;stroke-linecap:round}
.tab:hover{background:#263f59;color:white}
.tab.active{background:#246780;color:white}
.sidefoot{margin-top:auto;padding:13px 10px;border-top:1px solid #34506b;color:#b1c6dc;font-size:12px}
main.wrap{padding:24px 30px 32px;min-width:0}
header.top{display:flex;align-items:center;justify-content:space-between;gap:14px;border-bottom:1px solid var(--line);padding-bottom:18px;margin-bottom:24px}
.eyebrow{font-size:12px;letter-spacing:.07em;color:var(--tx3);font-weight:650}
h1{font-size:28px;line-height:1.4;letter-spacing:-.025em;margin-top:2px}
#topSub{font-size:13px;color:var(--tx3);overflow-wrap:anywhere}
.top-right{display:flex;gap:8px;align-items:center;flex:none}
.chip{font-size:12px;color:var(--tx2);background:white;border:1px solid var(--line);padding:5px 9px;border-radius:7px;white-space:nowrap;font-variant-numeric:tabular-nums}
.live-indicator{font-size:12px;font-weight:650;color:var(--tx2);white-space:nowrap}
.live-indicator:before{content:"";display:inline-block;width:8px;height:8px;border-radius:50%;background:#8d9cae;margin-right:6px}
.live-indicator.good:before{background:#249a74}.live-indicator.bad:before{background:#c13e4b}
.panel{display:none}.panel.on{display:block}
.grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:16px}
.grid + .grid,.section-gap{margin-top:16px}
.card{min-width:0;background:var(--card);border:1px solid var(--line);border-radius:14px;padding:20px;box-shadow:var(--shadow)}
.card h2{font-size:16px;color:var(--tx);font-weight:700;margin-bottom:14px;line-height:1.5}
.card h3{font-size:14px;font-weight:650;margin:0 0 8px}
.subhead{font-size:13px;color:var(--tx3);margin:-9px 0 14px}
.card-title{display:flex;align-items:flex-start;justify-content:space-between;gap:12px;margin-bottom:13px}
.card-title h2{margin:0}.card-title .badge{flex:none}
.hero{min-width:0;background:#193b55;color:#fff;border-radius:16px;padding:23px 24px;margin-bottom:16px;display:flex;align-items:center;justify-content:space-between;gap:18px;box-shadow:var(--shadow)}
.hero-eyebrow{color:#b8d7e9;font-size:12px;font-weight:600;letter-spacing:.08em}
.hero h2{font-size:28px;line-height:1.4;margin:5px 0 7px;overflow-wrap:anywhere}
.hero p{color:#d5e7f0;font-size:14px;max-width:650px}
.hero .btn{background:#e9f5f9;color:#18485b;border-color:transparent}
.hero .btn-ghost{background:transparent;color:#fff;border:1px solid #7598ac}
.hero-actions{display:flex;flex-direction:column;gap:8px;min-width:140px}
.metrics{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:12px;margin-bottom:16px}
.metric{background:#fff;border:1px solid var(--line);border-radius:12px;padding:14px 17px;min-width:0;box-shadow:var(--shadow)}
.metric label{font-size:12px;font-weight:650;color:var(--tx3);display:block;margin-bottom:8px}
.metric .metric-value{font-size:20px;font-weight:700;line-height:1.45;overflow-wrap:anywhere}
.metric small{display:block;font-size:12px;color:var(--tx3);margin-top:3px;overflow-wrap:anywhere}
.row{display:flex;justify-content:space-between;align-items:center;gap:12px;padding:9px 0;border-bottom:1px solid #e9eef3}
.row:last-child{border:0;padding-bottom:2px}
.k{color:var(--tx2);font-size:13px;flex-shrink:0;max-width:50%}
.v{font-weight:600;font-size:13px;text-align:right;overflow-wrap:anywhere;min-width:0}
.badge{display:inline-flex;align-items:center;gap:5px;padding:3px 9px;border-radius:6px;font-size:12px;font-weight:650;white-space:normal;line-height:1.5}
.badge:before{content:"";width:6px;height:6px;border-radius:50%;background:currentColor;flex:none}
.b-green{background:var(--okb);color:var(--ok)}.b-red{background:var(--errb);color:var(--err)}
.b-yellow{background:var(--warnb);color:var(--warn)}.b-gray{background:#edf2f7;color:var(--tx3)}.b-blue{background:var(--blueb);color:var(--blue)}
.btn{min-height:42px;padding:9px 15px;border:1px solid var(--line);border-radius:8px;font-size:14px;font-weight:650;cursor:pointer;background:var(--card2);color:var(--tx2);line-height:1.4}
.btn:hover:not(:disabled){background:#e8eff5}
.btn-primary{background:var(--acc);border-color:var(--acc);color:white}.btn-primary:hover:not(:disabled){background:var(--acc2)}
.btn-danger{background:#fff;border-color:#e7b6bc;color:var(--err)}.btn-danger:hover:not(:disabled){background:var(--errb)}
.btn-ghost{background:transparent}.btn-sm{min-height:40px;padding:7px 12px;font-size:13px}
.btn:disabled{opacity:.52;cursor:not-allowed}
.btns{display:flex;flex-wrap:wrap;gap:9px;margin-top:14px}
label.field{display:block;font-size:13px;font-weight:650;color:var(--tx2);margin:13px 0 5px}
select,input[type=text],input[type=password],input[type=file]{width:100%;min-height:44px;padding:10px 12px;background:white;border:1px solid #c7d4df;border-radius:8px;color:var(--tx);font-size:16px}
input[type=file]{font-size:14px;max-width:100%}
input::placeholder{color:#71869b}
.bar{height:8px;background:#e8eef4;border-radius:5px;overflow:hidden;margin-top:12px}
.fill{height:100%;border-radius:5px;background:var(--acc);width:0;transition:width .25s}
.hint{color:var(--tx3);font-size:13px;line-height:1.65;margin-top:12px;overflow-wrap:anywhere}
.hint b{color:var(--tx2)}.hint.err{color:var(--err)}.hint.ok{color:var(--ok)}
.banner{display:flex;align-items:center;justify-content:space-between;gap:13px;padding:13px 15px;border-radius:10px;font-size:13px;line-height:1.65;margin-bottom:14px}
.banner.warn{background:var(--warnb);border:1px solid #efd79a;color:var(--warn)}
.banner.err{background:var(--errb);border:1px solid #edbec4;color:var(--err)}
.banner.ok{background:var(--okb);border:1px solid #b9e2cf;color:var(--ok)}
.b-title{display:block;font-weight:750;margin-bottom:2px}
[hidden]{display:none!important}
ol{margin:0;padding-left:21px;color:var(--tx2);font-size:14px;line-height:1.82}li+li{margin-top:5px}ol b{color:var(--tx)}
.two{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:20px}
.details{margin-top:15px;border-top:1px solid var(--line);padding-top:12px}
summary{font-size:13px;color:var(--acc2);font-weight:650;cursor:pointer;min-height:32px;padding:4px 0}
.details[open] summary{margin-bottom:7px}
.queue-list{border-top:1px solid var(--line);margin-top:8px}
.queue-list .row{gap:8px}.queue-label{min-width:0;overflow-wrap:anywhere;flex:1}.queue-label strong{font-size:13px;display:block}.queue-label small{color:var(--tx3);font-size:12px}
.empty{min-height:58px;display:flex;align-items:center;justify-content:center;text-align:center;color:var(--tx3);font-size:13px}
.setup-steps{display:grid;gap:10px;margin-top:13px}
.step{display:flex;align-items:center;gap:13px;padding:13px;border:1px solid var(--line);border-radius:10px}
.step > b{flex:none;border-radius:50%;background:var(--blueb);color:var(--blue);width:28px;height:28px;display:grid;place-items:center;font-size:13px}
.step .steptext{flex:1;min-width:0}.step strong{display:block;font-size:14px}.step small{color:var(--tx3);font-size:12px}
.step .btn{flex:none}
.mask{position:fixed;inset:0;background:#152942;display:flex;align-items:center;justify-content:center;padding:20px;z-index:50;overflow:auto}
.login{background:white;border:1px solid var(--line);border-radius:17px;padding:27px;width:100%;max-width:390px;margin:auto;box-shadow:0 18px 60px #071e37}
.login .brandmark{margin-bottom:17px}.login h2{font-size:23px}.login .btns .btn{width:100%}
.login-foot{border-top:1px solid var(--line);margin-top:19px;padding-top:14px}
#toast{position:fixed;left:50%;transform:translateX(-50%);bottom:calc(20px + env(safe-area-inset-bottom));z-index:80;display:flex;flex-direction:column;gap:8px;align-items:center;pointer-events:none;width:min(92%,480px)}
.tst{background:#203c53;border:1px solid #46647d;color:white;padding:12px 17px;border-radius:10px;font-size:14px;box-shadow:0 8px 26px #16314d33;max-width:100%;overflow-wrap:anywhere;text-align:center}
.tst.ok{background:#145f4b}.tst.err{background:#9c2f38}
.foot{text-align:center;color:var(--tx3);font-size:12px;margin-top:24px}
code{display:inline-block;background:#edf3f7;padding:3px 6px;border-radius:5px;font-size:13px;color:#15556d;overflow-wrap:anywhere}
@media(min-width:1280px){main.wrap{padding:28px 40px 36px}}
@media(max-width:1100px){.shell{grid-template-columns:190px minmax(0,1fr)}main.wrap{padding:22px 24px 30px}.card{padding:17px}}
@media(max-width:820px){
 .shell{display:block}.sidebar{position:static;height:auto;padding:14px 15px 0;gap:15px}.brand{padding:0}.brandmark{width:36px;height:36px}.brandmark svg{width:22px;height:22px}
 .brand strong{font-size:17px}.brand small{font-size:11px}.nav-label,.sidefoot{display:none}.tabs{flex-direction:row;gap:6px;overflow:auto;scrollbar-width:thin;padding:0 0 9px}
 .tab{padding:8px 11px;font-size:13px;flex:1;justify-content:center}.tab svg{width:17px;height:17px}
 main.wrap{padding:18px 16px 28px}header.top{margin-bottom:16px;padding-bottom:13px}h1{font-size:24px}.hero h2{font-size:24px}
}
@media(max-width:620px){
 .grid,.two{grid-template-columns:1fr;gap:12px}.card{padding:16px}.hero{padding:19px;display:block}.hero-actions{margin-top:16px;flex-direction:row;min-width:0;flex-wrap:wrap}.hero-actions .btn{flex:1}
 .metric{padding:11px 10px}.metrics{gap:7px}.metric .metric-value{font-size:16px}.metric label,.metric small{font-size:11px}.banner{align-items:flex-start;flex-direction:column}
 .top-right{gap:6px}#topFw{display:none}.live-indicator{font-size:11px}.tab svg{display:none}.tabs{gap:3px}.tab{font-size:12px;flex:1 1 auto;min-width:0;padding:8px 5px}.step{gap:8px;flex-wrap:wrap}.step .btn{margin-left:36px}
}
@media(max-width:350px){main.wrap{padding-left:12px;padding-right:12px}.tab{font-size:11px;padding-left:4px;padding-right:4px}.metrics{grid-template-columns:1fr}.metric label{margin-bottom:2px}}
@media(prefers-reduced-motion:reduce){*{transition:none!important;animation:none!important}}
</style>
</head>
<body>
<div class="shell" id="app" inert aria-hidden="true">
  <aside class="sidebar">
    <div class="brand">
      <div class="brandmark" aria-hidden="true"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linejoin="round" stroke-linecap="round"><path d="M6 8V3h12v5M6 17H3V9h18v8h-3M6 14h12v7H6z"/><path d="M17.5 11h.1"/></svg></div>
      <div><strong>PrintServer</strong><small>无线打印管理</small></div>
    </div>
    <div>
      <div class="nav-label">设备管理</div>
      <nav class="tabs" aria-label="主导航">
        <button class="tab active" id="tab-ov" aria-controls="pnl-ov" aria-current="page" onclick="tab('ov')"><svg viewBox="0 0 24 24"><rect x="3" y="3" width="7" height="7" rx="1"/><rect x="14" y="3" width="7" height="7" rx="1"/><rect x="3" y="14" width="7" height="7" rx="1"/><rect x="14" y="14" width="7" height="7" rx="1"/></svg>设备概览</button>
        <button class="tab" id="tab-pr" aria-controls="pnl-pr" onclick="tab('pr')"><svg viewBox="0 0 24 24"><path d="M6 8V3h12v5M6 17H3V9h18v8h-3M6 14h12v7H6z"/><path d="M17 11h1"/></svg>打印管理</button>
        <button class="tab" id="tab-net" aria-controls="pnl-net" onclick="tab('net')"><svg viewBox="0 0 24 24"><path d="M2 8a16 16 0 0 1 20 0M5 12a11 11 0 0 1 14 0M8 16a6 6 0 0 1 8 0"/><circle cx="12" cy="20" r="1"/></svg>网络设置</button>
        <button class="tab" id="tab-gd" aria-controls="pnl-gd" onclick="tab('gd')"><svg viewBox="0 0 24 24"><rect x="3" y="3" width="18" height="13" rx="2"/><path d="M8 21h8m-4-5v5m-3-11h6m-3-3v6"/></svg>添加打印机</button>
        <button class="tab" id="tab-sys" aria-controls="pnl-sys" onclick="tab('sys')"><svg viewBox="0 0 24 24"><path d="M12 3 3 7v10l9 4 9-4V7zM3 7l9 4 9-4m-9 4v10"/></svg>系统维护</button>
      </nav>
    </div>
    <div class="sidefoot">局域网设备管理<br>USB / Wi-Fi</div>
  </aside>
  <main class="wrap">
    <header class="top">
      <div style="min-width:0"><div class="eyebrow">设备控制台</div><h1 id="page-title">设备概览</h1><div id="topSub">正在连接设备…</div></div>
      <div class="top-right"><span class="live-indicator" id="live-indicator" role="status">连接中</span><span class="chip" id="topFw">—</span><button class="btn btn-ghost btn-sm" id="btnLogout" onclick="doLogout()" hidden>退出</button></div>
    </header>
    <div class="banner err" id="linkStale" role="status" hidden><div><b class="b-title">暂时无法读取设备状态</b>请确认电源、网络连接。下方显示上一次读取的数据，操作已暂停，网页将自动重试。</div><button class="btn btn-sm" onclick="runPoll()">重新连接</button></div>
    <div class="banner warn" id="needChange" hidden><div><b class="b-title">请先设置管理员密码</b>当前使用出厂密码，打印管理与升级操作受限。可以先连接 Wi-Fi，再修改密码。</div><button class="btn btn-sm" onclick="tab('sys');$('pw-old').focus()">修改密码</button></div>
    <div class="banner err" id="prStall" hidden><div><b class="b-title">打印机需要检查</b><span id="prStallTxt"></span></div><button class="btn btn-sm" onclick="tab('pr')">查看打印机</button></div>

    <section class="panel on" id="pnl-ov" aria-labelledby="tab-ov">
      <div class="hero">
        <div><div class="hero-eyebrow">当前设备状态</div><h2 id="hero-title">正在连接设备</h2><p id="hero-desc">等待打印机与网络状态更新。</p></div>
        <div class="hero-actions"><button class="btn" onclick="tab('gd')">添加打印机</button><button class="btn btn-ghost" onclick="tab('net')">配置网络</button></div>
      </div>
      <div class="metrics">
        <div class="metric"><label>打印机连接</label><div class="metric-value" id="metric-pr">—</div><small id="metric-pr-detail">等待状态</small></div>
        <div class="metric"><label>Wi-Fi 连接</label><div class="metric-value" id="metric-net">—</div><small id="metric-net-detail">等待状态</small></div>
        <div class="metric"><label>等待打印作业</label><div class="metric-value" id="metric-queue">—</div><small id="metric-queue-detail">同一时间处理一份任务</small></div>
      </div>
      <div class="grid">
        <div class="card">
          <div class="card-title"><h2>打印机信息</h2><span id="p-state" class="badge b-gray">—</span></div>
          <div class="row"><span class="k">型号</span><span class="v" id="p-mdl">—</span></div>
          <div class="row"><span class="k">制造商</span><span class="v" id="p-mfg">—</span></div>
          <div class="row"><span class="k">打印机反馈</span><span id="p-port" class="badge b-gray">—</span></div>
          <div class="row"><span class="k">命令语言</span><span class="v" id="p-cmd">—</span></div>
          <div class="btns"><button class="btn btn-sm" onclick="tab('pr')">打印管理</button></div>
        </div>
        <div class="card">
          <div class="card-title"><h2>打印连接地址</h2><span id="address-mode" class="badge b-gray">—</span></div>
          <p class="subhead" style="margin-top:0">在同一局域网内，可使用以下 IP 与端口添加打印机。</p>
          <div class="row"><span class="k">IP 地址</span><span class="v" id="print-ip">—</span></div>
          <div class="row"><span class="k">协议 / 端口</span><span class="v">RAW / 9100</span></div>
          <div class="btns"><button class="btn btn-sm" id="copy-ip" disabled onclick="copyIP()">复制 IP</button><button class="btn btn-primary btn-sm" onclick="tab('gd')">连接教程</button></div>
          <p class="hint">电脑需要安装对应打印机驱动。</p>
        </div>
        <div class="card">
          <div class="card-title"><h2>当前打印作业</h2><span id="j-active" class="badge b-gray">空闲</span></div>
          <div class="row"><span class="k">客户端</span><span class="v" id="j-client">—</span></div>
          <div class="row"><span class="k">已接收数据</span><span class="v" id="j-recv">—</span></div>
          <div class="row"><span class="k">已发送至 USB</span><span class="v" id="j-sent">—</span></div>
          <div class="row"><span class="k">速率 / 用时</span><span class="v" id="j-rate">—</span></div>
          <details class="details"><summary>通信诊断</summary><div class="row"><span class="k">返回客户端</span><span class="v" id="j-ret">—</span></div><div class="row"><span class="k">占用通道</span><span class="v" id="q-owner">—</span></div><div class="row"><span class="k">收尾阶段</span><span class="v" id="q-finish">—</span></div></details>
          <div class="hint">已发送的数据不等于打印机已完成出纸。</div>
        </div>
        <div class="card">
          <div class="card-title"><h2>等待队列</h2><span class="chip" id="q-count">—</span></div>
          <p class="subhead" style="margin-top:0">按接收顺序处理；仅可取消尚未开始的作业。</p>
          <div id="q-items" class="queue-list"><div class="empty">正在读取队列…</div></div>
          <p class="hint">等待的客户端须保持在线。USB 一次只占用一个通道。</p>
        </div>
      </div>
      <div class="grid">
        <div class="card">
          <h2>运行统计</h2>
          <div class="row"><span class="k">累计作业</span><span class="v" id="s-jobs">0</span></div>
          <div class="row"><span class="k">累计数据量</span><span class="v" id="s-bytes">0 B</span></div>
          <div class="row"><span class="k">失败作业</span><span class="v" id="s-fail">0</span></div>
          <div class="row"><span class="k">最近一次</span><span class="v" id="s-last">—</span></div>
          <details class="details"><summary>异常计数</summary><div class="row"><span class="k">USB 传输错误</span><span class="v" id="s-txerr">0</span></div><div class="row"><span class="k">队列满 / 拒绝</span><span class="v" id="s-rej">0</span></div></details>
        </div>
        <div class="card">
          <h2>设备信息</h2>
          <div class="row"><span class="k">运行时长</span><span class="v" id="y-up">—</span></div>
          <div class="row"><span class="k">固件版本</span><span class="v" id="y-fw">—</span></div>
          <details class="details"><summary>资源使用</summary><div class="row"><span class="k">可用内存</span><span class="v" id="y-heap">—</span></div><div class="row"><span class="k">可用 PSRAM</span><span class="v" id="y-psram">—</span></div></details>
        </div>
      </div>
    </section>

    <section class="panel" id="pnl-pr" aria-labelledby="tab-pr">
      <div class="grid">
        <div class="card">
          <div class="card-title"><h2>打印机连接</h2><span id="u-conn" class="badge b-gray">—</span></div>
          <div class="row"><span class="k">序列号</span><span class="v" id="p-sn">—</span></div>
          <div class="row"><span class="k">设备类别</span><span class="v" id="p-cls">—</span></div>
          <div class="row"><span class="k">端口状态</span><span class="v" id="p-status">—</span></div>
          <div class="row"><span class="k">状态更新</span><span class="v" id="p-age">—</span></div>
          <p class="hint">如无法打印，检查电源、纸张、USB 线和打印机面板错误提示。</p>
        </div>
        <div class="card">
          <h2>打印测试与恢复</h2>
          <p class="subhead">测试设备与打印机之间的连接。</p>
          <div class="btns"><button class="btn btn-primary managed idle" id="btn-testpage" onclick="testPage()">打印测试页</button><button class="btn managed" id="btn-resetprinter" onclick="prnReset()">重新连接 USB</button></div>
          <p class="hint" id="tp-note" hidden>此打印机需要电脑驱动产生打印数据，不支持固件自带测试页。请从电脑打印一页验证连接。</p>
          <p class="hint" id="op-msg" role="status">恢复操作等当前打印任务结束后重连 USB，不发送软复位或测试页。若仍无法连接，请检查 USB 线和打印机面板。</p>
        </div>
        <div class="card">
          <h2>USB 链路详情</h2>
          <div class="row"><span class="k">VID : PID</span><span class="v" id="u-vidpid">—</span></div>
          <div class="row"><span class="k">USB 版本</span><span class="v" id="u-ver">—</span></div>
          <div class="row"><span class="k">传输协议</span><span class="v" id="u-proto">—</span></div>
          <div class="row"><span class="k">IPP-over-USB</span><span id="u-ipp" class="badge b-gray">—</span></div>
          <details class="details"><summary>高级 USB 诊断</summary>
            <div class="row"><span class="k">设备地址</span><span class="v" id="u-addr">—</span></div>
            <div class="row"><span class="k">打印机接口</span><span class="v" id="u-iface">—</span></div>
            <div class="row"><span class="k">Bulk OUT</span><span class="v" id="u-epout">—</span></div>
            <div class="row"><span class="k">Bulk IN</span><span class="v" id="u-epin">—</span></div>
            <div class="row"><span class="k">重枚举次数</span><span class="v" id="u-enum">—</span></div>
            <div class="row"><span class="k">USB 恢复阶段</span><span class="v" id="u-recover-phase">—</span></div>
            <div class="row"><span class="k">恢复错误码</span><span class="v" id="u-recover-err">—</span></div>
            <div class="row"><span class="k">待回收传输</span><span class="v" id="u-pending">—</span></div>
            <div class="btns"><button class="btn btn-sm managed" onclick="downloadDiagnostics()">下载故障诊断</button></div>
            <p class="hint">故障时先导出诊断，再尝试重连，便于定位；不含打印内容或密码。</p>
            <p class="hint" id="p-raw">—</p>
          </details>
        </div>
      </div>
    </section>

    <section class="panel" id="pnl-net" aria-labelledby="tab-net">
      <div class="grid">
        <div class="card">
          <div class="card-title"><h2>无线网络</h2><span id="w-state" class="badge b-gray">—</span></div>
          <div class="row"><span class="k">当前网络</span><span class="v" id="w-ssid">—</span></div>
          <div class="row"><span class="k">IP 地址</span><span class="v" id="w-ip">—</span></div>
          <div class="row"><span class="k">信号强度</span><span class="v" id="w-rssi">—</span></div>
          <div class="bar" aria-hidden="true"><div id="wifi-bar" class="fill"></div></div>
          <p class="hint" id="wifi-advice">等待状态更新。</p>
          <details class="details"><summary>网络诊断</summary>
            <div class="row"><span class="k">近 1 分钟最差</span><span class="v" id="w-rssimin">—</span></div>
            <div class="row"><span class="k">近 1 分钟均值</span><span class="v" id="w-rssiavg">—</span></div>
            <div class="row"><span class="k">离线时长</span><span class="v" id="w-offline">—</span></div>
            <div class="row"><span class="k">断线 / 重连次数</span><span class="v" id="w-cnt">—</span></div>
            <div class="row"><span class="k">当前重试间隔</span><span class="v" id="w-retry">—</span></div>
            <div class="row"><span class="k">备用配网热点</span><span id="w-fb" class="badge b-gray">—</span></div>
          </details>
        </div>
        <div class="card">
          <h2>连接 Wi-Fi</h2>
          <p class="subhead">选择与电脑相同的 2.4GHz 网络。</p>
          <label for="w-sel" class="field">无线网络</label><select id="w-sel"><option value="">请先扫描网络</option></select>
          <label for="w-pass" class="field">Wi-Fi 密码</label><input type="password" id="w-pass" placeholder="开放网络可留空" autocomplete="off">
          <div class="btns"><button class="btn connected idle" id="scan-btn" onclick="scanWifi()">扫描网络</button><button class="btn btn-primary connected idle" id="connect-btn" onclick="connectWifi()">连接网络</button></div>
          <p class="hint" id="wifi-msg" role="status">连接成功后，请将手机或电脑接入相同网络，再使用新的 IP 地址打开管理页面。</p>
        </div>
      </div>
      <div class="card section-gap">
        <h2>找不到设备？</h2>
        <p class="hint" style="margin-top:0">设备断网一段时间后将自动启用备用配网热点 <b>PrintServer-Setup</b>。连接该热点后，访问 <code>http://192.168.4.1</code> 并重新配置网络。已入网设备也可尝试 <code>http://printserver.local</code>（需客户端支持 mDNS）。</p>
      </div>
    </section>

    <section class="panel" id="pnl-gd" aria-labelledby="tab-gd">
      <div class="card">
        <h2>快速连接</h2>
        <p class="subhead">先完成设备连接，再在电脑上安装驱动。打印服务器只负责传输打印数据，不提供万能驱动。</p>
        <div class="setup-steps">
          <div class="step"><b>1</b><div class="steptext"><strong>连接打印机</strong><small>使用 USB 数据线连接打印机并开启电源。</small></div><button class="btn btn-sm" onclick="tab('pr')">查看状态</button></div>
          <div class="step"><b>2</b><div class="steptext"><strong>连接同一局域网</strong><small>打印服务器与电脑连接同一路由器。</small></div><button class="btn btn-sm" onclick="tab('net')">网络设置</button></div>
          <div class="step"><b>3</b><div class="steptext"><strong>安装驱动、添加打印机</strong><small>IP 地址 <code class="ipv">—</code>，RAW 端口 9100</small></div><button class="btn btn-sm" id="guide-copy" disabled onclick="copyIP()">复制 IP</button></div>
        </div>
      </div>
      <div class="grid section-gap">
        <div class="card">
          <h2>Windows 10 / 11</h2>
          <ol>
            <li>安装 <b class="pmdl">该打印机</b> 官方驱动。</li>
            <li>设置 → 蓝牙和其他设备 → 打印机和扫描仪 → 添加设备。</li>
            <li>选择「手动添加」→「使用 TCP/IP 地址或主机名添加打印机」。</li>
            <li>设备类型选 TCP/IP 设备，主机名填 <b class="ipv">—</b>。</li>
            <li>查询失败时点「自定义」，协议选 RAW，端口 <b>9100</b>。</li>
            <li><b>取消勾选「SNMP 状态已启用」</b>，选择已安装驱动。</li>
          </ol>
        </div>
        <div class="card">
          <h2>macOS</h2>
          <ol>
            <li>安装适用于 <b class="pmdl">该打印机</b> 的驱动。</li>
            <li>系统设置 → 打印机与扫描器 → 添加打印机。</li>
            <li>切到 IP 标签页，协议选「HP Jetdirect - Socket」。</li>
            <li>地址填 <b class="ipv">—</b>，队列留空。</li>
            <li>「使用」选对应驱动软件并添加；如显示暂停，检查连接后点恢复。</li>
          </ol>
        </div>
      </div>
      <div class="card section-gap"><h2>兼容性说明</h2><p class="hint" style="margin-top:0">连接地址为 <code>socket://<span class="ipv2">—</span>:9100</code>。是否可从手机直接打印取决于打印机语言、客户端支持及协议兼容性，不保证所有 USB 打印机支持 AirPrint。</p></div>
    </section>

    <section class="panel" id="pnl-sys" aria-labelledby="tab-sys">
      <div class="grid">
        <div class="card">
          <div class="card-title"><h2>在线固件升级</h2><span id="ota-state" class="badge b-gray">—</span></div>
          <p class="subhead" style="margin-top:0">通过设备的安全升级通道检查和安装固件。</p>
          <div class="row"><span class="k">当前版本</span><span class="v" id="ota-current">—</span></div>
          <div class="row"><span class="k">可用版本</span><span class="v" id="ota-latest">—</span></div>
          <div class="bar" id="ota-progress" hidden><div class="fill" id="ota-fill"></div></div>
          <p class="hint" id="ota-msg" role="status">正在读取升级通道状态…</p>
          <div class="btns"><button class="btn btn-primary managed idle" id="ota-check" onclick="otaCommand('check')" disabled>检查更新</button><button class="btn managed idle" id="ota-install" onclick="otaCommand('install')" disabled>安装更新</button></div>
          <p class="hint">升级前请确保网络与电源稳定、打印队列空闲。设备安装完成后会重启。</p>
        </div>
        <div class="card">
          <h2>管理员密码</h2>
          <p class="subhead">设置至少 8 位的独立密码，避免他人修改设备配置。</p>
          <label for="pw-old" class="field">当前密码</label><input type="password" id="pw-old" autocomplete="current-password" placeholder="请输入当前密码">
          <label for="pw-new" class="field">新密码</label><input type="password" id="pw-new" autocomplete="new-password" placeholder="至少 8 位" minlength="8" maxlength="32">
          <label for="pw-new2" class="field">确认新密码</label><input type="password" id="pw-new2" autocomplete="new-password" placeholder="请再输入一次">
          <div class="btns"><button class="btn btn-primary connected" onclick="changePwd()">保存新密码</button></div>
          <p class="hint">更改密码会使其他已登录会话失效。忘记密码可按住设备 BOOT 键 10 秒恢复出厂状态。</p>
        </div>
        <div class="card">
          <h2>手动固件升级</h2>
          <p class="subhead">适用于维护人员；仅使用与此设备型号匹配的官方 .bin 固件，不要安装来源不明的文件。</p>
          <label for="fw-file" class="field">固件文件</label><input type="file" id="fw-file" accept=".bin">
          <label for="fw-pw" class="field">OTA 密码（若已设置）</label><input type="password" id="fw-pw" placeholder="未设置可留空" autocomplete="off">
          <div class="btns"><button class="btn btn-primary managed idle" id="fw-btn" onclick="doOta()">上传并升级</button></div>
          <div class="bar"><div class="fill" id="fw-bar"></div></div>
          <p class="hint" id="fw-msg" role="status">安装时不要断开电源。完成后设备会自动重启。</p>
        </div>
        <div class="card">
          <h2>设备维护</h2>
          <p class="hint" style="margin-top:0">重启会中断当前连接，请在打印任务全部结束后操作。</p>
          <div class="btns"><button class="btn managed idle" onclick="restart()">重启设备</button></div>
          <details class="details"><summary>恢复出厂设置</summary><p class="hint" style="color:var(--err)">将清除 Wi-Fi 配置和管理员密码，需要重新配网。此操作不可撤销。</p><div class="btns"><button class="btn btn-danger connected idle" onclick="factoryReset()">恢复出厂设置</button></div></details>
        </div>
      </div>
    </section>
    <div class="foot">PrintServer · 本地设备控制台</div>
  </main>
</div>
<div class="mask" id="loginMask" role="dialog" aria-modal="true" aria-labelledby="login-title">
  <div class="login">
    <div class="brandmark" aria-hidden="true"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linejoin="round"><path d="M6 8V3h12v5M6 17H3V9h18v8h-3M6 14h12v7H6z"/></svg></div>
    <h2 id="login-title">管理控制台</h2>
    <p class="hint" id="lgHint">登录后连接网络及管理打印机。</p>
    <form onsubmit="doLogin();return false" id="loginForm">
      <label for="lgUser" class="field">账号</label><input id="lgUser" type="text" autocomplete="username" placeholder="管理员账号" value="admin">
      <label for="lgPass" class="field">密码</label><input id="lgPass" type="password" autocomplete="current-password" placeholder="管理员密码">
      <div class="btns"><button type="submit" class="btn btn-primary" id="login-btn">登录</button></div>
      <p class="hint" id="lgMsg" role="status"></p>
    </form>
    <div class="login-foot hint">新设备默认账号及密码均为 <b>admin</b>。首次登录请立即更改密码。<br>忘记密码：长按设备 BOOT 键 10 秒恢复出厂状态。</div>
  </div>
</div>
<div id="toast" aria-live="polite" aria-atomic="false"></div>
<script>
function $(i){return document.getElementById(i)}
function val(i,v){$(i).textContent=(v===null||v===undefined||v==='')?'—':v}
function show(i,on){$(i).hidden=!on}
function kb(b){b=Number(b)||0;if(b<1024)return b+' B';if(b<1048576)return (b/1024).toFixed(1)+' KB';return (b/1048576).toFixed(2)+' MB'}
function ups(s){s=Math.max(0,Number(s)||0);var d=Math.floor(s/86400),h=Math.floor((s%86400)/3600),m=Math.floor((s%3600)/60),x=Math.floor(s%60);
  return (d?d+'天 ':'')+h+'时 '+m+'分 '+x+'秒'}
function usbVer(h){h=String(h||'0');while(h.length<4)h='0'+h;return parseInt(h.substr(0,2),16)+'.'+h.substr(2)}
function setB(id,cls,txt){var e=$(id);e.className='badge '+cls;e.textContent=txt}
function toast(m,t){var d=document.createElement('div');d.className='tst '+(t||'');d.textContent=m;$('toast').appendChild(d);
  while($('toast').children.length>3)$('toast').removeChild($('toast').firstChild);
  setTimeout(function(){if(d.parentNode)d.parentNode.removeChild(d)},t==='err'?6500:4000)}
function hint(id,t,tone){var e=$(id);e.className='hint'+(tone?' '+tone:'');e.textContent=t}
var AUTH={authRequired:true,authenticated:false,needChange:false};
var activeTab='ov',fresh=false,channelBusy=true,channelActive=true,recoveryActive=false,recovery=false,attached=false,testPending=false,resetPending=false,ipAddress='',pollRunning=false,lastAuth=0,actionCount=0;
var localUploading=false,wifiBusy=false,loginBusy=false,otaAction=false,otaKnown=false,otaStatus=null;
var queueKey=null,lastOps={t:-1,r:-1};
var titles={ov:'设备概览',pr:'打印管理',net:'网络设置',gd:'添加打印机',sys:'系统维护'};
function tab(t){
  if(!titles[t])return;activeTab=t;
  Object.keys(titles).forEach(function(id){
    $('pnl-'+id).className='panel'+(id===t?' on':'');
    var b=$('tab-'+id);b.className='tab'+(id===t?' active':'');
    if(id===t)b.setAttribute('aria-current','page');else b.removeAttribute('aria-current');
  });
  val('page-title',titles[t]);document.title=titles[t]+' · PrintServer';window.scrollTo(0,0);
  if(t==='sys')runPoll();
}
function authOk(){return !AUTH.authRequired||AUTH.authenticated}
function remoteBusy(){return !!(otaStatus&&otaStatus.busy)}
function updateControls(){
  var locked=!fresh||!authOk()||localUploading||remoteBusy();
  document.querySelectorAll('.connected,.managed').forEach(function(e){
    e.disabled=locked||(e.classList.contains('managed')&&AUTH.authRequired&&AUTH.needChange)||
      (e.classList.contains('idle')&&(channelBusy||wifiBusy));
  });
  $('fw-btn').disabled=$('fw-btn').disabled||recovery;
  $('btn-testpage').disabled=$('btn-testpage').disabled||!attached||recovery||testPending;
  $('btn-resetprinter').disabled=$('btn-resetprinter').disabled||channelActive||wifiBusy||resetPending||recoveryActive;
  $('ota-check').disabled=locked||(AUTH.authRequired&&AUTH.needChange)||channelBusy||wifiBusy||otaAction||!otaKnown||!otaStatus||!otaStatus.configured;
  $('ota-install').disabled=$('ota-check').disabled||recovery||!otaStatus||!otaStatus.available;
  $('copy-ip').disabled=$('guide-copy').disabled=!fresh||!ipAddress;
}
function needLogin(){
  AUTH.authenticated=false;fresh=false;show('loginMask',true);show('btnLogout',false);$('app').setAttribute('inert','');$('app').setAttribute('aria-hidden','true');
  updateControls();
}
function hideLogin(){
  show('loginMask',false);show('btnLogout',AUTH.authRequired);$('app').removeAttribute('inert');$('app').removeAttribute('aria-hidden');
}
function api(url,options){
  options=options||{};options.credentials='same-origin';options.cache='no-store';
  var abort=typeof AbortController!=='undefined'?new AbortController():null;
  var timer=abort?setTimeout(function(){abort.abort()},6500):0;
  if(abort)options.signal=abort.signal;
  function clear(){if(timer)clearTimeout(timer)}
  return fetch(url,options).then(function(r){
    return r.json().catch(function(){return {error:'设备返回无效响应'}}).then(function(d){
      clear();return {status:r.status,ok:r.ok,data:d||{}};
    });
  }).catch(function(e){clear();throw e});
}
function apiError(d){
  if(d.error==='default-password')return '请先修改出厂管理员密码';
  if(d.error==='cross-origin')return '请求被拒绝，请从设备地址直接访问';
  if(d.error==='unauthorized')return '会话已过期，请重新登录';
  return d.error||'操作失败，请稍后重试';
}
function post(url,body,login){
  actionCount++;
  return api(url,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body||''})
    .then(function(r){
      if(r.status===401&&!login)needLogin();
      var d=r.data;
      return r.ok&&d.success===true?d:{success:false,error:apiError(d)};
    }).catch(function(){return {success:false,error:'连接中断，未能确认操作结果'};})
    .then(function(d){actionCount--;return d});
}
function doLogin(){
  if(loginBusy)return;
  var u=$('lgUser').value,p=$('lgPass').value;
  if(!u||!p){hint('lgMsg','请输入账号及密码','err');return}
  loginBusy=true;$('login-btn').disabled=true;hint('lgMsg','正在登录…');
  post('/api/auth/login','user='+encodeURIComponent(u)+'&pass='+encodeURIComponent(p),true).then(function(d){
    loginBusy=false;$('login-btn').disabled=false;
    if(d.success){$('lgPass').value='';hint('lgMsg','');AUTH.authenticated=true;AUTH.needChange=!!d.needChange;hideLogin();show('needChange',AUTH.needChange);
      lastAuth=0;toast('登录成功','ok');runPoll();}
    else{hint('lgMsg',d.error,'err');$('lgPass').focus();}
  });
}
function doLogout(){
  post('/api/auth/logout','').then(function(d){if(d.success){needLogin();toast('已退出登录','ok')}else toast(d.error,'err')});
}
function changePwd(){
  var o=$('pw-old').value,n=$('pw-new').value,n2=$('pw-new2').value;
  if(!o||!n||n!==n2){toast('请完整填写并确认两次新密码一致','err');return}
  if(n.length<8||n.length>32){toast('密码长度应为 8–32 位','err');return}
  post('/api/auth/passwd','oldpass='+encodeURIComponent(o)+'&newpass='+encodeURIComponent(n)+'&newpass2='+encodeURIComponent(n2))
  .then(function(d){if(d.success){toast('密码已更新','ok');['pw-old','pw-new','pw-new2'].forEach(function(id){$(id).value='' });AUTH.needChange=false;show('needChange',false);updateControls();lastAuth=0;runPoll()}else toast(d.error,'err')});
}
function pollAuth(){
  return api('/api/auth/state').then(function(r){
    if(!r.ok)throw new Error('auth');AUTH=r.data;lastAuth=Date.now();
    if(authOk())hideLogin();else needLogin();
    show('needChange',AUTH.authRequired&&AUTH.authenticated&&AUTH.needChange);
    if(!authOk()&&AUTH.locked)hint('lgMsg','登录暂时锁定，请约 '+Math.ceil((Number(AUTH.lockMs)||0)/1000)+' 秒后重试。','err');
  });
}
function stale(){
  fresh=false;otaKnown=false;$('live-indicator').className='live-indicator bad';val('live-indicator','连接中断');show('linkStale',authOk());
  if(authOk()){val('hero-title','设备状态暂不可用');val('hero-desc','下方为上一次读取的数据。请检查网络，系统正在自动重试。')}
  else if(!loginBusy)hint('lgMsg','暂时无法连接设备，请检查网络。','err');
  updateControls();
}
function render(d){
  var p=d.printer,w=d.wifi,s=d.stats,u=d.usb,j=d.job,q=d.queue||{owner:0,items:[],capacity:4};
  if(!p||!w||!s||!u||!j||!Array.isArray(q.items))throw new Error('invalid status');
  fresh=true;show('linkStale',false);$('live-indicator').className='live-indicator good';val('live-indicator','设备在线');
  var ps=p.state,mdl=p.mdl||'USB 打印机',prText,prClass,detail;
  recovery=!!p.recoveryRequired;recoveryActive=!!p.recoveryActive;attached=!!u.attached;testPending=!!(d.ops&&d.ops.testpage===1);resetPending=!!(d.ops&&d.ops.usbReset===1);
  if(recoveryActive){prText='USB 重连中';prClass='b-blue';detail=p.recoveryPhase||'重新枚举打印设备'}
  else if(recovery||p.stalled){prText='待恢复';prClass='b-red';detail='请检查打印机状态'}
  else if(p.portStatusValid&&p.paperOut){prText='缺纸';prClass='b-red';detail='请添加纸张'}
  else if(p.portStatusValid&&p.error){prText='打印机报错';prClass='b-red';detail='请检查打印机面板'}
  else if(p.portStatusValid&&p.offline){prText='离线';prClass='b-yellow';detail='请确认打印机已就绪'}
  else if(ps===3){prText='通信中';prClass='b-blue';detail='正在传输打印数据'}
  else if(ps===2){prText='已就绪';prClass='b-green';detail=p.portStatusValid?'打印机反馈正常':'打印机反馈状态不可读'}
  else if(ps===1){prText='初始化中';prClass='b-yellow';detail='正在识别设备'}
  else{prText='未连接';prClass='b-red';detail='请检查打印机和 USB 线'}
  setB('p-state',prClass,prText);
  if(!p.portStatusValid)setB('p-port','b-gray','状态不可读');
  else if(p.paperOut)setB('p-port','b-red','缺纸');
  else if(p.error)setB('p-port','b-red','打印机报错');
  else if(p.offline)setB('p-port','b-yellow','离线');
  else setB('p-port','b-green','正常');
  var ip=w.ip||'192.168.4.1';ipAddress=w.connected?ip:'';
  val('topSub',mdl+' · '+ip);val('topFw','v'+s.fw);val('y-fw',s.fw);
  val('metric-pr',prText);val('metric-pr-detail',p.mdl||detail);
  val('metric-net',w.connected?'已连接':w.mode==='ap'?'待配网':'未连接');
  val('metric-net-detail',w.connected?(w.ssid||ip)+(w.rssi?' · '+w.rssi+' dBm':''):'连接 2.4GHz Wi-Fi');
  val('metric-queue',q.items.length+' 份');val('metric-queue-detail',j.active||q.owner===1||q.owner===2?'正在处理打印任务':q.owner!==0?'通道占用中':'当前通道空闲');
  var heroTitle='打印连接已就绪',heroDesc='可在同一局域网内添加 '+mdl+'，使用匹配驱动发送打印任务。';
  if(AUTH.needChange&&AUTH.authRequired){heroTitle='请修改管理员密码';heroDesc='设置新密码后即可使用设备全部管理功能。'}
  else if(recoveryActive){heroTitle='正在自动重连 USB';heroDesc=p.recoveryPhase||'正在恢复打印连接，请勿断电。'}
  else if(recovery||p.stalled){heroTitle='打印机需要恢复';heroDesc='检查打印机面板和 USB 数据线。打开打印管理可手动重新连接 USB。'}
  else if(!w.connected){heroTitle='请连接无线网络';heroDesc='进入网络设置，将设备接入日常使用的 2.4GHz Wi-Fi。'}
  else if(ps===0||ps===1||!p.connected){heroTitle=ps===1?'正在识别打印机':'等待连接打印机';heroDesc=detail+'。完成连接后再添加打印机。'}
  else if(prClass==='b-red'||prClass==='b-yellow'){heroTitle=prText;heroDesc=detail+'，处理后再发送打印任务。'}
  else if(q.owner!==0||j.active){heroTitle=q.owner===1||q.owner===2||j.active?'正在传输打印任务':'打印通道占用中';heroDesc=q.items.length?'还有 '+q.items.length+' 份任务等待处理。':'发送完成后请等待打印机实际出纸。'}
  val('hero-title',heroTitle);val('hero-desc',heroDesc);
  val('print-ip',ipAddress||'尚未入网');setB('address-mode',w.connected?'b-green':'b-yellow',w.connected?'已入网':'待配网');
  document.querySelectorAll('.pmdl').forEach(function(e){e.textContent=p.mdl||'该打印机'});
  document.querySelectorAll('.ipv,.ipv2').forEach(function(e){e.textContent=ipAddress||'待配网'});
  val('p-mdl',p.mdl);val('p-mfg',p.mfg);val('p-cmd',p.cmd);val('p-sn',p.sern);val('p-cls',p.cls);val('p-status',p.statusText);
  show('btn-testpage',p.testPageOk!==false);show('tp-note',p.testPageOk===false);
  val('p-age',p.portStatusValid?(p.statusAge/1000).toFixed(1)+' 秒前':'—');
  val('p-raw',p.deviceId?'Device ID: '+p.deviceId:'该机型未提供 Device ID');
  show('prStall',!!p.stalled||recovery);
  val('prStallTxt',(p.stallReason?p.stallReason+'。':'')+'请检查缺纸、卡纸或打印机错误；必要时重新连接 USB 线或重启打印机。');
  setB('u-conn',u.attached?'b-green':'b-red',u.attached?'已连接':'未连接');
  val('u-vidpid',u.attached?u.vid+':'+u.pid:'—');val('u-ver',u.attached?usbVer(u.bcdUsb):'—');
  val('u-addr',u.attached?u.devAddr:'—');val('u-iface',u.attached?'#'+u.iface+' ('+u.ifaceClass+'/'+u.subClass+')':'—');
  val('u-proto',u.attached?({1:'单向',2:'双向 (1284)',3:'IEEE 1284.4'}[u.protocol]||'其他 '+u.protocol):'—');
  val('u-epout',u.attached?'0x'+u.epOut+' · '+u.epOutMps+' 字节/包':'—');val('u-epin',u.attached?'0x'+u.epIn+' · '+u.epInMps+' 字节/包':'—');
  setB('u-ipp',u.attached&&u.ipp?'b-blue':'b-gray',u.attached?(u.ipp?'支持 · '+u.ippIfaces+' 接口':'未检测到'):'—');val('u-enum',u.enumCount);val('u-recover-phase',p.recoveryPhase);val('u-recover-err',p.recoveryError);val('u-pending',d.diagnostics&&d.diagnostics.usbPending);
  setB('j-active',j.active?'b-blue':'b-gray',j.active?'传输中':'空闲');
  val('j-client',j.active?(j.client||'未知'):'—');val('j-recv',j.active?kb(j.bytesReceived):'—');val('j-sent',j.active?kb(j.bytesSent):'—');val('j-ret',j.active?kb(j.bytesReturned):'—');
  val('j-rate',j.active?((j.elapsed>500?(j.bytesReceived/1024/(j.elapsed/1000)).toFixed(1)+' KB/s':'—')+' / '+(j.elapsed/1000).toFixed(1)+' 秒'):'—');
  val('q-owner',['空闲','RAW','IPP','USB/IP 独占','维护'][q.owner]||'未知');
  val('q-finish',d.diagnostics&&d.diagnostics.finish);
  val('q-count',q.items.length+' / '+q.capacity);channelActive=q.owner!==0||j.active;channelBusy=channelActive||q.items.length>0;
  var key=JSON.stringify(q.items.map(function(e){return [e.id,e.kind,e.peer]}));
  if(queueKey!==key){
    queueKey=key;var list=$('q-items');list.textContent='';
    if(!q.items.length){var empty=document.createElement('div');empty.className='empty';empty.textContent='没有等待中的打印任务';list.appendChild(empty)}
    q.items.forEach(function(e,i){
      var row=document.createElement('div');row.className='row';
      var lbl=document.createElement('div');lbl.className='queue-label';
      var title=document.createElement('strong');title.textContent=(i+1)+'. 作业 #'+e.id;
      var sub=document.createElement('small');sub.textContent=(e.kind===1?'RAW':'IPP')+' · '+e.peer;lbl.appendChild(title);lbl.appendChild(sub);
      var button=document.createElement('button');button.className='btn btn-sm btn-ghost managed';button.textContent='取消';button.setAttribute('aria-label','取消等待作业 #'+e.id);
      button.onclick=function(){if(!confirm('取消等待作业 #'+e.id+'？'))return;button.disabled=true;
        post('/api/queue/cancel','id='+encodeURIComponent(e.id)).then(function(r){toast(r.success?'等待作业已取消':r.error,r.success?'ok':'err');runPoll();updateControls()})};
      row.appendChild(lbl);row.appendChild(button);list.appendChild(row);
    });
  }
  val('s-jobs',s.totalJobs);val('s-bytes',kb(s.totalBytes));val('s-fail',s.failedJobs);val('s-txerr',s.txErrors);val('s-rej',s.rejected);val('s-last',s.lastJob);
  val('y-up',ups(s.uptime));val('y-heap',kb(s.freeHeap));val('y-psram',kb(s.freePsram));
  setB('w-state',w.connected?'b-green':w.mode==='ap'?'b-yellow':'b-red',w.connected?'已连接':w.mode==='ap'?'配网模式':'已断线');
  var signal=w.rssi>=-60?'良好':w.rssi>=-75?'一般':'较弱';
  val('w-ssid',w.ssid);val('w-ip',ip);val('w-rssi',w.connected?w.rssi+' dBm · '+signal:'—');
  $('wifi-bar').style.width=w.connected?Math.max(0,Math.min(100,(w.rssi+100)*2))+'%':'0%';
  val('wifi-advice',!w.connected?'请连接附近可用的 2.4GHz Wi-Fi。':w.rssi<-75?'信号较弱，建议靠近路由器，避免打印过程断线。':w.rssi<-60?'信号一般，若经常断线，建议减小距离。':'信号良好。');
  val('w-rssimin',w.rssiMin?w.rssiMin+' dBm':'—');val('w-rssiavg',w.rssiAvg?w.rssiAvg+' dBm':'—');
  val('w-offline',w.connected?'在线':w.offlineMs>0?ups(Math.floor(w.offlineMs/1000)):'离线');val('w-cnt',w.disconnects+' 次 / '+w.reconnects+' 次');val('w-retry',(w.retryMs/1000)+' 秒');
  setB('w-fb',w.fallbackAp?'b-yellow':'b-gray',w.fallbackAp?'已开启':'未开启');
  if(d.ops){
    if(lastOps.t!==d.ops.testpage){
      if(d.ops.testpage===1)hint('op-msg','测试页请求已排队，等待设备执行。');
      if(d.ops.testpage===2||d.ops.testpage===3){hint('op-msg','测试页：'+d.ops.testpageMsg,d.ops.testpage===2?'ok':'err');if(lastOps.t>=0)toast('测试页：'+d.ops.testpageMsg,d.ops.testpage===2?'ok':'err')}
      lastOps.t=d.ops.testpage;
    }
    if(lastOps.r!==d.ops.usbReset){
      if(d.ops.usbReset===1)hint('op-msg','重连 USB 请求已提交，等待设备执行。');
      if(d.ops.usbReset===2||d.ops.usbReset===3){hint('op-msg',d.ops.usbResetMsg,d.ops.usbReset===2?'ok':'err');if(lastOps.r>=0)toast(d.ops.usbResetMsg,d.ops.usbReset===2?'ok':'err')}
      lastOps.r=d.ops.usbReset;
    }
  }
  updateControls();
}
var otaLabels={unconfigured:['b-gray','未配置'],idle:['b-gray','待检查'],checking:['b-blue','检查中'],current:['b-green','已是最新'],available:['b-blue','有新版本'],installing:['b-blue','安装中'],rebooting:['b-green','正在重启'],error:['b-red','发生错误']};
function pollOta(){
  return api('/api/ota/status').then(function(r){
    if(r.status===401){needLogin();return}
    if(!r.ok)throw new Error('ota');
    var d=r.data,label=otaLabels[d.state]||['b-gray','待检查'];otaStatus=d;otaKnown=true;
    setB('ota-state',label[0],label[1]);val('ota-current',d.currentVersion);val('ota-latest',d.latestVersion);
    show('ota-progress',d.state==='installing'||d.state==='rebooting');
    var progress=Math.max(0,Math.min(100,Number(d.progress)||0));$('ota-fill').style.width=progress+'%';
    var m=d.configured?(d.message||'点击检查更新。'):'升级通道尚未启用，请联系设备提供方。可以暂时使用手动升级功能。';
    if(d.state==='installing')m+=' ('+progress+'%)';
    hint('ota-msg',m,d.state==='error'?'err':d.state==='current'?'ok':'');updateControls();
  }).catch(function(){
    otaKnown=false;setB('ota-state','b-gray','暂不可用');hint('ota-msg','暂时无法读取在线升级状态，请检查连接后重试。','err');updateControls();
  });
}
function otaCommand(kind){
  if(otaAction||!otaKnown||!otaStatus||!otaStatus.configured)return;
  if(kind==='install'&&!confirm('确认安装固件 '+otaStatus.latestVersion+'？设备将重启，请确保电源和网络稳定、打印任务已结束。'))return;
  otaAction=true;updateControls();
  post('/api/ota/'+kind,kind==='install'?'version='+encodeURIComponent(otaStatus.latestVersion):'').then(function(d){
    otaAction=false;
    if(d.success){otaStatus.busy=true;otaStatus.state=kind==='check'?'checking':'installing';setB('ota-state','b-blue',kind==='check'?'检查中':'安装中');hint('ota-msg','请求已接受，等待设备执行。')}
    else hint('ota-msg',d.error,'err');
    updateControls();runPoll();
  });
}
function runPoll(){
  if(document.hidden||pollRunning||localUploading||wifiBusy||actionCount||loginBusy)return Promise.resolve();
  pollRunning=true;
  var authNeeded=!lastAuth||Date.now()-lastAuth>20000;
  return (authNeeded?pollAuth():Promise.resolve()).then(function(){
    if(!authOk())return;
    return api('/api/status').then(function(r){
      if(r.status===401){needLogin();return}
      if(!r.ok)throw new Error('status');
      render(r.data);
      if(activeTab==='sys'||remoteBusy()||!otaKnown)return pollOta();
    });
  }).catch(stale).then(function(){pollRunning=false});
}
function copyIP(){
  if(!ipAddress||!fresh)return;
  function fallback(){var a=document.createElement('textarea');a.value=ipAddress;a.style.cssText='position:fixed;top:0;left:-2000px';document.body.appendChild(a);a.select();
    var ok=false;try{ok=document.execCommand('copy')}catch(e){}a.remove();if(ok)toast('IP 地址已复制','ok');else window.prompt('请手动复制 IP 地址',ipAddress)}
  if(navigator.clipboard&&navigator.clipboard.writeText){navigator.clipboard.writeText(ipAddress).then(function(){toast('IP 地址已复制','ok')}).catch(fallback)}else fallback();
}
function scanWifi(){
  if(wifiBusy)return;wifiBusy=true;updateControls();var sel=$('w-sel');sel.textContent='';var start=document.createElement('option');start.value='';start.textContent='正在扫描…';sel.appendChild(start);
  var t0=Date.now(),seq0=-1,first=true;
  hint('wifi-msg','正在扫描周围的无线网络，可能需要十几秒。');
  function done(d,error){
    wifiBusy=false;sel.textContent='';var ph=document.createElement('option');ph.value='';ph.textContent='请选择网络';sel.appendChild(ph);
    var list=(d&&Array.isArray(d.list))?d.list:[];list.sort(function(a,b){return b.rssi-a.rssi});
    list.forEach(function(n){var o=document.createElement('option');o.value=n.ssid;o.textContent=n.ssid+' ('+n.rssi+' dBm)'+(n.secure?' · 加密':' · 开放');sel.appendChild(o)});
    if(error||!list.length)hint('wifi-msg',error||(d&&d.err?'扫描失败，请重试。':'未扫描到网络。请确认路由器开启 2.4GHz。'),'err');
    else hint('wifi-msg','已找到 '+list.length+' 个网络，请选择后输入密码。','ok');
    updateControls();runPoll();
  }
  function poll(){
    api('/api/wifi/scan'+(first?'?start=1':'')).then(function(r){
      if(r.status===401){needLogin();done(null,'登录已过期');return}
      var d=r.data;if(d.busy){done(null,'打印通道正忙，请稍后扫描');return}
      if(!r.ok){done(null,apiError(d));return}
      if(first){first=false;seq0=d.seq}
      if(d.seq!==seq0&&!d.scanning){done(d);return}
      if(Date.now()-t0<25000)setTimeout(poll,1000);else done(d);
    }).catch(function(){if(Date.now()-t0<25000)setTimeout(poll,1500);else done(null,'扫描超时，请检查设备热点连接。')});
  }
  poll();
}
function connectWifi(){
  if(wifiBusy)return;var s=$('w-sel').value,p=$('w-pass').value;
  if(!s){hint('wifi-msg','请先扫描并选择无线网络。','err');return}
  if(p.length&&(p.length<8||p.length>63)){hint('wifi-msg','Wi-Fi 密码应为 8–63 位，开放网络留空。','err');return}
  wifiBusy=true;updateControls();hint('wifi-msg','正在连接 '+s+'，请保持与设备的连接。');
  function done(msg,tone){wifiBusy=false;hint('wifi-msg',msg,tone);updateControls();runPoll()}
  post('/api/wifi/connect','ssid='+encodeURIComponent(s)+'&password='+encodeURIComponent(p)).then(function(d){
    if(!d.success){done(d.error,'err');return}
    var t0=Date.now();
    function poll(){
      api('/api/wifi/connect-state').then(function(r){
        if(r.status===401){needLogin();done('登录已过期，请重新登录。','err');return}
        if(!r.ok)throw new Error('connect');var c=r.data;
        if(c.state===2){$('w-pass').value='';done('连接成功。请将手机/电脑接入 '+c.ssid+' 后访问 http://'+c.ip,'ok');return}
        if(c.state===3){done('连接失败：请确认密码与信号强度。原配置未改动。','err');return}
        if(Date.now()-t0<40000)setTimeout(poll,1500);else done('连接超时，请检查网络。','err');
      }).catch(function(){if(Date.now()-t0<40000)setTimeout(poll,2000);else done('与设备连接中断：若已切换网络，请尝试访问 http://printserver.local','err')});
    }poll();
  });
}
async function downloadDiagnostics(){
  try {
    var a=await api('/api/status'),b=await api('/api/debug');
    if(a.status===401||b.status===401){needLogin();return}
    if(!a.ok||!b.ok){toast('无法读取诊断，请检查设备连接','err');return}
    var d=a.data,debug=b.data;
    // Exclude document fragments and device/user identifiers not needed for support.
    if(d.job){delete d.job.headHex;delete d.job.tailHex;delete d.job.client}
    if(d.printer){delete d.printer.deviceId;delete d.printer.sern}
    if(d.wifi){delete d.wifi.ssid;delete d.wifi.ip}
    if(d.queue&&d.queue.items)d.queue.items.forEach(function(x){delete x.peer});
    var blob=new Blob([JSON.stringify({status:d,debug:debug},null,2)],{type:'application/json'});
    var link=document.createElement('a');link.href=URL.createObjectURL(blob);
    link.download='printserver-diagnostics.json';document.body.appendChild(link);link.click();
    setTimeout(function(){URL.revokeObjectURL(link.href);link.remove()},1000);
    toast('故障诊断已下载','ok');
  }catch(e){toast('诊断下载失败，请检查设备连接','err')}
}
function command(url,label,wait){
  post(url,'').then(function(d){if(!d.success){toast(d.error,'err');return}toast(label,'ok');if(wait){fresh=false;updateControls();setTimeout(function(){location.reload()},wait)}else runPoll()});
}
function restart(){if(confirm('确定重启设备？请确认所有打印任务已结束。'))command('/api/restart','设备正在重启…',11000)}
function factoryReset(){if(confirm('确认恢复出厂设置？这将清除 Wi-Fi 配置和管理员密码，需重新配网。')&&confirm('再次确认：恢复出厂设置不可撤销。'))command('/api/factory-reset','正在恢复出厂设置…',11000)}
function testPage(){command('/api/testpage','已提交测试页请求，设备空闲时执行。')}
function prnReset(){if(confirm('确认重新连接 USB？不会发送软复位或重打失败作业。'))command('/api/printer/reset','已提交 USB 重连请求，等待设备执行。')}
function doOta(){
  if(localUploading||remoteBusy())return;var f=$('fw-file').files[0],pw=$('fw-pw').value;
  if(!f||!f.size||!/\.bin$/i.test(f.name)){hint('fw-msg','请选择有效的 .bin 固件文件。','err');return}
  if(!confirm('确认安装 '+f.name+'？请确认固件适配设备，升级期间禁止断电。'))return;
  localUploading=true;updateControls();var fd=new FormData();if(pw)fd.append('pw',pw);fd.append('firmware',f,f.name);
  var x=new XMLHttpRequest();x.open('POST','/api/ota',true);x.withCredentials=true;x.timeout=300000;
  x.upload.onprogress=function(e){if(e.lengthComputable){var p=Math.round(e.loaded*100/e.total);$('fw-bar').style.width=p+'%';hint('fw-msg','正在传输固件 '+p+'%')}};
  function fail(t){localUploading=false;hint('fw-msg',t,'err');$('fw-bar').style.width='0%';updateControls();runPoll()}
  x.onload=function(){
    var d={};try{d=JSON.parse(x.responseText)}catch(e){}
    if(x.status>=200&&x.status<300&&d.success){$('fw-pw').value='';hint('fw-msg','安装成功，设备正在重启。约 15 秒后刷新页面。','ok');setTimeout(function(){location.reload()},15000)}
    else{if(x.status===401)needLogin();fail('升级失败：'+(d.error||'设备未确认安装完成'))}
  };
  x.onerror=function(){fail('连接中断，未能确认升级结果。请等待设备恢复连接后检查版本。')};
  x.ontimeout=x.onerror;x.onabort=x.onerror;x.send(fd);hint('fw-msg','正在开始上传…');
}
runPoll();setInterval(runPoll,2500);
document.addEventListener('visibilitychange',function(){if(!document.hidden){lastAuth=0;runPoll()}})
</script>
</body>
</html>
)rawliteral";

void WebUI::_sendPage() {
  _server.send_P(200, PSTR("text/html; charset=utf-8"), PAGE_HTML);
}

// ---------------------------------------------------------------
// Online object storage OTA. Writes require custom admin password & same origin.
bool WebUI::otaOperationBusy() { return g_otaBusy.load() || _objectOta.busy(); }

bool WebUI::_allowDuringUpgrade() {
  if(!otaOperationBusy()) return true;
  _server.send(409,"application/json; charset=utf-8",
    "{\"success\":false,\"error\":\"升级操作进行中，请稍候\"}");
  return false;
}

void WebUI::_handleObjectOtaStatus() {
  if(!_requireAuth(true)) return;
  auto status=_objectOta.status();
  String j="{\"configured\":"+String(status.configured?"true":"false");
  j+=",\"busy\":"+String(status.busy?"true":"false");
  j+=",\"available\":"+String(status.available?"true":"false");
  j+=",\"state\":\""+String(status.state)+"\"";
  j+=",\"currentVersion\":\""+String(FW_VERSION)+"\"";
  j+=",\"latestVersion\":\""+_jsonEscape(status.latestVersion)+"\"";
  j+=",\"progress\":"+String(status.progress);
  j+=",\"message\":\""+_jsonEscape(status.message)+"\"}";
  _server.sendHeader("Cache-Control","no-store");
  _server.send(200,"application/json; charset=utf-8",j);
}

void WebUI::_handleObjectOtaCheck() {
  if(!_requireAuth()) return;
  // Unlike ordinary developer switches, OTA never permits anonymous operation.
#if !AUTH_ENABLED
  _server.send(403,"application/json","{\"error\":\"online OTA requires authentication\"}"); return;
#endif
  String error;
  bool ok=_objectOta.requestCheck(error);
  _server.send(ok?202:409,"application/json; charset=utf-8",ok?"{\"success\":true}":
     "{\"success\":false,\"error\":\""+_jsonEscape(error)+"\"}");
}

void WebUI::_handleObjectOtaInstall() {
  if(!_requireAuth()) return;
#if !AUTH_ENABLED
  _server.send(403,"application/json","{\"error\":\"online OTA requires authentication\"}"); return;
#endif
  String error;
  bool ok=_objectOta.requestInstall(_server.arg("version"),error);
  _server.send(ok?202:409,"application/json; charset=utf-8",ok?"{\"success\":true}":
     "{\"success\":false,\"error\":\""+_jsonEscape(error)+"\"}");
}

// ---------------------------------------------------------------
// Manual OTA: keep separate local rescue path, same atomic gate and USB park.
// This legacy path intentionally accepts administrator-selected local images;
// the signed production channel does not accept arbitrary URLs or file uploads.
void WebUI::_finishManualOta() {
  if(_manualOtaOwnsGate) {
    otaResumeHardware(_printSvr);
    _manualOtaOwnsGate=false;
  }
}

void WebUI::_handleOtaUpload() {
  HTTPUpload& up = _server.upload();
  if(up.status==UPLOAD_FILE_START) {
    // One authorized app image per HTTP request; don't accept a second file.
    if(_otaFileSeen) {
      _otaRejected=true; _otaError="一次只允许上传一个固件文件"; return;
    }
    _otaFileSeen=true;
    _otaFileComplete=false;
    _otaError="";
    _otaRejected=false;
    if(!_sameOrigin() || !_reqToken().length() || !_auth.validate(_reqToken()) || !_auth.hasCustomPassword()) {
      _otaRejected=true; _otaError="未登录、跨站请求或仍在使用出厂默认密码"; return;
    }
    if(strlen(OTA_PASSWORD)>0 && _server.arg("pw")!=String(OTA_PASSWORD)) {
      _otaRejected=true; _otaError="密码错误"; return;
    }
    if(_objectOta.busy() || _wifi.radioBusy() || _printer.needsRecovery() || _printer.closePending() ||
       _printSvr.testPageState()==OP_PENDING || _printSvr.resetState()==OP_PENDING || !_printSvr.reserveOta()) {
      _otaRejected=true; _otaError="有打印作业、网络/升级或维护操作，请空闲后升级"; return;
    }
    _manualOtaOwnsGate=true;
    if(!otaPauseHardware()) {
      _otaError="USB/打印任务未能安全暂停"; _finishManualOta(); return;
    }
    Serial.printf("[OTA] 手动写入: %s\n",up.filename.c_str());
    if(!Update.begin(UPDATE_SIZE_UNKNOWN,U_FLASH)) {
      _otaError="无法写入 OTA 分区"; Update.printError(Serial); _finishManualOta();
    }
    return;
  }

  // Aborted multipart requests may not reach the normal HTTP route.
  if(up.status==UPLOAD_FILE_ABORTED) {
    if(_manualOtaOwnsGate) Update.abort();
    _finishManualOta();
    _otaFileSeen=false; _otaFileComplete=false; _otaError="上传被中断"; _otaRejected=true;
    return;
  }
  if(_otaRejected || _otaError.length() || !_manualOtaOwnsGate) return;
  if(up.status==UPLOAD_FILE_WRITE) {
    esp_task_wdt_reset();
    if(Update.write(up.buf,up.currentSize)!=up.currentSize) {
      _otaError="写入 flash 失败"; Update.printError(Serial); Update.abort(); _finishManualOta();
    }
  } else if(up.status==UPLOAD_FILE_END) {
    _otaFileComplete=true; // defer boot commit until *all* multipart fields parsed

  }
}

void WebUI::_handleOta() {
  // Reject file-less POST even if a previous upload left Update.isFinished() set.
  if(!_otaFileSeen || !_otaFileComplete) {
    if(!_otaError.length()) _otaError="没有收到完整固件文件";
  }
  if(!_otaRejected && !_otaError.length() && _manualOtaOwnsGate && !Update.end(true)) {
    _otaError="固件校验/结束失败"; Update.printError(Serial);
  }
  if(_otaRejected || _otaError.length() || !_manualOtaOwnsGate) {
    if(_manualOtaOwnsGate) Update.abort();
    _finishManualOta();
    String j="{\"success\":false,\"error\":\""+_jsonEscape(_otaError)+"\"}";
    _server.send(_otaRejected?403:409,"application/json; charset=utf-8",j);
    _otaError=""; _otaRejected=false; _otaFileSeen=false; _otaFileComplete=false;
    return;
  }
  _server.send(200,"application/json","{\"success\":true}");
  delay(400);
  ESP.restart();
}
