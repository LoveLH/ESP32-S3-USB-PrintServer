#include "print_server.h"
#include "print_policy.h"
#include "ota_gate.h"
// v2.6.3：优雅关闭 TCP 连接需要 shutdown(SHUT_WR)。NetworkClient 没暴露 shutdown()，
// 但 fd() 是 public 的，直接对底层 socket 调用 lwIP 即可。
#include <lwip/sockets.h>
#include <errno.h>

static inline size_t szmin(size_t a, size_t b) { return a < b ? a : b; }

static const size_t RX_SCRATCH = 512;

PrintServer::PrintServer(UsbPrinter& printer)
  : _printer(printer),
    _server(RAW_SOCKET_PORT),
    _totalJobs(0), _totalBytes(0), _failedJobs(0), _rejectedCount(0),
    _lastJobMs(0),
    _lastActivityMs(0),
    _lastSentMs(0),
    _buffer(nullptr), _bufferSize(0), _rxScratch(nullptr),
    _jobTailLen(0) {
  memset(&_currentJob, 0, sizeof(_currentJob));
  memset(_jobTail, 0, sizeof(_jobTail));
  _lastJob[0] = 0;
  _testPageOp.state = OP_IDLE;
  _resetOp.state    = OP_IDLE;
  _opLock = xSemaphoreCreateMutex();
}

bool PrintServer::begin() {
  _bufferSize = PRINT_BUFFER_SIZE;
  _buffer = (uint8_t*)ps_malloc(_bufferSize);

  if (_buffer == nullptr) {
    _bufferSize = 8192;
    _buffer = (uint8_t*)malloc(_bufferSize);
    Serial.println("[Print] PSRAM 不可用，改用 8KB 缓冲");
  } else {
    Serial.printf("[Print] PSRAM 缓冲 %u KB\n", (unsigned)(_bufferSize / 1024));
  }
  if (_rxScratch == nullptr) _rxScratch = (uint8_t*)malloc(RX_SCRATCH);

  if (_buffer == nullptr) {
    Serial.println("[Print] 缓冲区分配失败");
    return false;
  }

  _server.begin();
  _server.setNoDelay(true);
  Serial.printf("[Print] Raw Socket 已监听 :%d\n", RAW_SOCKET_PORT);
  return true;
}

// ---------------------------------------------------------------
//  网页触发的异步操作
// ---------------------------------------------------------------
// 以下 getter 在 Web 线程被调用、写入在打印线程，所以用同一把锁串行化：
// String 的并发拷贝会踩到已经释放的缓冲区，直接把板子打挂。

void PrintServer::requestTestPage() {
  if (_opLock && xSemaphoreTake(_opLock, pdMS_TO_TICKS(20)) == pdTRUE) {
    if (_testPageOp.state != OP_PENDING) {
      _testPageOp.msg   = "";
      _testPageOp.state = OP_PENDING;
    }
    xSemaphoreGive(_opLock);
  }
}

void PrintServer::requestPrinterReset() {
  if (_opLock && xSemaphoreTake(_opLock, pdMS_TO_TICKS(20)) == pdTRUE) {
    if (_resetOp.state != OP_PENDING) {
      _resetOp.msg   = "";
      _resetOp.state = OP_PENDING;
    }
    xSemaphoreGive(_opLock);
  }
}

OpState PrintServer::testPageState() {
  if (!_opLock || xSemaphoreTake(_opLock, pdMS_TO_TICKS(20)) != pdTRUE) return OP_PENDING;
  OpState s = (OpState)_testPageOp.state;
  xSemaphoreGive(_opLock);
  return s;
}

String PrintServer::testPageMsg() {
  if (!_opLock || xSemaphoreTake(_opLock, pdMS_TO_TICKS(20)) != pdTRUE) return String();
  String m = _testPageOp.msg;
  xSemaphoreGive(_opLock);
  return m;
}

OpState PrintServer::resetState() {
  if (!_opLock || xSemaphoreTake(_opLock, pdMS_TO_TICKS(20)) != pdTRUE) return OP_PENDING;
  OpState s = (OpState)_resetOp.state;
  xSemaphoreGive(_opLock);
  return s;
}

String PrintServer::resetMsg() {
  if (!_opLock || xSemaphoreTake(_opLock, pdMS_TO_TICKS(20)) != pdTRUE) return String();
  String m = _resetOp.msg;
  xSemaphoreGive(_opLock);
  return m;
}

