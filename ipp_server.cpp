#include "ipp_server.h"
#include "crashlog.h"
#include <lwip/sockets.h>
#include <errno.h>
#include <lwip/inet.h>
#include <esp_netif.h>

// ============================================================
//  IPP / AirPrint 服务端（v2.7.0）
//  协议：RFC 8010（编码）、RFC 8011（语义）
// ============================================================

// --- 操作 ID（RFC 8011）---
#define IPP_OP_PRINT_JOB                0x0002
#define IPP_OP_PRINT_URI                0x0003
#define IPP_OP_VALIDATE_JOB             0x0004
#define IPP_OP_CREATE_JOB               0x0005
#define IPP_OP_GET_JOBS                 0x0007
#define IPP_OP_CANCEL_JOB               0x0008
#define IPP_OP_GET_JOB_ATTRIBUTES       0x0009
#define IPP_OP_GET_PRINTER_ATTRIBUTES   0x000B

// --- 状态码 ---
#define IPP_STATUS_OK                   0x0000
#define IPP_STATUS_OK_IGNORED           0x0001
#define IPP_STATUS_BAD_REQUEST          0x0400
#define IPP_STATUS_NOT_FOUND            0x0406
#define IPP_STATUS_SERVER_ERROR         0x0500
#define IPP_STATUS_OP_NOT_SUPPORTED     0x0501
#define IPP_STATUS_BUSY                 0x0507

// --- 属性组标签 ---
#define IPP_TAG_OPERATION_ATTRS         0x01
#define IPP_TAG_JOB_ATTRS               0x02
#define IPP_TAG_END                     0x03
#define IPP_TAG_PRINTER_ATTRS           0x04

// --- 值类型（RFC 8010 §3.5.2）---
#define IPP_VAL_INT                     0x21
#define IPP_VAL_BOOLEAN                 0x22
#define IPP_VAL_ENUM                    0x23
#define IPP_VAL_TEXT                    0x41
#define IPP_VAL_NAME                    0x42
#define IPP_VAL_KEYWORD                 0x44
#define IPP_VAL_URI                     0x45
#define IPP_VAL_CHARSET                 0x47
#define IPP_VAL_LANG                    0x48
#define IPP_VAL_MIMETYPE                0x49

// --- 属性名（RFC 8010 §3.1.4：属性名是字符串，不是数字）---
// v2.9.7：旧版把属性名写成 2 字节"数字名标签"，再在值标签前面多塞了一层——
// 这不是合法的 IPP 编码，任何客户端（CUPS / iOS / Windows）都解析不了响应。
#define IPP_A_JOB_ID                    "job-id"
#define IPP_A_JOB_STATE                 "job-state"
#define IPP_A_JOB_STATE_REASONS         "job-state-reasons"
#define IPP_A_JOB_URI                   "job-uri"
#define IPP_A_ATTR_CHARSET              "attributes-charset"
#define IPP_A_ATTR_NATURAL_LANGUAGE     "attributes-natural-language"
#define IPP_A_CHARSET_CONFIGURED        "charset-configured"
#define IPP_A_CHARSET_SUPPORTED         "charset-supported"
#define IPP_A_NATURAL_LANG_CONFIGURED   "natural-language-configured"
#define IPP_A_GEN_NATURAL_LANG_SUPP     "generated-natural-language-supported"
#define IPP_A_COMPRESSION_SUPPORTED     "compression-supported"
#define IPP_A_DOC_FORMAT_DEFAULT        "document-format-default"
#define IPP_A_DOC_FORMAT_SUPPORTED      "document-format-supported"
#define IPP_A_PRINTER_ACCEPTING_JOBS    "printer-is-accepting-jobs"
#define IPP_A_PRINTER_NAME              "printer-name"
#define IPP_A_PRINTER_STATE             "printer-state"
#define IPP_A_PRINTER_STATE_REASONS     "printer-state-reasons"
#define IPP_A_PRINTER_URI_SUPPORTED     "printer-uri-supported"
#define IPP_A_PRINTER_UPTIME            "printer-up-time"
#define IPP_A_URI_SECURITY_SUPPORTED    "uri-security-supported"
#define IPP_A_URI_AUTH_SUPPORTED        "uri-authentication-supported"
#define IPP_A_PRINTER_INFO              "printer-info"
#define IPP_A_PRINTER_MAKE_MODEL        "printer-make-and-model"
#define IPP_A_COLOR_SUPPORTED           "color-supported"
#define IPP_A_IPP_VERSIONS              "ipp-versions-supported"
#define IPP_A_OPS_SUPPORTED             "operations-supported"
#define IPP_A_PDL_OVERRIDE              "pdl-override-supported"
#define IPP_A_MEDIA_SUPPORTED           "media-supported"
#define IPP_A_MEDIA_DEFAULT             "media-default"
#define IPP_A_SIDES_SUPPORTED           "sides-supported"
#define IPP_A_JOB_NAME                  "job-name"

