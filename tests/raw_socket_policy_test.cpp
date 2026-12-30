#include "../raw_socket_policy.h"
#include "../print_policy.h"
#include <sys/socket.h>
#include <unistd.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

int main() {
  RawInputState st;
  assert(st.observe(-1,EINTR)==RawRead::Retry && !st.quiet);
  assert(st.observe(-1,ENOENT)==RawRead::Retry && !st.quiet);
  assert(st.observe(-1,EAGAIN)==RawRead::Quiet && st.quiet);
  assert(st.observe(5,0)==RawRead::Data && !st.quiet);
  assert(st.observe(-1,ECONNRESET)==RawRead::Fatal && st.mayRead());
  assert(st.observe(0,0)==RawRead::Eof && st.quiet && !st.mayRead());
  assert(st.observe(-1,ENOTCONN)==RawRead::Eof && !st.mayRead());

  // Actual HP diagnostic: accepted 325034, sent 303104, leaving 21930.
  // Once FIN is seen no read/peek may discard the accepted remainder.
  size_t received=325034, sent=303104, remaining=received-sent;
  unsigned probes=0;
  while(remaining) {
    if(st.mayRead()) ++probes;
    size_t chunk=remaining>8192?8192:remaining;
    remaining-=chunk; sent+=chunk;
  }
  assert(!probes && received==sent);
  assert(rawCanFinish(received,sent,st.eof,0,0,15000,true));
  assert(usbBoundaryComplete(false,st.eof,received,sent,remaining,false));
  assert(!needsUsbRecovery(true,true));
  st.reset();
  assert(st.mayRead() && !st.quiet);
  assert(!rawCanFinish(received,sent,false,1,30000,15000,true));

  // Real UNIX stream: normal half-close while queued bytes remain, then
  // complete peer close. No more input API calls once recv reports EOF.
  int pair[2]; assert(socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0);
  std::vector<unsigned char> data(21930), accepted, output;
  for(size_t i=0;i<data.size();++i) data[i]=(unsigned char)(i%251);
  assert(write(pair[0],data.data(),data.size())==(ssize_t)data.size());
  assert(shutdown(pair[0],SHUT_WR)==0);
  unsigned char buf[8192];
  while(st.mayRead()) {
    int n=recv(pair[1],buf,sizeof(buf),MSG_DONTWAIT);
    RawRead result=st.observe(n,n<0?errno:0);
    assert(result==RawRead::Data || result==RawRead::Eof);
    if(result==RawRead::Data) accepted.insert(accepted.end(),buf,buf+n);
  }
  close(pair[0]);
  assert(st.eof && accepted==data);
  for(size_t i=0;i<accepted.size();i+=8192) {
    assert(!st.mayRead());
    size_t n=accepted.size()-i; if(n>8192) n=8192;
    output.insert(output.end(),accepted.begin()+i,accepted.begin()+i+n);
  }
  close(pair[1]);
  assert(output==data);
  puts("PASS: sticky FIN, no post-EOF read, exact buffered drain, fatal vs transient, real half-close");
}