// ---------------------------------------------------------------
//  IPP 作业通道互斥（v2.7.0）
//  IPP 的 Print-Job 走"边收边转"，数据由 IPP 侧直接写 USB。
//  这里负责保证同一时刻只有一条通路在写打印机 —— 两条同时写会把
//  打印机的数据流交错成乱码（比"打印失败"更难查）。
// ---------------------------------------------------------------
uint32_t PrintServer::_enqueue(JobQueue::Owner owner,const char* peer) {
  portENTER_CRITICAL(&_chanMux);
  bool exhausted=_printer.needsRecovery() && _printer.linkRecoveryState()==UsbRecoveryState::Failed &&
                 _printer.getRecoveryAttempts()>=USB_RECOVER_MAX_PER_JOB;
  uint32_t id = _networkReady.load() && !g_otaBusy && !exhausted ? _jobs.enqueue(owner,peer,millis()) : 0;
  portEXIT_CRITICAL(&_chanMux);
  return id;
}
bool PrintServer::_acquire(uint32_t id, JobQueue::Owner owner) {
  portENTER_CRITICAL(&_chanMux);
  bool ok = _networkReady.load() && !_admissionPaused.load() && !g_otaBusy && _printer.isReady() && _jobs.acquire(id,owner);
  portEXIT_CRITICAL(&_chanMux);
  return ok;
}
bool PrintServer::_exclusive(JobQueue::Owner owner,const char* peer) {
  portENTER_CRITICAL(&_chanMux);
  bool ok = !g_otaBusy && (owner==JobQueue::MAINTENANCE || (_printer.isReady() && _networkReady.load() && !_admissionPaused.load())) && _jobs.exclusive(owner,peer,millis());
  portEXIT_CRITICAL(&_chanMux); return ok;
}
void PrintServer::_release(JobQueue::Owner owner) {
  portENTER_CRITICAL(&_chanMux); _jobs.release(owner); portEXIT_CRITICAL(&_chanMux);
}
JobQueue::Owner PrintServer::_owner() {
  portENTER_CRITICAL(&_chanMux); auto owner=_jobs.owner(); portEXIT_CRITICAL(&_chanMux); return owner;
}
JobQueue::Snapshot PrintServer::queueSnapshot() {
  portENTER_CRITICAL(&_chanMux); auto snap=_jobs.snapshot(); portEXIT_CRITICAL(&_chanMux); return snap;
}
bool PrintServer::channelBusy() {
  portENTER_CRITICAL(&_chanMux); bool busy=_jobs.busy() || g_otaBusy.load(); portEXIT_CRITICAL(&_chanMux); return busy;
}
bool PrintServer::reserveOta() {
  // Use same lock as all admissions. No window for a competing RAW/IPP or USB/IP job.
  portENTER_CRITICAL(&_chanMux);
  bool ok=!g_otaBusy.load() && !_jobs.busy();
  if(ok) { otaPrepareReservation(); g_otaBusy.store(true); }
  portEXIT_CRITICAL(&_chanMux);
  return ok;
}
void PrintServer::releaseOta() {
  portENTER_CRITICAL(&_chanMux); g_otaBusy.store(false); portEXIT_CRITICAL(&_chanMux);
}
bool PrintServer::isQueued(uint32_t id) {
  portENTER_CRITICAL(&_chanMux); bool ok=_jobs.contains(id); portEXIT_CRITICAL(&_chanMux); return ok;
}
bool PrintServer::cancelQueuedJob(uint32_t id) {
  portENTER_CRITICAL(&_chanMux); bool ok=_jobs.cancel(id); portEXIT_CRITICAL(&_chanMux); return ok;
}
uint32_t PrintServer::queueExternalJob(const char* ip) { return _enqueue(JobQueue::IPP,ip); }
bool PrintServer::beginExternalJob(uint32_t id) {
  if (!_acquire(id,JobQueue::IPP)) return false;
  auto snap=queueSnapshot();
  memset(&_currentJob,0,sizeof(_currentJob)); _currentJob.active=true;
  _currentJob.startTime=millis(); _lastActivityMs=_lastSentMs=_lastBackMs=millis(); _resetJobBytes();
  strncpy(_currentJob.clientIP,snap.active.peer,sizeof(_currentJob.clientIP)-1);
  return true;
}
void PrintServer::updateExternalProgress(size_t received,size_t sent) {
  if(_owner()!=JobQueue::IPP) return;
  if(received>_currentJob.bytesReceived) _lastActivityMs=millis();
  if(sent>_currentJob.bytesSent) _lastSentMs=millis();
  _currentJob.bytesReceived=received; _currentJob.bytesSent=sent;
}
void PrintServer::endExternalJob(bool success,size_t bytes) {
  if (_owner()!=JobQueue::IPP) return;
  _lastJobMs=millis()-_currentJob.startTime;
  _currentJob.bytesSent=bytes;
  if(success) { ++_totalJobs; _totalBytes+=bytes; }
  else ++_failedJobs;
  snprintf(_lastJob,sizeof(_lastJob),"%s：IPP，%u 字节",success?"已发送":"失败/中断",(unsigned)bytes);
  _currentJob.active=false;
  _release(JobQueue::IPP);
}
bool PrintServer::beginUsbIpSession() { return _exclusive(JobQueue::USBIP,"usbip"); }
void PrintServer::endUsbIpSession() { _release(JobQueue::USBIP); }