// --- 打印机状态（RFC 8011）---
#define IPP_PRINTER_IDLE                3
#define IPP_PRINTER_PROCESSING           4
#define IPP_PRINTER_STOPPED             5

static const uint16_t IPP_PORT = 631;

// ---------------------------------------------------------------
//  小工具
// ---------------------------------------------------------------
// 字节级子串搜索。
// ⚠️ 不用 Arduino String::indexOf：它对**含 \0 的短标记**（比如 IPP 的
//    end-of-attributes-tag 单字节 0x03）不可靠 —— 实测始终返回 -1，
//    表现为"作业数据一个字节都没转发"或"每次只转发 5 字节"
//    （keep = markLen+4 把 pending 截断到了 5 字节）。
static int findBytes(const String& hay, const char* needle, size_t nlen) {
  if (needle == NULL || nlen == 0) return -1;
  size_t hl = hay.length();
  if (hl < nlen) return -1;
  for (size_t i = 0; i + nlen <= hl; i++) {
    bool ok = true;
    for (size_t j = 0; j < nlen; j++) {
      if ((uint8_t)hay[i + j] != (uint8_t)needle[j]) { ok = false; break; }
    }
    if (ok) return (int)i;
  }
  return -1;
}

// 大小写不敏感地查找子串（Arduino 的 String::toLowerCase() 是原地修改+返回 void）
static int _indexOfCI(const String& hay, const char* needle) {
  int n = strlen(needle);
  int hl = hay.length();
  for (int i = 0; i + n <= hl; i++) {
    bool ok = true;
    for (int j = 0; j < n; j++) {
      char a = hay[i + j], b = needle[j];
      if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
      if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
      if (a != b) { ok = false; break; }
    }
    if (ok) return i;
  }
  return -1;
}

static void appendU16(String& s, uint16_t v) {
  s += (char)((v >> 8) & 0xFF);
  s += (char)(v & 0xFF);
}
static void appendU32(String& s, uint32_t v) {
  s += (char)((v >> 24) & 0xFF);
  s += (char)((v >> 16) & 0xFF);
  s += (char)((v >> 8) & 0xFF);
  s += (char)(v & 0xFF);
}

// RFC 8010 §3.1.4：value-tag(1) name-length(2) name value-length(2) value
static void addAttrRaw(String& s, uint8_t valTag, const char* name, const char* v, uint16_t vl) {
  s += (char)valTag;
  uint16_t nl = name ? (uint16_t)strlen(name) : 0;
  appendU16(s, nl);
  if (nl) s.concat(name, nl);
  appendU16(s, vl);
  if (vl) s.concat(v, vl);
}
static void addStrAttr(String& s, uint8_t valTag, const char* name, const char* v) {
  addAttrRaw(s, valTag, name, v, (uint16_t)strlen(v));
}

// 多值属性的第 2+ 个值：name-length = 0
static void addExtraValue(String& s, uint8_t valTag, const char* val) {
  addAttrRaw(s, valTag, nullptr, val, (uint16_t)strlen(val));
}

static void addInt4(String& s, uint8_t tag, const char* name, int32_t v) {
  char b[4] = { (char)((v >> 24) & 0xFF), (char)((v >> 16) & 0xFF),
                (char)((v >> 8) & 0xFF), (char)(v & 0xFF) };
  addAttrRaw(s, tag, name, b, 4);
}
static void addIntAttr(String& s, const char* name, int32_t v)  { addInt4(s, IPP_VAL_INT, name, v); }
static void addEnumAttr(String& s, const char* name, int32_t v) { addInt4(s, IPP_VAL_ENUM, name, v); }
static void addEnumExtra(String& s, int32_t v)                  { addInt4(s, IPP_VAL_ENUM, nullptr, v); }

static void addBoolAttr(String& s, const char* name, bool v) {
  char b = v ? 1 : 0;
  addAttrRaw(s, IPP_VAL_BOOLEAN, name, &b, 1);
}
static void addTextAttr(String& s, const char* name, const char* v)    { addStrAttr(s, IPP_VAL_TEXT, name, v); }
static void addNameAttr(String& s, const char* name, const char* v)    { addStrAttr(s, IPP_VAL_NAME, name, v); }
static void addKeywordAttr(String& s, const char* name, const char* v) { addStrAttr(s, IPP_VAL_KEYWORD, name, v); }
static void addUriAttr(String& s, const char* name, const char* v)     { addStrAttr(s, IPP_VAL_URI, name, v); }
static void addMimeAttr(String& s, const char* name, const char* v)    { addStrAttr(s, IPP_VAL_MIMETYPE, name, v); }

