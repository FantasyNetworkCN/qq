#include <dlfcn.h>
#include <link.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
extern "C" void qq_magic_napi_register(void *) {}
static void nlog(int,const char*,...){}
static char* nget(const char*){return nullptr;}
static void nset(const char*,const char*){}
static void* load(const char* p,int vis){ void* h=dlopen(p,RTLD_LAZY|RTLD_NODELETE|vis); if(!h){fprintf(stderr,"dlopen %s: %s\n",p,dlerror()); exit(1);} return h; }
int main(){
  for(const char* l:{"libgnutls.so.30","libglib-2.0.so.0","libgobject-2.0.so.0","libgio-2.0.so.0","libuv.so.1","libnss3.so","libnspr4.so"}) load(l,RTLD_GLOBAL);
  void* m=load("/tmp/qq-3.2.36/opt/QQ/resources/app/wrapper.node",RTLD_LOCAL);
  link_map* lm=nullptr; dlinfo(m,RTLD_DI_LINKMAP,&lm); auto base=lm->l_addr;
  using Init=void(*)(decltype(&nlog),decltype(&nget),decltype(&nset));
  reinterpret_cast<Init>(base+0x691d00b)(nlog,nget,nset);
  const char* cfg[]={"","linux","","123456","aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};
  reinterpret_cast<void(*)(const char**)>(base+0x691d691)(cfg);
  std::string seq("1"), payload(32,'\0');
  alignas(16) unsigned char ctx[160]{}; ctx[8]=1;
  std::string out;
  using F=void(*)(std::string*,void*,std::string*,std::string*);
  reinterpret_cast<F>(base+0x690e739)(&out,ctx,&seq,&payload);
  printf("len=%zu ",out.size()); for(unsigned char c: out) printf("%02x",c); printf("\n");
}
