#include "../ota_manifest_policy.h"
#include <assert.h>
#include <string>
#include <iostream>
using namespace OtaPolicy;
int main() {
  auto hash=std::string(64,'a'),sig=std::string(140,'b');
  auto base=std::string("ESP32-PRINT-OTA-V1\nmodel=esp32s3-usb-printserver-ota4m\nchannel=stable\nversion=2.10.0\nsize=1234567\nsha256=")+hash+
    "\npath=/printserver/releases/2.10.0/"+hash+".bin\nsignature="+sig+"\n";
  Manifest m;
  auto parseText=[&](const std::string& s){return parse(s.data(),s.size(),"esp32s3-usb-printserver-ota4m","stable",m);};
  assert(parseText(base));
  assert(m.size==1234567 && m.signatureLen==70 && m.sha256[0]==0xaa);
  assert(m.signedLen==base.find("signature="));
  assert(newer("2.10.0","2.10.0-dev"));
  assert(newer("2.10.0","2.9.99"));
  assert(!newer("2.10.0","2.10.0"));
  assert(!newer("2.9.9","2.10.0-dev"));
  assert(!newer("2.11.0-dev","2.10.0-dev"));
  assert(!newer("4294967296.0.0","2.10.0"));
  auto fail=[&](std::string from,std::string to){
    std::string s=base; auto pos=s.find(from); assert(pos!=std::string::npos);
    s.replace(pos,from.size(),to); assert(!parseText(s));
  };
  fail("model=esp32s3-usb-printserver-ota4m","model=another-model");
  fail("channel=stable","channel=beta");
  fail("version=2.10.0","version=2.10.0-dev");
  fail("version=2.10.0","version=02.10.0");
  fail("size=1234567","size=4294967296");
  fail("size=1234567","size=0");
  fail("path=/printserver","path=//evil.example");
  fail("path=/printserver","path=/../printserver");
  fail("path=/printserver","path=/%2e%2e/printserver");
  fail("path=/printserver","path=https://evil.example");
  fail("sha256="+hash,"sha256="+std::string(64,'A'));
  fail(hash+".bin",std::string(64,'c')+".bin");
  fail("signature="+sig,"signature=aaa");
  fail("channel=stable\n","channel=stable\nchannel=stable\n");
  assert(!parseText(base+"\n"));
  assert(!parseText(base.substr(0,base.size()-1)));
  assert(!parseText(std::string(2049,'A')));
  std::cout<<"OTA manifest policy: all tests passed\n";
}
