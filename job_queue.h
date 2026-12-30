#ifndef PRINT_JOB_QUEUE_H
#define PRINT_JOB_QUEUE_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// Bounded FIFO of metadata only. The caller serializes every operation.
// No socket, heap allocation, or USB I/O under the scheduler lock.
class JobQueue {
public:
  enum Owner : uint8_t { NONE, RAW, IPP, USBIP, MAINTENANCE };
  static constexpr size_t CAPACITY = 4;
  struct Entry { uint32_t id; Owner owner; uint32_t since; char peer[16]; };
  struct Snapshot { Entry active; Entry pending[CAPACITY]; size_t count; };
  uint32_t enqueue(Owner owner, const char* peer, uint32_t now) {
    if ((owner != RAW && owner != IPP) || count_ == CAPACITY) return 0;
    Entry& e = pending_[count_++];
    do { ++sequence_; } while (!sequence_ || sequence_ == active_.id || existsBefore(sequence_, count_-1));
    e.id = sequence_; e.owner = owner; e.since = now;
    copyPeer(e.peer, peer);
    return e.id;
  }
  bool contains(uint32_t id) const { return id && existsBefore(id,count_); }
  bool acquire(uint32_t id, Owner owner) {
    if (active_.owner != NONE || !count_ || pending_[0].id != id ||
        pending_[0].owner != owner) return false;
    active_ = pending_[0]; erase(0); return true;
  }
  bool exclusive(Owner owner, const char* peer, uint32_t now) {
    if (active_.owner != NONE || count_ || (owner != USBIP && owner != MAINTENANCE)) return false;
    active_ = {}; active_.owner = owner; active_.since = now; copyPeer(active_.peer,peer);
    return true;
  }
  // Recovery is necessary to make queued jobs serviceable. Allow maintenance
  // to own the idle channel without discarding or leapfrogging actual jobs.
  bool reserveRecovery(uint32_t now) {
    if (active_.owner != NONE) return false;
    active_ = {}; active_.owner = MAINTENANCE; active_.since = now;
    copyPeer(active_.peer,"usb-recover"); return true;
  }
  bool release(Owner owner) {
    if (owner == NONE || active_.owner != owner) return false;
    active_ = {}; return true;
  }
  bool cancel(uint32_t id) {
    if (!id) return false;
    for (size_t i=0;i<count_;++i) if (pending_[i].id == id) { erase(i); return true; }
    return false;
  }
  void clearPending() { count_=0; }
  Owner owner() const { return active_.owner; }
  bool busy() const { return owner()!=NONE || count_!=0; }
  Snapshot snapshot() const {
    Snapshot s={}; s.active=active_; s.count=count_;
    for (size_t i=0;i<count_;++i) s.pending[i]=pending_[i];
    return s;
  }
private:
  Entry active_={};
  Entry pending_[CAPACITY]={};
  size_t count_=0; uint32_t sequence_=0;
  bool existsBefore(uint32_t id,size_t limit) const {
    for(size_t i=0;i<limit;++i) { if(pending_[i].id==id) return true; }
    return false;
  }
  static void copyPeer(char (&out)[16],const char* peer) {
    memset(out,0,sizeof(out)); if(peer) strncpy(out,peer,sizeof(out)-1);
  }
  void erase(size_t i) {
    for(size_t j=i+1;j<count_;++j) pending_[j-1]=pending_[j];
    --count_; pending_[count_]={};
  }
};
#endif