// 每个响应都必须以 operation-attributes 组开头，带 charset + natural-language（RFC 8011 §4.1.4）
static void beginResponse(String& s, uint16_t status, uint32_t reqId) {
  s += (char)0x01; s += (char)0x01;   // version 1.1
  appendU16(s, status);
  appendU32(s, reqId);
  s += (char)IPP_TAG_OPERATION_ATTRS;
  addStrAttr(s, IPP_VAL_CHARSET, IPP_A_ATTR_CHARSET, "utf-8");
  addStrAttr(s, IPP_VAL_LANG, IPP_A_ATTR_NATURAL_LANGUAGE, "en-us");
}

// ---------------------------------------------------------------
IppServer::IppServer(UsbPrinter& printer, PrintServer& printSvr)
  : _printer(printer), _printSvr(printSvr), _port(IPP_PORT) {}

String IppServer::getPrinterUri() const {
  return "ipp://" + _localIp() + ":" + String(_port) + "/ipp/print";
}

String IppServer::_localIp() const {
  IPAddress ip = WiFi.localIP();
  if (ip == IPAddress(0, 0, 0, 0)) return "127.0.0.1";
  return ip.toString();
}

bool IppServer::begin() {
  _listenEpoch=_printSvr.networkEpoch();
  _listenFd = socket(AF_INET, SOCK_STREAM, 0);
  if (_listenFd < 0) {
    Serial.println("[IPP] socket 创建失败");
    return false;
  }
  int yes = 1;
  setsockopt(_listenFd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(_port);
  if (bind(_listenFd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    Serial.printf("[IPP] 绑定 %u 端口失败\n", (unsigned)_port);
    close(_listenFd);
    _listenFd = -1;
    return false;
  }
  if (listen(_listenFd, 4) < 0) {
    Serial.println("[IPP] listen 失败");
    close(_listenFd);
    _listenFd = -1;
    return false;
  }
  fcntl(_listenFd, F_SETFL, fcntl(_listenFd, F_GETFL, 0) | O_NONBLOCK);
  Serial.printf("[IPP] IPP/AirPrint 服务已启动 :%u  %s\n", (unsigned)_port,
                getPrinterUri().c_str());
  return true;
}

void IppServer::task() {
  uint32_t epoch=_printSvr.networkEpoch();
  if(epoch!=_listenEpoch) {
    if(_listenFd>=0) close(_listenFd);
    _listenFd=-1; _listenEpoch=epoch;
    if(_printSvr.networkReady()) begin();
  }
  if(!_printSvr.networkReady()) return;
  if (_listenFd < 0) { delay(250); begin(); return; }
  struct sockaddr_in peer;
  socklen_t plen = sizeof(peer);
  int fd = accept(_listenFd, (struct sockaddr*)&peer, &plen);
  if (fd < 0) return;
  // IPP 客户端可能连上后长时间不发送（Spooler 会先探测），给一个上限
  struct timeval tv = { 10, 0 };
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  _handleConnection(fd);
  close(fd);
}

// ---------------------------------------------------------------
//  HTTP 解析：只支持 POST + 我们关心的路径
// ---------------------------------------------------------------
void IppServer::_handleConnection(int fd) {
  // 读请求头（到 \r\n\r\n 为止）
  String raw;
  uint8_t buf[1024];
  unsigned long start = millis();
  size_t headerEnd = 0;
  while (millis() - start < 10000) {
    int n = recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    // 注意：recv 不保证 NUL 终止，必须用 concat(buf, n) 而不是 += (const char*)buf，
    // 否则会读到 buf 之外的栈内存（越界，且会把垃圾当成 HTTP 头解析）。
    raw.concat(buf, (unsigned int)n);
    // v2.9.7：indexOf 返回 int；旧版存进 size_t 后 ">= 0" 永远成立，
    // 第一次 recv 就当成"头读完了"，-1+4=3 当 body 偏移。
    int he = raw.indexOf("\r\n\r\n");
    if (he >= 0) { headerEnd = (size_t)he + 4; break; }
    if (raw.length() > 8192) break;   // 请求头不该这么大
  }
  if (headerEnd == 0) return;
  // 只在 HTTP 头里查字段，别扫到 body 里的二进制
  String hdr = raw.substring(0, headerEnd);

  // 提取方法、路径、Content-Type、Content-Length、multipart 边界
  // 请求行格式： METHOD SP PATH SP VERSION
  //   "GET /ipp/printer HTTP/1.1"
  //        ^0  ^3   ^4         ^16
  // ⚠️ sp1 是 method **之后**的空格，sp2 是 path **之后**的空格。
  //    method = [0, sp1)，path = [sp1+1, sp2)。
  //    （曾经写成 method=substring(sp1+1, sp2) —— 拿到的是路径，
  //      于是 method 永远不是 GET/POST，客户端一律收到 405。）
  int sp1 = raw.indexOf(' ');
  int sp2 = raw.indexOf(' ', sp1 + 1);
  if (sp1 < 0 || sp2 < 0) return;
  String method = raw.substring(0, sp1);
  String path = raw.substring(sp1 + 1, sp2);
  if (path.startsWith("http://")) path = path.substring(path.indexOf('/', 7));
  else if (path.startsWith("https://")) path = path.substring(path.indexOf('/', 8));

  String contentType, boundary;
  size_t contentLength = 0;
  // 注意：Arduino 的 String::toLowerCase() 是**原地修改并返回 void**，
  // 不能写成 raw.toLowerCase().indexOf(...)。这里用大小写不敏感的手工查找。
  int lc = _indexOfCI(hdr, "content-length:");
  if (lc >= 0) {
    int e = hdr.indexOf("\r\n", lc);
    String value=hdr.substring(lc+15,e); value.trim();
    if(value.length() && value.length()<=10) {
      char* end=nullptr; errno=0;
      unsigned long parsed=strtoul(value.c_str(),&end,10);
      if(!errno && end && *end==0 && value[0]>='0' && value[0]<='9' && parsed<=512UL*1024*1024)
        contentLength=(size_t)parsed;
    }
  }
  int ct = _indexOfCI(hdr, "content-type:");
  if (ct >= 0) {
    int e = hdr.indexOf("\r\n", ct);
    contentType = hdr.substring(ct + 13, e);
    contentType.trim();
    int b = contentType.indexOf("boundary=");
    if (b >= 0) {
      boundary = contentType.substring(b + 9);
      boundary.trim();
      if (boundary.startsWith("\"")) boundary = boundary.substring(1);
      int q = boundary.indexOf('"');
      if (q >= 0) boundary = boundary.substring(0, q);
    }
  }

  Serial.printf("[IPP] %s %s  (len=%u, ct=%s)\n", method.c_str(), path.c_str(),
                (unsigned)contentLength, contentType.c_str());

  // ⚠️ IPP 规范里 **Get-Printer-Attributes / Get-Jobs / Get-Job-Attributes 用 HTTP GET**
  //    （无 body），只有 Print-Job / Create-Job / Cancel-Job 用 POST。
  //    iOS/macOS 的 AirPrint 客户端正是用 GET 拿打印机属性的 —— 只支持 POST 会
  //    导致手机端根本发现不了打印机。
  if (method == "GET") {
    uint16_t opId2 = 0;
    if (path.startsWith("/ipp/printer"))       opId2 = IPP_OP_GET_PRINTER_ATTRIBUTES;
    else if (path.startsWith("/ipp/jobs"))    opId2 = IPP_OP_GET_JOBS;
    uint32_t rid = 1;
    if (opId2 == IPP_OP_GET_PRINTER_ATTRIBUTES) {
      String body = _buildPrinterAttributes(rid, "all");
      _sendIppResponse(fd, IPP_STATUS_OK, rid, body);
    } else if (opId2 == IPP_OP_GET_JOBS) {
      String body;
      beginResponse(body, IPP_STATUS_OK, rid);
      if (_jobActive) {
        body += (char)IPP_TAG_JOB_ATTRS;
        addIntAttr(body, IPP_A_JOB_ID, _jobId);
        addEnumAttr(body, IPP_A_JOB_STATE, _jobState);
      }
      body += (char)IPP_TAG_END;
      _sendIppResponse(fd, IPP_STATUS_OK, rid, body);
    } else {
      const char* resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
      send(fd, resp, strlen(resp), 0);
    }
    return;
  }

  if (method != "POST") {
    const char* resp = "HTTP/1.1 405 Method Not Allowed\r\nContent-Length: 0\r\n\r\n";
    send(fd, resp, strlen(resp), 0);
    return;
  }
  if (!path.startsWith("/ipp/")) {
    const char* resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
    send(fd, resp, strlen(resp), 0);
    return;
  }

  // 分块传输未实现：老实回 411，客户端会改用 Content-Length 重发，
  // 而不是把 chunk 长度行当打印数据转给打印机
  if (_indexOfCI(hdr, "transfer-encoding: chunked") >= 0) {
    const char* resp = "HTTP/1.1 411 Length Required\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    send(fd, resp, strlen(resp), 0);
    return;
  }
  // Standard RFC 8010: application/ipp with explicit length, no multipart pass-through.
  // The old multipart fallback could forward MIME headers and corrupt a printer.
  if(contentLength<8 || boundary.length() || !contentType.startsWith("application/ipp")) {
    const char* resp="HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    send(fd,resp,strlen(resp),0); return;
  }
  // 客户端带 Expect: 100-continue 时必须先回 100，否则它会一直等不发 body
  if (_indexOfCI(hdr, "expect: 100-continue") >= 0) {
    const char* cont = "HTTP/1.1 100 Continue\r\n\r\n";
    send(fd, cont, strlen(cont), 0);
  }
  // IPP 头（8 字节）常常和 HTTP 头不在同一个 TCP 段里：读够再解析
  while (raw.length() < headerEnd + 8 && millis() - start < 10000) {
    int n = recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    raw.concat(buf, (unsigned int)n);
  }

  // 请求头之后的字节已经在 raw 里（可能包含 IPP 头的开头）
  String headerBlob = raw.substring(headerEnd);
  if(headerBlob.length()>contentLength) {
    const char* resp="HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    send(fd,resp,strlen(resp),0); return;
  }

  // 解析 IPP 请求头
  uint16_t opId = 0;
  uint32_t reqId = 0;
  if (!_parseIppRequest((const uint8_t*)headerBlob.c_str(),
                        headerBlob.length(), opId, reqId)) {
    String body;
    beginResponse(body, IPP_STATUS_BAD_REQUEST, reqId);
    body += (char)IPP_TAG_END;
    _sendIppResponse(fd, IPP_STATUS_BAD_REQUEST, reqId, body);
    return;
  }
  Serial.printf("[IPP] operation=0x%04X request-id=%u\n", opId, (unsigned)reqId);

  switch (opId) {
    case IPP_OP_GET_PRINTER_ATTRIBUTES: {
      String body = _buildPrinterAttributes(reqId, "all");
      _sendIppResponse(fd, IPP_STATUS_OK, reqId, body);
      return;
    }
    case IPP_OP_GET_JOBS: {
      String body;
      beginResponse(body, IPP_STATUS_OK, reqId);
      if (_jobActive) {
        body += (char)IPP_TAG_JOB_ATTRS;
        addIntAttr(body, IPP_A_JOB_ID, _jobId);
        addEnumAttr(body, IPP_A_JOB_STATE, _jobState);
      }
      body += (char)IPP_TAG_END;
      _sendIppResponse(fd, IPP_STATUS_OK, reqId, body);
      return;
    }
    case IPP_OP_GET_JOB_ATTRIBUTES: {
      String body = _buildJobAttributes(reqId, _jobId);
      _sendIppResponse(fd, IPP_STATUS_OK, reqId, body);
      return;
    }
    case IPP_OP_VALIDATE_JOB: {
      String body;
      beginResponse(body, IPP_STATUS_OK, reqId);
      body += (char)IPP_TAG_END;
      _sendIppResponse(fd, IPP_STATUS_OK, reqId, body);
      return;
    }
    case IPP_OP_CANCEL_JOB: {
      // Single HTTP worker cannot service another request during an active stream.
      // Waiting jobs are cancelable via authenticated management queue.
      String body; beginResponse(body,IPP_STATUS_OP_NOT_SUPPORTED,reqId);
      body+=(char)IPP_TAG_END; _sendIppResponse(fd,IPP_STATUS_OP_NOT_SUPPORTED,reqId,body); return;
    }
    case IPP_OP_PRINT_JOB: {
      _handlePrintJob(fd, reqId, contentType.c_str(), boundary.c_str(),
                      contentLength, headerBlob);
      return;
    }
    default: {
      // Create-Job/Send-Document 等未实现：回 operation-not-supported，
      // 客户端会退回到 Print-Job（旧版把 Create-Job 当 Print-Job，会把空 body 当作业）
      String body;
      beginResponse(body, IPP_STATUS_OP_NOT_SUPPORTED, reqId);
      body += (char)IPP_TAG_END;
      _sendIppResponse(fd, IPP_STATUS_OP_NOT_SUPPORTED, reqId, body);
      return;
    }
  }
}

// 逐个属性走 IPP 请求（RFC 8010 §3.1），返回文件数据起点偏移。
//   >=0：数据起点（end-of-attributes-tag 之后）
//   -1 ：属性段还没收全
//   -2 ：格式错
long IppServer::_findIppDataStart(const uint8_t* p, size_t n) {
  if (n < 8) return -1;
  size_t i = 8;                                  // version(2) op(2) request-id(4)
  while (i < n) {
    uint8_t tag = p[i];
    if (tag == IPP_TAG_END) return (long)(i + 1);
    if (tag < 0x10) { i++; continue; }           // 分组标签（0x01/0x02/0x04/0x05…）
    // 属性：value-tag(1) name-len(2) name value-len(2) value
    if (i + 3 > n) return -1;
    size_t nl = ((size_t)p[i + 1] << 8) | p[i + 2];
    size_t j = i + 3 + nl;
    if (j + 2 > n) return -1;
    size_t vl = ((size_t)p[j] << 8) | p[j + 1];
    j += 2 + vl;
    if (j > n) return -1;
    if (nl > 1024 || vl > 8192) return -2;
    i = j;
  }
  return -1;
}

bool IppServer::_parseIppRequest(const uint8_t* p, size_t n,
                                 uint16_t& opId, uint32_t& reqId) {
  if (n < 8) return false;
  // version(2) + operation-id(2) + request-id(4)
  opId  = (uint16_t)((p[2] << 8) | p[3]);
  reqId = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) |
          ((uint32_t)p[6] << 8) | (uint32_t)p[7];
  return true;
}

void IppServer::_sendIppResponse(int fd, uint16_t statusCode, uint32_t reqId,
                                 const String& body) {
  char head[160];
  int n = snprintf(head, sizeof(head),
                   "HTTP/1.1 200 OK\r\n"
                   "Content-Type: application/ipp\r\n"
                   "Content-Length: %u\r\n"
                   "Connection: close\r\n\r\n",
                   (unsigned)body.length());
  auto writeAll=[&](const char* p,size_t len) {
    unsigned long start=millis(); size_t offset=0;
    while(offset<len && millis()-start<10000) {
      int rc=send(fd,p+offset,len-offset,MSG_DONTWAIT);
      if(rc>0) offset+=(size_t)rc;
      else if(rc<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)) delay(5);
      else return false;
    }
    return offset==len;
  };
  if(n>0 && (size_t)n<sizeof(head) && writeAll(head,(size_t)n) && body.length())
    writeAll(body.c_str(),body.length());
}

