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
// Full stream at a selected boundary, even if TCP FIN/ack fails later.
inline bool usbBoundaryComplete(bool selected,bool peerEof,size_t received,size_t sent,
                                 size_t buffered,bool tailPending) {
  return received>0 && received==sent && buffered==0 && !tailPending && (selected||peerEof);
}
inline bool resumeProvisionalFinish(bool peerEof,bool tailWritten,bool finSent,int available) {
  return !peerEof && !tailWritten && !finSent && available>0;
}
#endif
