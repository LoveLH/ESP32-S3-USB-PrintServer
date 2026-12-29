#ifndef PRINT_POLICY_H
#define PRINT_POLICY_H
#include <stddef.h>
#include <stdint.h>

// Raw AppSocket has no Content-Length. Peer FIN is a reliable transport boundary;
// silence is merely a compatibility heuristic for clients awaiting server FIN.
inline bool rawCanFinish(size_t received,size_t sent,bool peerEof,int available,
                         uint32_t idleMs,uint32_t idleLimit,bool networkReady) {
  return networkReady && received>0 && sent==received && available==0 &&
         (peerEof || idleMs>=idleLimit);
}
inline bool exactWrite(int sent,size_t requested) {
  return sent>=0 && (size_t)sent==requested;
}
inline bool needsUsbRecovery(bool touched,bool boundarySent) {
  return touched && !boundarySent;
}
#endif
