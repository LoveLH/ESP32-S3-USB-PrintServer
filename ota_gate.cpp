#include "ota_gate.h"
#include "usb_printer.h"
#include "print_server.h"
#include <esp_task_wdt.h>

std::atomic<bool> g_otaBusy{false};
static std::atomic<bool> s_printParked{false}, s_usbRequest{false};
static std::atomic<int> s_usbState{0}; // 0 running, 1 parked, 2 failed, 3 parking, 4 requested
extern TaskHandle_t usbTaskHandle;
extern TaskHandle_t printTaskHandle;
extern UsbPrinter usbPrinter;

void otaPrepareReservation() { s_printParked.store(false); }

void otaPrintPauseAcknowledged(bool parked) { s_printParked.store(parked); }

bool otaUsbPausePoint(UsbPrinter& printer) {
  static bool stopAttempted=false; // USB task owns this variable and IN transfer
  if (s_usbRequest.load()) {
    int expected=4;
    if (s_usbState.compare_exchange_strong(expected,3)) {
      // A connected printer's background IN transfer must finish cancellation.
      // Disconnected is safe only if no late transfer/close is still pending.
      bool ok;
      if(printer.isConnected()) {
        stopAttempted=true;
        ok=printer.setInStreamSuspended(true);
      } else {
        ok=!printer.pendingTransfers() && !printer.closePending();
      }
      s_usbState.store(ok?1:2);
    }
    return true;
  }
  int expected=4;
  s_usbState.compare_exchange_strong(expected,0); // cancel before task starts parking
  if (s_usbState.load() || stopAttempted) {
    if(stopAttempted) {
      if(!printer.setInStreamSuspended(false)) return true;
      stopAttempted=false;
    }
    s_usbState.store(0);
  }
  return false;
}

static void waitTick() {
  // Manual upload runs on the subscribed loop task; the online worker doesn't.
  if (esp_task_wdt_status(NULL)==ESP_OK) esp_task_wdt_reset();
  delay(10);
}

bool otaPauseHardware() {
  if(!g_otaBusy.load()) return false;
  const uint32_t start=millis();
  // First stop print task; it might still be finishing an idle status query.
  while(printTaskHandle && !s_printParked.load() && millis()-start<10000) waitTick();
  if(printTaskHandle && !s_printParked.load()) return false;
  // Then USB task can safely drain its background transfer and park.
  s_usbRequest.store(true);
  if(usbTaskHandle) {
    int expected=0;
    if(!s_usbState.compare_exchange_strong(expected,4)) return false;
  }
  while(usbTaskHandle && s_usbState.load()>2 && millis()-start<15000) waitTick();
  return !usbTaskHandle || s_usbState.load()==1;
}

void otaResumeHardware(PrintServer& printSvr) {
  s_usbRequest.store(false);
  int expected=4;
  s_usbState.compare_exchange_strong(expected,0);
  // Let USB restore its normal IN transfer before allowing new print jobs.
  uint32_t start=millis();
  while(usbTaskHandle && s_usbState.load() && millis()-start<15000) waitTick();
  if(usbTaskHandle && s_usbState.load()) usbPrinter.markInterrupted();
  printSvr.releaseOta();
}