// ---------------------------------------------------------------
//  Get-Printer-Attributes
// ---------------------------------------------------------------
String IppServer::_buildPrinterAttributes(uint32_t reqId, const String& requested) {
  (void)requested;   // 总是返回全部（属性很少，客户端会自己挑）
  String body;
  body.reserve(1536);
  beginResponse(body, IPP_STATUS_OK, reqId);

  body += (char)IPP_TAG_PRINTER_ATTRS;
  // v2.9.7：先存成局部变量。旧版 getPrinterUri().c_str() 指向临时 String，
  // 语句结束即被释放，后面再用就是 use-after-free（编译器 -Wdangling-pointer 报过）。
  String uri = getPrinterUri();
  addUriAttr(body, IPP_A_PRINTER_URI_SUPPORTED, uri.c_str());
  addKeywordAttr(body, IPP_A_URI_SECURITY_SUPPORTED, "none");
  addKeywordAttr(body, IPP_A_URI_AUTH_SUPPORTED, "none");
  // 名称
  addNameAttr(body, IPP_A_PRINTER_NAME, "ESP32 PrintServer");
  addTextAttr(body, IPP_A_PRINTER_MAKE_MODEL, "ESP32-S3 USB Print Server");
  addTextAttr(body, IPP_A_PRINTER_INFO, "WiFi print server for USB printers");
  // 状态
  addEnumAttr(body, IPP_A_PRINTER_STATE,
              (_jobActive ? IPP_PRINTER_PROCESSING : IPP_PRINTER_IDLE));
  addKeywordAttr(body, IPP_A_PRINTER_STATE_REASONS, "none");
  addIntAttr(body, IPP_A_PRINTER_UPTIME, (int32_t)(millis() / 1000));
  addBoolAttr(body, IPP_A_PRINTER_ACCEPTING_JOBS, true);
  // 协议能力
  addKeywordAttr(body, IPP_A_IPP_VERSIONS, "1.1");
  addEnumAttr(body, IPP_A_OPS_SUPPORTED, IPP_OP_PRINT_JOB);
  addEnumExtra(body, IPP_OP_VALIDATE_JOB);
  addEnumExtra(body, IPP_OP_GET_JOBS);
  // Cancel-Job not advertised until a concurrent IPP control path exists.
  addEnumExtra(body, IPP_OP_GET_JOB_ATTRIBUTES);
  addEnumExtra(body, IPP_OP_GET_PRINTER_ATTRIBUTES);
  addStrAttr(body, IPP_VAL_CHARSET, IPP_A_CHARSET_CONFIGURED, "utf-8");
  addStrAttr(body, IPP_VAL_CHARSET, IPP_A_CHARSET_SUPPORTED, "utf-8");
  addStrAttr(body, IPP_VAL_LANG, IPP_A_NATURAL_LANG_CONFIGURED, "en-us");
  addStrAttr(body, IPP_VAL_LANG, IPP_A_GEN_NATURAL_LANG_SUPP, "en-us");
  addKeywordAttr(body, IPP_A_COMPRESSION_SUPPORTED, "none");
  addKeywordAttr(body, IPP_A_PDL_OVERRIDE, "not-attempted");
  // 支持的文档格式：ESP32 只做透明转发，格式由打印机决定，
  // 因此只声明 octet-stream（声明 pdf/urf 会让手机发打印机不认识的数据）
  addMimeAttr(body, IPP_A_DOC_FORMAT_DEFAULT, "application/octet-stream");
  addMimeAttr(body, IPP_A_DOC_FORMAT_SUPPORTED, "application/octet-stream");
  // 颜色 / 介质 / 双面
  addBoolAttr(body, IPP_A_COLOR_SUPPORTED, false);
  addKeywordAttr(body, IPP_A_MEDIA_DEFAULT, "iso_a4_210x297mm");
  addKeywordAttr(body, IPP_A_MEDIA_SUPPORTED, "iso_a4_210x297mm");
  addExtraValue(body, IPP_VAL_KEYWORD, "na_letter_8.5x11in");
  addKeywordAttr(body, IPP_A_SIDES_SUPPORTED, "one-sided");
  body += (char)IPP_TAG_END;
  return body;
}

