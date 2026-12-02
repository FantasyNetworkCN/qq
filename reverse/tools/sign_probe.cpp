#include "qqsign.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
int main(){
  const char *m=getenv("SM"), *c=getenv("SC"); std::uint64_t u=strtoull(getenv("SU")?getenv("SU"):"123456",0,10);
  std::uint32_t q=strtoul(getenv("SQ")?getenv("SQ"):"1",0,10); int n=atoi(getenv("SN")?getenv("SN"):"32"); int b=atoi(getenv("SB")?getenv("SB"):"0");
  auto s=qq::security::signRequest(m?m:std::string(32,'a').c_str(),u,c?c:"wtlogin.trans_emp",q,std::vector<std::uint8_t>(n,b));
  std::printf("%zu ",s.sign.size()); for(auto x:s.sign) std::printf("%02x",x); std::printf("\n");
}
