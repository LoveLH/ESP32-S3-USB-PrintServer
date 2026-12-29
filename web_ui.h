#ifndef WEB_UI_H
#define WEB_UI_H

#include <Arduino.h>
#include <WebServer.h>
#include <Update.h>
#include "auth.h"
#include "wifi_manager.h"
#include "usb_printer.h"
#include "print_server.h"
#include "config.h"
#include "crashlog.h"
#include "object_ota.h"

class WebUI {
public:
  WebUI(WiFiManager& wifi, UsbPrinter& printer, PrintServer& printSvr);

  void begin();
  void task();
  bool otaOperationBusy();

private:
  WebServer     _server;
  WiFiManager&  _wifi;
  UsbPrinter&   _printer;
  PrintServer&  _printSvr;
  Auth          _auth;

  bool   _otaRejected;
  bool   _otaFileSeen=false, _otaFileComplete=false, _manualOtaOwnsGate=false;
  String _otaError;
  ObjectOta _objectOta;
  void _handleObjectOtaStatus();
  void _handleObjectOtaCheck();
  void _handleObjectOtaInstall();
  bool _allowDuringUpgrade();
  void _finishManualOta();

  // --- 鉴权辅助 ---
  String _reqToken();          // 从 Cookie / Authorization 里取会话令牌
  bool   _sameOrigin();        // 简易 CSRF 校验
  bool   _hostOk();            // Host 白名单（防 DNS 重绑定）
  // allowDefaultPass=true 的接口允许"还没改掉出厂密码"时调用（初次配网必须能连 WiFi）
  bool   _requireAuth(bool allowDefaultPass = false);

  // 路由
  void _handleRoot();
  void _handleStatus();
  void _handleQueueCancel();
  void _handleAuthState();
  void _handleLogin();
  void _handleLogout();
  void _handleChangePass();
  void _handleFactoryReset();
  void _handleWifiScan();
  void _handleWifiConnect();
  void _handleWifiConnectState();
  void _handleRestart();
  void _handlePrinterReset();
  void _handleTestPage();
  void _handleOta();        // 上传结束后回调
  void _handleOtaUpload();  // 上传过程中流式写 flash
  void _handleDebug();      // 读取 RTC 崩溃日志
  void _handleNotFound();

  void _sendPage();
  static String _jsonEscape(const String& s);
};

#endif // WEB_UI_H