void PrintServer::_runPendingOps() {
  if(g_otaBusy) return;
  bool doTest=false, doReset=false;
  if (_opLock && xSemaphoreTake(_opLock,pdMS_TO_TICKS(20))==pdTRUE) {
    doTest=_testPageOp.state==OP_PENDING; doReset=_resetOp.state==OP_PENDING;
    xSemaphoreGive(_opLock);
  }
  if (_recoveringUsb) {
    auto st=_printer.linkRecoveryState();
    if (recoveryActive(st)) return;
    _recoveringUsb=false;
    _release(JobQueue::MAINTENANCE);
    if (doReset && _opLock && xSemaphoreTake(_opLock,pdMS_TO_TICKS(50))==pdTRUE) {
      bool ok=st==UsbRecoveryState::Success && _printer.isReady();
      _resetOp.msg=ok?"USB 链路已重新连接（未发送软复位/打印数据）":_printer.getStallReason();
      _resetOp.state=ok?OP_OK:OP_FAIL; xSemaphoreGive(_opLock);
      doReset=false;
    }
    // After bounded automatic recovery, fail waiting sockets explicitly; never
    // leave an infinite pending queue blocking a manual reconnect.
    if (_printer.needsRecovery() && _printer.getRecoveryAttempts()>=USB_RECOVER_MAX_PER_JOB) {
      portENTER_CRITICAL(&_chanMux); _jobs.clearPending(); portEXIT_CRITICAL(&_chanMux);
    }
  }
  if (_owner()!=JobQueue::NONE) return;
  if (doReset || _printer.automaticRecoveryDue()) {
    // Never reset an active USB owner. Waiting jobs may keep their FIFO tickets
    // during a reconnect, and are not transmitted until a fresh enumeration.
    portENTER_CRITICAL(&_chanMux);
    bool reserved=!g_otaBusy && _jobs.reserveRecovery(millis());
    portEXIT_CRITICAL(&_chanMux);
    if(reserved) {
      if(_printer.requestLinkRecovery(doReset)) {
        _recoveringUsb=true;
        return;
      }
      _release(JobQueue::MAINTENANCE);
      if(doReset && _opLock && xSemaphoreTake(_opLock,pdMS_TO_TICKS(50))==pdTRUE) {
        _resetOp.msg="USB Host 暂不可重连，请检查设备状态"; _resetOp.state=OP_FAIL;
        xSemaphoreGive(_opLock);
      }
    }
  }
  if (!doTest || !_exclusive(JobQueue::MAINTENANCE,"local")) return;
  bool ok=printTestPage();
  if(_opLock && xSemaphoreTake(_opLock,pdMS_TO_TICKS(50))==pdTRUE) {
    _testPageOp.msg=_lastJob; _testPageOp.state=ok?OP_OK:OP_FAIL; xSemaphoreGive(_opLock);
  }
  _release(JobQueue::MAINTENANCE);
}
void PrintServer::onNetworkDown() {
  _networkReady.store(false); _networkEpoch.fetch_add(1);
}
void PrintServer::onNetworkUp() {
  _networkReady.store(true); _networkEpoch.fetch_add(1);
}
void PrintServer::_dropWaiting(WaitSlot& w) {
  if(w.ticket) cancelQueuedJob(w.ticket);
  if(w.client.fd()>=0) {
    // A rejected/canceled RAW request is not a successful print. Abort socket.
    struct linger l={1,0}; lwip_setsockopt(w.client.fd(),SOL_SOCKET,SO_LINGER,&l,sizeof(l));
    w.client.stop();
  }
  w.ticket=0; w.used=false;
}
void PrintServer::_doNetworkChange() {
  uint32_t epoch=networkEpoch(); if(epoch==_seenEpoch) return;
  _seenEpoch=epoch;
  for(auto& w:_waiting) if(w.used) _dropWaiting(w);
  portENTER_CRITICAL(&_chanMux); _jobs.clearPending(); portEXIT_CRITICAL(&_chanMux);
  if(_owner()==JobQueue::RAW) {
    ++_linkAborts;
    if(_rawInput.eof) {
      // All input was accepted before the link changed. Let USB drain
      // the known complete transport stream; never discard its ring.
      if(_clientAlive()) _client.stop();
      _diagnosticFd.store(-1);
    } else _abortJob("WiFi 链路发生变化");
  }
  _server.end();
  if(networkReady()) { _server.begin(); _server.setNoDelay(true); }
}
void PrintServer::_beginRaw(WaitSlot& w) {
  _client=w.client; w.client=WiFiClient(); w.used=false; w.ticket=0;
  _diagnosticFd.store(_client.fd());
  // A new connection must not inherit unsolicited/late replies from its predecessor.
  if(_rxScratch) for(int i=0;i<8 && _printer.readData(_rxScratch,RX_SCRATCH)>0;++i) {}
  memset(&_currentJob,0,sizeof(_currentJob)); _currentJob.active=true;
  _currentJob.startTime=millis(); _lastActivityMs=_lastSentMs=_lastBackMs=millis();
  strncpy(_currentJob.clientIP,_client.remoteIP().toString().c_str(),sizeof(_currentJob.clientIP)-1);
  _resetJobBytes(); _rxPending=_rxOffset=0; _rawHead=_rawTail=_rawUsed=0;
  _usbTouched=_finishSuccess=false; _rawInput.reset(); _rawErrno=0; _usbBoundarySent=_finishTailWritten=false; _rawRxDropped=_printer.getRxDropped();
  _finStage=FIN_IDLE; _closeSentMs=0;
  Serial.printf("[Print] RAW 作业开始 %s\n",_currentJob.clientIP);
}
void PrintServer::_serviceQueue() {
  auto now=millis();
  for(auto& w:_waiting) if(w.used) {
    if(w.client.fd()<0 || (w.ticket && !isQueued(w.ticket)) ||
        now-w.since>(w.ticket?PRINT_QUEUE_WAIT_MS:JOB_NODATA_TIMEOUT_MS)) {
      _dropWaiting(w); continue;
    }
    if(!w.ticket) {
      uint8_t probe=0;
      int n=lwip_recv(w.client.fd(),&probe,1,MSG_PEEK|MSG_DONTWAIT);
      auto kind=classifyRawRead(n,n<0?errno:0);
      if(kind==RawRead::Data) {
        w.ticket=_enqueue(JobQueue::RAW,w.client.remoteIP().toString().c_str());
        if(!w.ticket) { ++_rejectedCount; _dropWaiting(w); }
      } else if(kind==RawRead::Eof || kind==RawRead::Fatal) _dropWaiting(w);
    }
  }
  // Do not accept another socket if there is no bounded waiting slot.
  if(_server.hasClient()) {
    WiFiClient incoming=_server.accept();
    if(incoming.fd()>=0) {
#ifdef TCP_KEEPIDLE
      int keepIdle=30; lwip_setsockopt(incoming.fd(),IPPROTO_TCP,TCP_KEEPIDLE,&keepIdle,sizeof(keepIdle));
#endif
#ifdef TCP_KEEPINTVL
      int keepInterval=10; lwip_setsockopt(incoming.fd(),IPPROTO_TCP,TCP_KEEPINTVL,&keepInterval,sizeof(keepInterval));
#endif
#ifdef TCP_KEEPCNT
      int keepCount=3; lwip_setsockopt(incoming.fd(),IPPROTO_TCP,TCP_KEEPCNT,&keepCount,sizeof(keepCount));
#endif
      WaitSlot* freeSlot=nullptr;
      for(auto& w:_waiting) if(!w.used) {freeSlot=&w;break;}
      if(!freeSlot) {
        struct linger l={1,0}; lwip_setsockopt(incoming.fd(),SOL_SOCKET,SO_LINGER,&l,sizeof(l));
        incoming.stop(); ++_rejectedCount;
      } else {
        freeSlot->client=incoming; freeSlot->used=true; freeSlot->ticket=0; freeSlot->since=now;
      }
    }
  }
  if(!_printer.isReady()) return;
  for(auto& w:_waiting) if(w.used && w.ticket && _acquire(w.ticket,JobQueue::RAW)) {
    _beginRaw(w); break;
  }
}
void PrintServer::task() {
  _doNetworkChange();
  _runPendingOps();
  if(!_buffer) return;
  if(networkReady() && !_server && millis()-_lastListenTry>=1000) {
    _lastListenTry=millis(); _server.begin(); _server.setNoDelay(true);
  }
  if((!networkReady() || !_server) && !(_owner()==JobQueue::RAW && _rawInput.eof)) return;
  if(_finStage!=FIN_IDLE) _runFinish();
  if(_owner()==JobQueue::RAW && _finStage==FIN_IDLE) {
    _handleClient();
    if(_owner()==JobQueue::RAW && _finStage==FIN_IDLE) {
      unsigned long now=millis(), idle=now-_lastActivityMs;
      unsigned long backIdle=now-_lastBackMs; if(backIdle<idle) idle=backIdle;
      if(!_rawUsed && rawCanFinish(_currentJob.bytesReceived,_currentJob.bytesSent,_rawInput.eof,_rawInput.quiet?0:1,idle,JOB_DATA_IDLE_END_MS,networkReady()||_rawInput.eof)) {
        _finishJobSuccess();
      } else if(now-_currentJob.startTime>JOB_MAX_DURATION_MS || idle>JOB_IDLE_TIMEOUT_MS ||
                 now-_lastSentMs>JOB_TX_STALL_MS) {
        _abortJob("RAW 作业超时");
      }
    }
  }
  // Allow queued connections even while another job owns USB.
  if(networkReady() && _server) _serviceQueue();
  // When there is no owner, drain only a bounded amount of unsolicited USB status.
  if(_owner()==JobQueue::NONE && _rxScratch) {
    for(int i=0;i<8 && _printer.readData(_rxScratch,RX_SCRATCH)>0;++i) {}
  }
}
const char* PrintServer::finishState() const {
  switch(_finStage) {
    case FIN_PUMP: return "drain"; case FIN_TAIL: return "tail";
    case FIN_SHUT_WR: return "fin"; case FIN_CLOSE: return "close";
    default: return "idle";
  }
}

