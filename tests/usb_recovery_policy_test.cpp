#include "../usb_recovery_policy.h"
#include "../job_queue.h"
#include "../print_policy.h"
#include <cassert>
#include <cstdio>
int main() {
  using S=UsbRecoveryState;
  using A=PortOffAction;
  assert(!recoveryRetryDue(false,S::Idle,0,1000,0,2));
  assert(!recoveryRetryDue(true,S::Idle,0,999,1000,2));
  assert(recoveryRetryDue(true,S::Idle,0,1000,1000,2));
  assert(!recoveryRetryDue(true,S::PortOff,1,99999,0,2));
  assert(!recoveryRetryDue(true,S::Enumerating,1,99999,0,2));
  assert(recoveryRetryDue(true,S::Failed,1,6000,6000,2));
  assert(!recoveryRetryDue(true,S::Failed,2,99999,0,2));
  assert(!recoveryRetryDue(true,S::Failed,1,0xfffffff0u,0x10u,2));
  assert(recoveryRetryDue(true,S::Failed,1,0x20u,0x10u,2));
  assert(recoveryPortOffAction(true,499,500,6000)==A::Wait);
  assert(recoveryPortOffAction(true,500,500,6000)==A::PowerOn);
  assert(recoveryPortOffAction(false,5999,500,6000)==A::Wait);
  assert(recoveryPortOffAction(false,6000,500,6000)==A::PowerOnFailedDrain);
  JobQueue q;
  auto a=q.enqueue(JobQueue::RAW,"a",1), b=q.enqueue(JobQueue::IPP,"b",2);
  assert(q.acquire(a,JobQueue::RAW));
  assert(!q.reserveRecovery(4)); // never interrupt active USB owner
  assert(q.release(JobQueue::RAW));
  assert(q.reserveRecovery(5)); // queued client preserved, no deadlock
  assert(q.contains(b) && !q.acquire(b,JobQueue::IPP));
  assert(!q.exclusive(JobQueue::USBIP,"ip",6));
  assert(q.release(JobQueue::MAINTENANCE));
  assert(q.acquire(b,JobQueue::IPP));
  assert(!q.reserveRecovery(7));
  assert(q.release(JobQueue::IPP));
  // Network reply fails after full USB stream: avoid a pointless reset.
  assert(usbBoundaryComplete(true,false,100,100,0,false));
  assert(usbBoundaryComplete(false,true,100,100,0,false));
  assert(!usbBoundaryComplete(false,false,100,100,0,false)); // uncertain boundary
  assert(!usbBoundaryComplete(true,false,100,99,1,false));
  assert(!usbBoundaryComplete(true,false,100,100,0,true)); // tail pending
  assert(!usbBoundaryComplete(true,false,0,0,0,false)); // empty probe
  assert(resumeProvisionalFinish(false,false,false,10));
  assert(!resumeProvisionalFinish(true,false,false,10));
  assert(!resumeProvisionalFinish(false,true,false,10));
  assert(!resumeProvisionalFinish(false,false,true,10));
  printf("PASS: bounded link recovery, rollback-on-timeout policy, maintenance ownership with FIFO, and RAW boundaries\n");
}
