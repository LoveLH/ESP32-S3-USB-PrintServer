#ifndef USB_RECOVERY_POLICY_H
#define USB_RECOVERY_POLICY_H
#include <stdint.h>

// A link reset must NEVER manufacture print bytes or replay a failed job.
// The transport adapter performs the actual USB Host calls on its own task.
enum class UsbRecoveryState : uint8_t { Idle, Requested, PortOff, Enumerating, Success, Failed };
inline bool recoveryActive(UsbRecoveryState s) {
  return s==UsbRecoveryState::Requested || s==UsbRecoveryState::PortOff || s==UsbRecoveryState::Enumerating;
}
inline bool recoveryRetryDue(bool needed,UsbRecoveryState s,unsigned attempts,uint32_t now,uint32_t due,unsigned limit) {
  return needed && !recoveryActive(s) && attempts<limit && (int32_t)(now-due)>=0;
}
enum class PortOffAction : uint8_t { Wait, PowerOn, PowerOnFailedDrain };
inline PortOffAction recoveryPortOffAction(bool drained, uint32_t elapsed,
                                          uint32_t minOff, uint32_t maxWait) {
  if(drained && elapsed>=minOff) return PortOffAction::PowerOn;
  if(elapsed>=maxWait) return PortOffAction::PowerOnFailedDrain;
  return PortOffAction::Wait;
}
#endif