// 作业正常结束的统一入口（v2.6.3）。
// 两个调用点：① 数据全量下发 + TCP 静默；② 客户端主动断开且收发字节数一致。
// 职责：记账 → 决定补不补 FF → 补 FF → 给客户端发 FIN 关连接。
//
// 为什么必须在这里发 FIN（而不是像 v2.6.2 之前那样只 _client.stop()）：
// Windows 打印后台判定"这份作业打完"靠的就是读到对端的 FIN。
// 实测（1390 / 192.168.11.205）只用 stop() 的后果：
//   固件侧 0.57 秒就记账 "已完成 35.9 KB"，客户端却 45~90 秒收不到 FIN；
//   Spooler 认为作业仍在打印，后续任务全堆在队列里等 TCP 超时。
void PrintServer::_finishJobSuccess() {
  bool needFf=false;
  if(_currentJob.bytesSent) {
    auto tp=_printer.tailPolicy();
    needFf=tp==TAIL_FF || (tp==TAIL_AUTO && _printer.wantsFormfeed() && !_jobSelfTerminated());
  }
  _finishSuccess=true; _startFinish(needFf);
}
// Nonblocking TCP write, retaining unread remainder per current connection.
size_t PrintServer::_pumpBackToClient() {
  if(!_clientAlive() || !_rxScratch || _closeSentMs) return 0;
  size_t total=0;
  for(int i=0;i<8;++i) {
    if(_rxOffset==_rxPending) {
      _rxOffset=_rxPending=0;
      int n=_printer.readData(_rxScratch,RX_SCRATCH);
      if(n<=0) break;
      _rxPending=(size_t)n;
    }
    int n=lwip_send(_clientFd(),_rxScratch+_rxOffset,_rxPending-_rxOffset,MSG_DONTWAIT);
    if(n<=0) {
      ++_backpressure;
      // No bytes lost on EAGAIN or short send. Socket errors are handled by the owner.
      break;
    }
    _rxOffset+=(size_t)n; total+=(size_t)n;
    _currentJob.bytesReturned+=(size_t)n; _lastBackMs=millis();
  }
  return total;
}
void PrintServer::_handleClient() {
  if(!_rawInput.eof && !_clientAlive()) { _rawErrno=EBADF; _abortJob("TCP 连接丢失"); return; }
  _pumpBackToClient();
  if(_printer.getRxDropped()!=_rawRxDropped) { _abortJob("USB 回读溢出"); return; }
  // Use only lwIP recv for RAW reads; WiFiClient's own receive buffer
  // and availability checks must not consume, close or mask this socket.
  // After a clean EOF, drain the PSRAM ring without further reads/probes.
  for(int i=0;i<4 && _rawInput.mayRead() && _rawUsed<_bufferSize;++i) {
    size_t want=szmin((size_t)PRINT_CHUNK,
      szmin(_bufferSize-_rawUsed,_bufferSize-_rawHead));
    int n=lwip_recv(_clientFd(),_buffer+_rawHead,want,MSG_DONTWAIT);
    int err=n<0?errno:0;
    auto kind=_rawInput.observe(n,err);
    if(kind==RawRead::Fatal) {
      _rawErrno=err;
      _abortJob("TCP 读取异常 (errno "+String(err)+")"); return;
    }
    if(kind==RawRead::Eof) {
      if(!_currentJob.bytesReceived) { _closeRaw(); return; }
      break;
    }
    if(kind!=RawRead::Data) break;
    if((size_t)n>want) { _abortJob("TCP 读取长度非法"); return; }
    _currentJob.bytesReceived+=(size_t)n; _lastActivityMs=millis();
    _noteHead(_buffer+_rawHead,n); _noteTail(_buffer+_rawHead,n);
    _rawHead=(_rawHead+(size_t)n)%_bufferSize; _rawUsed+=(size_t)n;
  }
  if(!_rawInput.eof && (!_clientAlive() || networkEpoch()!=_seenEpoch || !networkReady())) {
    _abortJob("网络连接中断"); return;
  }
  if(_rawUsed) {
    if(!_printer.isReady()) { _abortJob("USB 未就绪"); return; }
    if(!_usbTouched && _printer.wantsEscReset()) { _usbTouched=true; _resetPrinter(); }
    size_t n=szmin(_rawUsed,szmin((size_t)USB_XFER_CHUNK,_bufferSize-_rawTail));
    _usbTouched=true;
    int sent=_printer.sendData(_buffer+_rawTail,n);
    if(sent>0) _currentJob.bytesSent+=(size_t)sent;
    if(!exactWrite(sent,n)) { _abortJob("USB 未完整发送 - "+_printer.getLastError()); return; }
    _rawTail=(_rawTail+n)%_bufferSize; _rawUsed-=n;
    _lastActivityMs=_lastSentMs=millis();
    _pumpBackToClient();
    if(!_rawInput.eof && (networkEpoch()!=_seenEpoch || !networkReady())) { _abortJob("网络中断"); return; }
    yield();
  }

}

