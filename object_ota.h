#ifndef OBJECT_OTA_H
#define OBJECT_OTA_H
#include <Arduino.h>
#include "ota_manifest_policy.h"

class PrintServer;
class UsbPrinter;
class WiFiManager;

class ObjectOta {
public:
  struct Status {
    bool configured=false, busy=false, available=false;
    const char* state="unconfigured";
    String latestVersion;
    String message;
    unsigned progress=0;
  };
  ObjectOta(PrintServer& printSvr, UsbPrinter& printer, WiFiManager& wifi);
  Status status();
  bool busy();
  bool requestCheck(String& error);
  bool requestInstall(const String& expectedVersion,String& error);
private:
  PrintServer& _print;
  UsbPrinter& _printer;
  WiFiManager& _wifi;
  SemaphoreHandle_t _lock;
  Status _status;
  OtaPolicy::Manifest _candidate;
  uint32_t _checkedAt=0;
  void _runCheck();
  void _runInstall();
  static void _checkTask(void* self);
  static void _installTask(void* self);
  void _fail(const char* message);
  bool _startTask(TaskFunction_t fn,const char* name);
  void _progress(unsigned percentage);
};
#endif