String IppServer::_buildJobAttributes(uint32_t reqId, int32_t jobId) {
  String body;
  beginResponse(body, IPP_STATUS_OK, reqId);
  body += (char)IPP_TAG_JOB_ATTRS;
  addIntAttr(body, IPP_A_JOB_ID, jobId);
  addEnumAttr(body, IPP_A_JOB_STATE, (int32_t)_jobState);
  addKeywordAttr(body, IPP_A_JOB_STATE_REASONS, "none");
  addNameAttr(body, IPP_A_JOB_NAME, _jobName);
  char uri[96];
  snprintf(uri, sizeof(uri), "ipp://%s:%u/jobs/%d", _localIp().c_str(),
           (unsigned)_port, (int)jobId);
  addUriAttr(body, IPP_A_JOB_URI, uri);
  body += (char)IPP_TAG_END;
  return body;
}

// ---------------------------------------------------------------
//  Print-Job：流式把文件数据转给打印机
// ---------------------------------------------------------------
bool IppServer::_handlePrintJob(int fd, uint32_t reqId, const char* contentType,
                                const char* boundary, size_t contentLength,
                                const String& headerBlob) {
  if (_jobActive) {
    markStage("ipp-busy", __LINE__);
    String body;
    beginResponse(body, IPP_STATUS_BUSY, reqId);
    body += (char)IPP_TAG_END;
    _sendIppResponse(fd, IPP_STATUS_BUSY, reqId, body);
    return false;
  }

  // Queue metadata only; leave body on TCP, so waiting clients experience backpressure.
  _jobEpoch=_printSvr.networkEpoch();
  struct sockaddr_in peer={}; socklen_t plen=sizeof(peer);
  char peerIp[16]="ipp";
  if(getpeername(fd,(struct sockaddr*)&peer,&plen)==0)
    strncpy(peerIp,inet_ntoa(peer.sin_addr),sizeof(peerIp)-1);
  const uint32_t ticket=_printSvr.queueExternalJob(peerIp);
  unsigned long queuedAt=millis();
  bool acquired=false;
  while(ticket && _printSvr.isQueued(ticket) && _printSvr.networkReady() &&
        _printSvr.networkEpoch()==_jobEpoch && millis()-queuedAt<PRINT_QUEUE_WAIT_MS) {
    if(_printer.isReady() && _printSvr.beginExternalJob(ticket)) { acquired=true; break; }
    uint8_t b; int r=recv(fd,&b,1,MSG_PEEK|MSG_DONTWAIT);
    if((r==0 && headerBlob.length()<contentLength) ||
       (r<0 && errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR)) break;
    delay(20);
  }
  if(!acquired) {
    _printSvr.cancelQueuedJob(ticket);
    String body; beginResponse(body,IPP_STATUS_BUSY,reqId); body+=(char)IPP_TAG_END;
    _sendIppResponse(fd,IPP_STATUS_BUSY,reqId,body); return false;
  }

  _jobActive   = true;
  ++_jobId;
  _jobState    = IPP_JOB_PROCESSING;
  _jobBytes    = 0;
  _usbAttempted=false;
  _jobStartMs  = millis();
  Serial.printf("[IPP] 开始作业 job-id=%d len=%u\n", (int)_jobId, (unsigned)contentLength);

  markStage("ipp-streaming", __LINE__);
  { char d[48]; snprintf(d,sizeof(d),"cl=%u hb=%u",(unsigned)contentLength,(unsigned)headerBlob.length()); markIppDiag(d); }
  int written = _streamJobData(fd, boundary, contentLength, headerBlob);

  // 收尾：告诉打印机作业结束
  markStage("ipp-done", __LINE__);
  _jobState = (written > 0) ? IPP_JOB_COMPLETED : IPP_JOB_ABORTED;
  if (written > 0) _jobsAccepted++; else _jobsFailed++;
  _jobActive = false;
  if(written<=0 && _usbAttempted) _printer.markInterrupted();
  _printSvr.endExternalJob(written > 0, _jobBytes);
  Serial.printf("[IPP] 作业 job-id=%d 结束，转发 %d 字节，状态=%d\n",
                (int)_jobId, written, (int)_jobState);

  String body;
  uint16_t st = (written > 0) ? IPP_STATUS_OK : IPP_STATUS_SERVER_ERROR;
  beginResponse(body, st, reqId);
  body += (char)IPP_TAG_JOB_ATTRS;
  addIntAttr(body, IPP_A_JOB_ID, _jobId);
  addEnumAttr(body, IPP_A_JOB_STATE, _jobState);
  {
    char juri[96];
    snprintf(juri, sizeof(juri), "ipp://%s:%u/jobs/%d", _localIp().c_str(),
             (unsigned)_port, (int)_jobId);
    addUriAttr(body, IPP_A_JOB_URI, juri);
  }
  body += (char)IPP_TAG_END;
  _sendIppResponse(fd, st, reqId, body);
  return written > 0;
}