// --- 作业头/尾字节跟踪 ------------------------------------------
// 只留开头/结尾各 24 字节，够判断语言与收尾方式，又不占内存。
void PrintServer::_noteHead(const uint8_t* d, size_t n) {
  if (n == 0 || _jobHeadLen >= JOB_HEAD_KEEP) return;   // 只记最前面那一段
  size_t take = szmin(n, JOB_HEAD_KEEP - _jobHeadLen);
  memcpy(_jobHead + _jobHeadLen, d, take);
  _jobHeadLen += take;
}

void PrintServer::_noteTail(const uint8_t* d, size_t n) {
  if (n == 0) return;
  if (n >= JOB_TAIL_KEEP) {
    memcpy(_jobTail, d + (n - JOB_TAIL_KEEP), JOB_TAIL_KEEP);
    _jobTailLen = JOB_TAIL_KEEP;
    return;
  }
  size_t overflow = (n > (JOB_TAIL_KEEP - _jobTailLen))
                      ? (n - (JOB_TAIL_KEEP - _jobTailLen)) : 0;
  if (overflow) {
    memmove(_jobTail, _jobTail + overflow, _jobTailLen - overflow);
    _jobTailLen -= overflow;
  }
  memcpy(_jobTail + _jobTailLen, d, n);
  _jobTailLen += n;
}

