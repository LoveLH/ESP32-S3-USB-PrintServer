#ifndef RAW_SOCKET_POLICY_H
#define RAW_SOCKET_POLICY_H
#include <errno.h>

// One socket receive API, with a sticky EOF. A successful FIN is a
// transport boundary; never probe/read that socket again after EOF.
enum class RawRead { Data, Quiet, Retry, Eof, Fatal };
inline RawRead classifyRawRead(int result, int error) {
  if (result > 0) return RawRead::Data;
  if (result == 0) return RawRead::Eof;
  if (error == EAGAIN || error == EWOULDBLOCK) return RawRead::Quiet;
  // EINTR is retryable. Arduino-ESP32 NetworkClient also treats ENOENT
  // from the VFS as transient. Neither is evidence of an idle boundary.
  if (error == EINTR || error == ENOENT) return RawRead::Retry;
  return RawRead::Fatal;
}
struct RawInputState {
  bool eof=false, quiet=false;
  void reset() { eof=quiet=false; }
  bool mayRead() const { return !eof; }
  RawRead observe(int result, int error) {
    if(eof) return RawRead::Eof;
    auto kind=classifyRawRead(result,error);
    if(kind==RawRead::Eof) eof=true;
    quiet=kind==RawRead::Quiet || eof;
    return kind;
  }
};
#endif