// 往打印机写数据
size_t IppServer::_writeToPrinter(const uint8_t* buf, size_t len) {
  if (len == 0) return 0;
  _usbAttempted=true;
  int sent = _printer.sendData(buf, len);
  {
    char d[48];
    snprintf(d, sizeof(d), "wr=%d/%u", sent, (unsigned)len);
    markIppDiag(d);
  }
  if (sent <= 0) {
    // 诊断：把 sendData 的返回码写进 stage（-1=设备不可用 -2=拿不到锁
    // -4=USB 传输失败 -5=冷却保护中 0=提交成功但写出 0 字节）
    char st[24];
    snprintf(st, sizeof(st), "wr%d", sent);
    markStage(st, __LINE__);
    return 0;
  }
  return (size_t)sent;
}

// 流式读取 body，边收边转发。
// 两种 body 形态：
//   A) multipart/related —— 有 boundary，属性是第一段，文件数据在后续段
//   B) 直接跟在 IPP 属性后面 —— 靠 end-of-attributes-tag 定位
// 这里都按"跳过属性段、之后全是文件数据"处理：
//   A 用 boundary 跳过第一段
//   B 扫描属性段找到 end-of-attributes-tag
int IppServer::_streamJobData(int fd, const char* boundary, size_t contentLength,
                             const String& headerBlob) {
  if((boundary && *boundary) || !contentLength || headerBlob.length()>contentLength) return -1;
  uint8_t buf[1024];
  String pending;
  bool inData=false;
  size_t total=0, bodyGot=0, payloadReceived=0;
  bool failed=false;
  auto transfer=[&](const uint8_t* p,size_t n) {
    if(!n) return true;
    if(!_printSvr.networkReady() || _printSvr.networkEpoch()!=_jobEpoch) return false;
    payloadReceived+=n;
    size_t wrote=_writeToPrinter(p,n); total+=wrote; _jobBytes=total;
    _printSvr.updateExternalProgress(payloadReceived,total);
    return wrote==n;
  };
  auto feed=[&](const uint8_t* p,size_t n)->bool {
    if(inData) return transfer(p,n);
    if(pending.length()+n>16384+sizeof(buf) || !pending.concat(p,(unsigned int)n)) return false;
    long offset=_findIppDataStart((const uint8_t*)pending.c_str(),pending.length());
    if(offset==-2) return false;
    if(offset<0) return pending.length()<=16384;
    if(offset>16384) return false;
    inData=true;
    bool ok=transfer((const uint8_t*)pending.c_str()+offset,pending.length()-(size_t)offset);
    pending="";
    return ok;
  };
  struct timeval tv={1,0}; setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
  if(headerBlob.length()) {
    bodyGot=headerBlob.length();
    failed=!feed((const uint8_t*)headerBlob.c_str(),bodyGot);
  }
  unsigned long start=millis(),lastRx=millis();
  while(!failed && bodyGot<contentLength) {
    if(!_printSvr.networkReady() || _printSvr.networkEpoch()!=_jobEpoch ||
       millis()-lastRx>30000 || millis()-start>JOB_MAX_DURATION_MS) { failed=true; break; }
    size_t left=contentLength-bodyGot;
    int n=recv(fd,buf,left<sizeof(buf)?left:sizeof(buf),0);
    if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)) { delay(2); continue; }
    if(n<=0) { failed=true; break; }
    bodyGot+=(size_t)n; lastRx=millis();
    failed=!feed(buf,(size_t)n);
  }
  // No malformed attribute bytes/missing MIME boundary may be forwarded.
  if(failed || !inData || bodyGot!=contentLength || total==0) {
    markStage("ipp-incomplete",__LINE__); return -1;
  }
  markStage("ipp-stream-done",__LINE__);
  return (int)total;
}