// 驱动自己在末尾收尾了吗？
// 实测各家的收尾花样（03F0:622A 装的 HP LaserJet MFP M129-M134 PCLm-S 驱动，
// 179.4 KB 作业尾部实测为 "ef\n181436\n%%EOF\n" —— 是 PDF 系收尾，既不是 UEL 也不是 FF）：
//   - 以 FF(0x0C) 结尾             —— PCL/ESC-P 系
//   - 尾部含 UEL ESC%-12345X       —— PJL 系（PCL5/PCL6）
//   - 尾部含 "%%EOF"               —— PCLm / PDF 系
//   - 尾部含 "@PJL EOJ"            —— PJL 作业结束命令
//   - 尾部含 "JE" + BC=1          —— Epson ESC/P2 Remote Mode 的 "*JE BC=1 00"
//                                     （flush 打印机缓冲；Epson 1390 实测尾部 =
//                                      "REMOTE1" + "JE BC=1 00" + ESC 00 00 00）
//   - 尾部含 ESC 00 00 00          —— Epson 退出 Remote Mode 的终止符
bool PrintServer::_jobSelfTerminated() const {
  if (_jobTailLen == 0) return false;
  if (_jobTail[_jobTailLen - 1] == 0x0C) return true;          // 换页符

  struct Sig { const char* s; size_t n; };
  static const Sig sigs[] = {
    {"\x1B" "%-12345X", 9},   // UEL（PJL 系）
    {"%%EOF",          5},   // PCLm / PDF
    {"@PJL EOJ",       8},   // PJL 作业结束命令
    {"\x04",           1},   // PostScript 的作业结束符 Ctrl-D
    {"\x1B" "\x00\x00\x00", 4},   // Epson 退出 ESC/P2 Remote Mode
    {"JE",             2},   // Epson "*JE BC=1 00"（flush 缓冲）
  };
  for (size_t k = 0; k < sizeof(sigs) / sizeof(sigs[0]); k++) {
    const uint8_t* p = (const uint8_t*)sigs[k].s;
    size_t n = sigs[k].n;
    if (n > _jobTailLen) continue;
    for (size_t i = 0; i + n <= _jobTailLen; i++) {
      if (memcmp(_jobTail + i, p, n) == 0) return true;
    }
  }
  return false;
}

