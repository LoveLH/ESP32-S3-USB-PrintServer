#ifndef OTA_MANIFEST_POLICY_H
#define OTA_MANIFEST_POLICY_H

// Pure C++ policy: deliberately narrow, deterministic canonical text. No JSON parser
// ambiguity, object-store redirects, percent escapes, relative-path traversal, etc.
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace OtaPolicy {
struct Version { uint32_t major=0, minor=0, patch=0; bool dev=false; };
struct Manifest {
  char version[32]={};
  uint32_t size=0;
  char shaHex[65]={};
  char path[256]={};
  uint8_t sha256[32]={};
  uint8_t signature[80]={};
  size_t signatureLen=0;
  size_t signedLen=0;
};
inline bool digit(char c) { return c>='0' && c<='9'; }
inline bool alnum(char c) { return digit(c)||(c>='A'&&c<='Z')||(c>='a'&&c<='z'); }
inline bool decimal(const char*& p, uint32_t& result) {
  if(!digit(*p) || (*p=='0' && digit(p[1]))) return false;
  uint32_t n=0;
  do { unsigned d=(unsigned)(*p++-'0'); if(n>(UINT32_MAX-d)/10) return false; n=n*10+d; } while(digit(*p));
  result=n; return true;
}
inline bool parseVersion(const char* s, Version& v, bool allowDev) {
  const char* p=s; v={};
  if(!decimal(p,v.major)||*p++!='.'||!decimal(p,v.minor)||*p++!='.'||!decimal(p,v.patch)) return false;
  if(*p=='\0') return true;
  if(allowDev && strcmp(p,"-dev")==0) { v.dev=true; return true; }
  return false;
}
inline bool newer(const char* candidate,const char* current) {
  Version a,b;
  if(!parseVersion(candidate,a,false)||!parseVersion(current,b,true)) return false;
  if(a.major!=b.major) return a.major>b.major;
  if(a.minor!=b.minor) return a.minor>b.minor;
  if(a.patch!=b.patch) return a.patch>b.patch;
  return b.dev;
}
inline int hex(char c) {
  if(digit(c)) return c-'0';
  if(c>='a'&&c<='f') return c-'a'+10;
  return -1;
}
inline bool decodeHex(const char* text,size_t len,uint8_t* out,size_t capacity) {
  if(len%2 || len/2>capacity) return false;
  for(size_t i=0;i<len;i+=2) {
    int a=hex(text[i]), b=hex(text[i+1]); if(a<0||b<0) return false;
    out[i/2]=(uint8_t)((a<<4)|b);
  }
  return true;
}
inline bool safePath(const char* path) {
  if(path[0]!='/' || !path[1]) return false;
  const char* start=path+1;
  for(const char* p=start;;++p) {
    char c=*p;
    if(c=='/'||!c) {
      size_t n=(size_t)(p-start);
      if(n==0 || (n==1&&start[0]=='.') || (n==2&&start[0]=='.'&&start[1]=='.')) return false;
      if(!c) return true;
      start=p+1;
    } else if(!alnum(c)&&c!='-'&&c!='_'&&c!='.') return false;
  }
}
inline bool contentAddressedPath(const char* path,const char* hash) {
  if(!safePath(path)) return false;
  const char* name=strrchr(path,'/')+1;
  return strlen(name)==68 && strncmp(name,hash,64)==0 && strcmp(name+64,".bin")==0;
}
inline bool takeLine(const char*& p,const char* end,const char* prefix,char* out,size_t cap) {
  size_t prefixLen=strlen(prefix);
  if((size_t)(end-p)<prefixLen || memcmp(p,prefix,prefixLen)) return false;
  p+=prefixLen; const char* nl=(const char*)memchr(p,'\n',(size_t)(end-p));
  if(!nl) return false;
  size_t n=(size_t)(nl-p); if(!n||n>=cap) return false;
  for(size_t i=0;i<n;++i) if((unsigned char)p[i]<0x21 || (unsigned char)p[i]>0x7e) return false;
  memcpy(out,p,n); out[n]='\0'; p=nl+1; return true;
}
inline bool parse(const char* bytes,size_t size,const char* model,const char* channel,Manifest& m) {
  m={}; if(!bytes || size<100 || size>2048) return false;
  const char* p=bytes; const char* end=bytes+size;
  const char header[]="ESP32-PRINT-OTA-V1\n";
  if(size<sizeof(header)-1||memcmp(p,header,sizeof(header)-1)) return false;
  p+=sizeof(header)-1;
  char temp[160];
  if(!takeLine(p,end,"model=",temp,sizeof(temp))||strcmp(temp,model)) return false;
  if(!takeLine(p,end,"channel=",temp,sizeof(temp))||strcmp(temp,channel)) return false;
  Version v;
  if(!takeLine(p,end,"version=",m.version,sizeof(m.version))||!parseVersion(m.version,v,false)) return false;
  if(!takeLine(p,end,"size=",temp,sizeof(temp))) return false;
  const char* num=temp;
  if(!decimal(num,m.size)||*num||m.size<4096) return false;
  if(!takeLine(p,end,"sha256=",m.shaHex,sizeof(m.shaHex))||strlen(m.shaHex)!=64||
     !decodeHex(m.shaHex,64,m.sha256,sizeof(m.sha256))) return false;
  if(!takeLine(p,end,"path=",m.path,sizeof(m.path))||!contentAddressedPath(m.path,m.shaHex)) return false;
  m.signedLen=(size_t)(p-bytes);
  char sig[161];
  if(!takeLine(p,end,"signature=",sig,sizeof(sig))||p!=end) return false;
  size_t n=strlen(sig);
  if(n<16||n>144||!decodeHex(sig,n,m.signature,sizeof(m.signature))) return false;
  m.signatureLen=n/2;
  return true;
}
} // namespace OtaPolicy
#endif
