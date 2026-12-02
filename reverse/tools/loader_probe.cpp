#include <dlfcn.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>
#include <cstdint>
extern "C" void qq_magic_napi_register(void*){}
static void nl(int,const char*,...){}
static char* ng(const char*){return nullptr;}
static void ns(const char*,const char*){}
static void* load(const char*p,int v){void*h=dlopen(p,RTLD_LAZY|RTLD_GLOBAL|RTLD_NODELETE);if(!h){fprintf(stderr,"%s: %s\n",p,dlerror());exit(1);}return h;}
struct Ent{uint64_t off;uint8_t type;uint64_t add;std::string name;};
static std::vector<unsigned char> readf(const char*p){std::ifstream f(p,std::ios::binary);return {std::istreambuf_iterator<char>(f),{}};}
static unsigned tls_modid=0;
static unsigned char* tramp=nullptr; static size_t tramp_used=0;
extern "C" void missing_stub(){ fprintf(stderr,"MISSING CALL\n"); }
static void* make_tramp(const std::string& name){
  static char* names[512]; static int n=0;
  if(!tramp) tramp=(unsigned char*)mmap(nullptr,65536,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  names[n]=strdup(name.c_str());
  unsigned char* t=tramp+tramp_used; tramp_used+=32;
  t[0]=0x48; t[1]=0xB8; memcpy(t+2,&names[n],8); t[10]=0xE9;
  int32_t rel=(int32_t)((unsigned char*)&missing_stub-(t+15)); memcpy(t+11,&rel,4);
  n++; return t;
}
static int phdr_cb(dl_phdr_info* i,size_t,void*){ if(i->dlpi_name && strstr(i->dlpi_name,"libstdc++.so")) tls_modid=i->dlpi_tls_modid; return 0; }
int main(int argc,char**argv){
  for(auto l:{"libgnutls.so.30","libglib-2.0.so.0","libgobject-2.0.so.0","libgio-2.0.so.0","libuv.so.1","libnss3.so","libnspr4.so"}) load(l,RTLD_GLOBAL);
  load("/tmp/qq-3.2.36/opt/QQ/resources/app/sharp-lib/libvips-cpp.so.42",RTLD_GLOBAL);
  for(const char* extra:{"/tmp/qq-3.2.36/opt/QQ/resources/app/libcrbase.so","/tmp/qq-3.2.36/opt/QQ/resources/app/libbugly.so"}) { if(!dlopen(extra,RTLD_LAZY|RTLD_GLOBAL|RTLD_NODELETE)) fprintf(stderr,"opt %s\n",extra); }
  for(auto l:{"libX11.so.6","libX11-xcb.so.1","libXext.so.6","libuuid.so.1","libz.so.1"}) { if(!dlopen(l,RTLD_LAZY|RTLD_GLOBAL|RTLD_NODELETE)) fprintf(stderr,"opt %s\n",l); }
  dl_iterate_phdr(phdr_cb,nullptr);
  fprintf(stderr,"tls_modid=%u\n",tls_modid);
  auto blob=readf("/tmp/sec_blob.bin"); auto rel=readf("/tmp/sec_reloc.bin");
  uint32_t cnt; memcpy(&cnt,blob.data(),4); size_t pos=4; uint64_t maxend=0;
  struct Page{uint64_t off;uint32_t prot,len;const unsigned char* data;}; std::vector<Page> pages;
  for(uint32_t i=0;i<cnt;i++){ uint64_t off; uint32_t prot,len; memcpy(&off,blob.data()+pos,8); memcpy(&prot,blob.data()+pos+8,4); memcpy(&len,blob.data()+pos+12,4); pos+=16; pages.push_back({off,prot,len,blob.data()+pos}); pos+=len; if(off+len>maxend)maxend=off+len; }
  unsigned char* base=(unsigned char*)mmap(nullptr,maxend+0x1000,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,-1,0);
  if(base==MAP_FAILED){perror("mmap");return 1;}
  for(auto&p:pages){ memcpy(base+p.off,p.data,p.len); }
  uint32_t rc; memcpy(&rc,rel.data(),4); size_t rp=4; int bad=0;
  for(uint32_t i=0;i<rc;i++){ uint64_t off; uint8_t t; uint64_t add,val; uint8_t df; uint16_t nl2; memcpy(&off,rel.data()+rp,8); memcpy(&t,rel.data()+rp+8,1); memcpy(&add,rel.data()+rp+9,8); memcpy(&val,rel.data()+rp+17,8); memcpy(&df,rel.data()+rp+25,1); memcpy(&nl2,rel.data()+rp+26,2); rp+=28; std::string name((const char*)rel.data()+rp,nl2); rp+=nl2;
    uint64_t* slot=(uint64_t*)(base+off); void* s=nullptr; if(!name.empty()){ s=dlsym(RTLD_DEFAULT,name.c_str()); }
    if(t==0) *slot=(uint64_t)(base+add);
    else if(t==1){ if(df) *slot=(uint64_t)(base+val+add); else { if(!s && !name.empty()){ s=make_tramp(name); } *slot=(uint64_t)s+add; } }
    else if(t==2){ *slot=tls_modid; fprintf(stderr,"TLSMOD %s modid=%u\n",name.c_str(),tls_modid); }
    else if(t==3){ *slot=(uint64_t)((unsigned char*)s-(unsigned char*)__builtin_thread_pointer()); fprintf(stderr,"TLSOFF %s sym=%p off=%lx\n",name.c_str(),s,(unsigned long)*slot); }
  }
  for(auto&p:pages) mprotect(base+p.off,p.len,p.prot);
  fprintf(stderr,"base=%p\n",base);
  auto init=reinterpret_cast<void(*)(decltype(&nl),decltype(&ng),decltype(&ns))>(base+0x691d00b);
  fprintf(stderr,"init\n"); init(nl,ng,ns); fprintf(stderr,"init done\n");
  const char* cfg[]={"","linux","","123456","aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};
  fprintf(stderr,"conf\n"); reinterpret_cast<void(*)(const char**)>(base+0x691d691)(cfg); fprintf(stderr,"conf done\n");
  std::string seq("1"), pay(32,'\0'), out; unsigned char ctx[160]{}; ctx[8]=1;
  fprintf(stderr,"sign\n"); reinterpret_cast<void(*)(std::string*,void*,std::string*,std::string*)>(base+0x690e739)(&out,ctx,&seq,&pay); fprintf(stderr,"sign done\n");
  printf("len=%zu bad=%d ",out.size(),bad); for(unsigned char c:out)printf("%02x",c); printf("\n");
}