static String hexOf(const uint8_t* d, size_t n) {
  String s;
  s.reserve(n * 3 + 1);
  for (size_t i = 0; i < n; i++) {
    char b[4];
    snprintf(b, sizeof(b), "%02X ", d[i]);
    s += b;
  }
  return s;
}
String PrintServer::getJobTailHex() const { return hexOf(_jobTail, _jobTailLen); }
String PrintServer::getJobHeadHex() const { return hexOf(_jobHead, _jobHeadLen); }

void PrintServer::_resetPrinter() {
  // 机型库是最终裁决。HP PCLm/GDI 等主机型收到 ESC @ 会污染当前语言状态，
  // 异常路径也绝不能绕过 Q_NO_ESC_RESET。
  if (!_printer.wantsEscReset() || _printer.getState() != PRINTER_READY) return;
  static const uint8_t resetSeq[] = {0x1B, '@'};  // ESC @ 打印机初始化
  // 短超时：这是控制性写入，不是业务数据。打印机若已死，2 秒足够判定，
  // 绝不能让这 2 个字节把 task() 堵住 30 秒（见 config.h 的 CTRL_WRITE_TIMEOUT_MS）。
  _printer.sendData(resetSeq, sizeof(resetSeq), CTRL_WRITE_TIMEOUT_MS);
}

void PrintServer::_abortJob(const String& reason) {
  if(_owner()!=JobQueue::RAW) return;
  if(_currentJob.bytesReceived || _usbTouched) {
    ++_failedJobs;
    _lastRawErrno.store(_rawErrno);
    _lastRawDiscarded.store(_currentJob.bytesReceived>_currentJob.bytesSent?
        _currentJob.bytesReceived-_currentJob.bytesSent:0);
    _lastRawHadEof.store(_rawInput.eof);
    _lastRawHadTail.store(_jobSelfTerminated());
    snprintf(_lastJob,sizeof(_lastJob),"失败/中断：%s",reason.c_str());
    // TCP acknowledgement/peer connection can fail after the selected job
    // boundary and all USB data have already been sent. Do NOT reset a device
    // still physically printing a complete document.
    bool boundarySent=usbBoundaryComplete(_usbBoundarySent,_rawInput.eof,
        _currentJob.bytesReceived,_currentJob.bytesSent,_rawUsed,_finNeedFf);
    if(needsUsbRecovery(_usbTouched,boundarySent)) _printer.markInterrupted();
  }
  _closeRaw(true);
}
void PrintServer::_closeRaw(bool resetSocket) {
  if(_clientAlive()) {
    if(resetSocket) { struct linger l={1,0}; lwip_setsockopt(_clientFd(),SOL_SOCKET,SO_LINGER,&l,sizeof(l)); }
    _client.stop();
  }
  _diagnosticFd.store(-1); _closeSentMs=0; _finStage=FIN_IDLE;
  _finNeedFf=false; _rxPending=_rxOffset=0; _rawHead=_rawTail=_rawUsed=0;
  _currentJob.active=false; _usbTouched=false; _usbBoundarySent=false; _finishTailWritten=false;
  _release(JobQueue::RAW); // only after socket and finish state are gone
}
void PrintServer::_completeRaw(bool success) {
  _lastJobMs=millis()-_currentJob.startTime;
  if(success) {
    ++_totalJobs; _totalBytes+=_currentJob.bytesSent;
    snprintf(_lastJob,sizeof(_lastJob),"已发送 %.1f KB（不代表物理出纸完成）",_currentJob.bytesSent/1024.0);
    _closeRaw();
  } else _abortJob("收尾失败");
}
void PrintServer::_startFinish(bool ff) {
  _finNeedFf=ff; _usbBoundarySent=!ff; _finishTailWritten=false;
  _finHardStartMs=_finStartMs=millis(); _finStage=FIN_PUMP;
}
void PrintServer::_runFinish() {
  unsigned long now=millis(), elapsed=now-_finStartMs;
  // Only provisional (idle-derived) boundaries are probed. A real
  // EOF is sticky, even when the peer closes its read side later.
  if (_rawInput.mayRead() && _clientAlive()) {
    uint8_t probe=0;
    int n=lwip_recv(_clientFd(),&probe,1,MSG_PEEK|MSG_DONTWAIT);
    int err=n<0?errno:0;
    auto kind=_rawInput.observe(n,err);
    if(kind==RawRead::Fatal) {
      _rawErrno=err;
      _abortJob("TCP 收尾连接异常 (errno "+String(err)+")"); return;
    }
    if(kind==RawRead::Retry) {
      if(now-_finHardStartMs>=2000) {
        _rawErrno=err; _abortJob("TCP 收尾重试超时");
      }
      return;
    }
    if(kind==RawRead::Data) {
      if(resumeProvisionalFinish(_rawInput.eof,_finishTailWritten,_finStage==FIN_CLOSE,1)) {
        _finStage=FIN_IDLE; _finNeedFf=false; _usbBoundarySent=false;
        _lastActivityMs=now; return;
      }
      _usbBoundarySent=false;
      _abortJob("收尾后仍收到打印数据，作业未完整"); return;
    }
  }
  switch(_finStage) {
    case FIN_PUMP: {
      size_t moved=_pumpBackToClient();
      if(moved) _finStartMs=now;
      if(now-_finHardStartMs>=2000 || (!moved && elapsed>=300 && _rxOffset==_rxPending)) {
        if(_rxOffset!=_rxPending) { _abortJob("TCP 回读发送超时"); return; }
        _finStage=FIN_TAIL;
      }
      break;
    }
    case FIN_TAIL: {
      bool need=_finNeedFf; _finNeedFf=false; // never emit a duplicate FF
      if(need) {
        const uint8_t ff=0x0C;
        if(_printer.sendData(&ff,1,CTRL_WRITE_TIMEOUT_MS)!=1) { _usbBoundarySent=false; _abortJob("收尾发送失败"); return; }
        _finishTailWritten=true;
      }
      _usbBoundarySent=true;
      _finStartMs=millis(); _finHardStartMs=_finStartMs; _finStage=FIN_SHUT_WR; break;
    }
    case FIN_SHUT_WR:
      _pumpBackToClient();
      if(_rxOffset!=_rxPending) {
        if(now-_finHardStartMs>2000) _abortJob("TCP 回读发送超时");
        break;
      }
      _closeClient(); break;
    case FIN_CLOSE:
      _releaseClientIfDue(); break;
    default: _abortJob("非法收尾状态"); break;
  }
}
void PrintServer::_closeClient() {
  if(!_clientAlive() || lwip_shutdown(_clientFd(),SHUT_WR)!=0) {
    _rawErrno=_clientAlive()?errno:EBADF;
    _abortJob("TCP FIN 发送失败 (errno "+String(_rawErrno)+")"); return;
  }
  _closeSentMs=millis(); if(!_closeSentMs) _closeSentMs=1;
  _finStage=FIN_CLOSE;
}
void PrintServer::_releaseClientIfDue() {
  if(millis()-_closeSentMs>=FIN_RELEASE_MS) _completeRaw(_finishSuccess);
}

