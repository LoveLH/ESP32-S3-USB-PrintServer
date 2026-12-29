#ifndef OTA_GATE_H
#define OTA_GATE_H
#include <Arduino.h>
#include <atomic>
class UsbPrinter;
class PrintServer;

// The print queue lock atomically reserves OTA before any writes. The print task
// and USB task reach their next safe boundary and acknowledge, rather than being
// forcibly suspended while owning a lock. Only the reserved owner may release.
extern std::atomic<bool> g_otaBusy;
void otaPrepareReservation();
void otaPrintPauseAcknowledged(bool parked);
bool otaUsbPausePoint(UsbPrinter& printer);
bool otaPauseHardware();
void otaResumeHardware(PrintServer& printSvr);
#endif
