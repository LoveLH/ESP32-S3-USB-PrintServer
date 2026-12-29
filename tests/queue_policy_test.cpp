#include "../job_queue.h"
#include "../print_policy.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>
int main() {
  using Q=JobQueue; Q q;
  auto raw=q.enqueue(Q::RAW,"192.168.1.1",0);
  auto ipp=q.enqueue(Q::IPP,"192.168.1.2",1);
  auto raw2=q.enqueue(Q::RAW,"192.168.1.3",2);
  auto raw3=q.enqueue(Q::RAW,"192.168.1.4",3);
  assert(raw && ipp && raw2 && raw3);
  assert(!q.enqueue(Q::RAW,"overflow",4));
  assert(!q.acquire(ipp,Q::IPP)); // FIFO
  assert(q.acquire(raw,Q::RAW));
  assert(!q.acquire(ipp,Q::IPP)); // old connection FIN/close still owns
  assert(!q.exclusive(Q::USBIP,"usbip",4));
  assert(!q.cancel(raw)); // cannot cancel active through pending API
  assert(q.cancel(raw2));
  assert(!q.contains(raw2));
  assert(!q.release(Q::IPP)); // wrong owner cannot release
  assert(q.release(Q::RAW));
  assert(q.acquire(ipp,Q::IPP));
  auto snap=q.snapshot(); assert(snap.active.id==ipp && snap.count==1 && snap.pending[0].id==raw3);
  q.clearPending(); // network epoch flush; cannot tear active owner
  assert(q.owner()==Q::IPP && !q.contains(raw3));
  assert(q.release(Q::IPP));
  assert(q.exclusive(Q::USBIP,"usbip",5));
  auto a=q.enqueue(Q::RAW,"a",6); assert(a);
  assert(!q.acquire(a,Q::RAW));
  assert(q.release(Q::USBIP)); assert(q.acquire(a,Q::RAW)); assert(q.release(Q::RAW));
  assert(!q.busy());
  // No premature FIN after a 2s/10s interruption; explicit FIN or 15s compatibility fallback.
  for(uint32_t ms: {0u,100u,1500u,2000u,5000u,10000u,14999u}) {
    assert(!rawCanFinish(1000,1000,false,0,ms,15000,true));
  }
  assert(rawCanFinish(1000,1000,false,0,15000,15000,true));
  assert(rawCanFinish(1000,1000,true,0,1,15000,true));
  assert(!rawCanFinish(1000,999,true,0,30000,15000,true));
  assert(!rawCanFinish(1000,1000,true,3,30000,15000,true));
  assert(!rawCanFinish(1000,1000,false,0,30000,15000,false));
  assert(!rawCanFinish(0,0,true,0,30000,15000,true));
  assert(exactWrite(100,100) && !exactWrite(99,100) && !exactWrite(-1,100));
  assert(!needsUsbRecovery(false,false)); // empty probe
  assert(needsUsbRecovery(true,false)); // partial/uncertain
  assert(!needsUsbRecovery(true,true)); // lost FIN after full USB boundary
  puts("PASS: bounded FIFO, cancellation, ownership, network loss, finish policy and short writes");
}