bool PrintServer::printTestPage() {
  if (!_printer.isReady()) {
    snprintf(_lastJob, sizeof(_lastJob), "失败：打印机未连接");
    return false;
  }

  // 主机型（PCLm / PCL3GUI / GDI）只认官方驱动产生的页面描述流。
  // 纯文本测试页发过去它既不渲染也不结束作业 —— 面板永久卡在"正在打印"，
  // 后面所有作业都进不来，只能人工断电。所以这类机器直接拒绝，一个字节都不发。
  if (!_printer.textTestPageSupported()) {
    snprintf(_lastJob, sizeof(_lastJob),
             "已拒绝：本机是主机型打印机，不认纯文本测试页（请用电脑打印来验证链路）");
    return false;
  }

  PrinterInfo pi;
  _printer.getPrinterInfoCopy(pi, 500);

  String body;
#if TESTPAGE_PREPEND_ESC_RESET
  body += "\x1B" "@";   // ESC @ —— ESC/P 打印机初始化
#endif
  body += "\r\n";
  body += "     ESP32-S3 WiFi Print Server\r\n";
  body += "     ==========================\r\n\r\n";
  body += "  固件版本 : " + String(FW_VERSION) + "\r\n";
  body += "  IP 地址  : " + WiFi.localIP().toString() + "\r\n";
  body += "  运行时长 : " + String(millis() / 1000) + " 秒\r\n";
  body += "  打印机   : " + pi.mfg + " " + pi.mdl + "\r\n";
  body += "  命令语言 : " + (pi.cmd.length() ? pi.cmd : String("(未知)")) + "\r\n";
  body += "  端口状态 : " + _printer.getStatusText() + "\r\n";
  body += "  设备 ID  : " + (pi.deviceId.length() ? pi.deviceId : String("(无)")) + "\r\n";
  body += "\r\n  如果你能看到这段文字，说明整条链路完全正常。\r\n";
  body += "\r\n\r\n\r\n";
  body += "\x0C";   // 走纸换页

  int sent = _printer.sendData((const uint8_t*)body.c_str(), body.length());
  if (exactWrite(sent,body.length())) {
    snprintf(_lastJob, sizeof(_lastJob), "已打印测试页（%u 字节）", (unsigned)sent);
    return true;
  }
  _printer.markInterrupted(); _failedJobs++;
  snprintf(_lastJob, sizeof(_lastJob), "测试页发送失败 - %s", _printer.getLastError().c_str());
  return false;
}
