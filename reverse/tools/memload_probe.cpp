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
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
static pthread_t g_main; static unsigned char* g_base;
static void onsegv(int, siginfo_t* si, void* uc_){ { ucontext_t* uc=(ucontext_t*)uc_; unsigned long rip=uc->uc_mcontext.gregs[REG_RIP], rsp=uc->uc_mcontext.gregs[REG_RSP]; unsigned long ra=*(unsigned long*)rsp; char b[160]; int n=snprintf(b,160,"SEGV addr=%p main=%d rip=%lx off=%lx ra=%lx raoff=%lx\n",si->si_addr,pthread_equal(pthread_self(),g_main),rip,g_base?rip-(unsigned long)g_base:0,ra,g_base?ra-(unsigned long)g_base:0); write(2,b,n); } if(si->si_addr==nullptr && !pthread_equal(pthread_self(),g_main)) syscall(SYS_exit,0); _exit(4); }
static void* null_thread(void*){ return nullptr; }
extern "C" int pthread_create(pthread_t*t,const pthread_attr_t*a,void*(*fn)(void*),void*x){
  using F=int(*)(pthread_t*,const pthread_attr_t*,void*(*)(void*),void*);
  static F real=nullptr; if(!real) real=(F)dlsym(RTLD_NEXT,"pthread_create");
  if(!fn) fn=null_thread; return real(t,a,fn,x);
}
extern "C" void* OPENSSL_memory_alloc(size_t n){return malloc(n);}
extern "C" void OPENSSL_memory_free(void*p){free(p);}
extern "C" size_t OPENSSL_memory_get_size(void*p){return malloc_usable_size(p);}
extern "C" void sdallocx(void*p,size_t,int){free(p);}
extern "C" void* mallocx(size_t n,int){return malloc(n);}
extern "C" size_t nallocx(size_t n,int){return n;}
extern "C" void __gcov_flush(){}
extern "C" void __gcov_dump(){}
extern "C" void __gcov_reset(){}
extern "C" void qq_magic_napi_register(void*){}
static void nl(int,const char*,...){}
static char* ng(const char*){return nullptr;}
static void ns(const char*,const char*){}
static void* load(const char*p){void*h=dlopen(p,RTLD_LAZY|RTLD_GLOBAL|RTLD_NODELETE);if(!h){fprintf(stderr,"%s: %s\n",p,dlerror());exit(1);}return h;}
struct Ent{uint64_t off;uint8_t type;uint64_t add,val;uint8_t df;std::string name;};
static std::vector<unsigned char> readf(const char*p){std::ifstream f(p,std::ios::binary);return {std::istreambuf_iterator<char>(f),{}};}
static unsigned tls_modid=0;
static unsigned char* tramp=nullptr; static size_t tu=0; static char* tnames[1024]; static int tn=0;
extern "C" void missing_stub(){ fprintf(stderr,"MISSING %s\n", tn?tnames[tn-1]:"?"); }
static void* mk(const std::string& name){ if(!tramp) tramp=(unsigned char*)mmap(nullptr,1<<20,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_PRIVATE|MAP_ANONYMOUS,-1,0); tnames[tn]=strdup(name.c_str()); unsigned char* t=tramp+tu; tu+=32; t[0]=0x48;t[1]=0xB8; memcpy(t+2,&tnames[tn],8); t[10]=0x48;t[11]=0xB8; void* st=(void*)&missing_stub; memcpy(t+12,&st,8); t[20]=0xFF;t[21]=0xE0; tn++; return t; }
static int phcb(dl_phdr_info*i,size_t,void*){ if(i->dlpi_name && strstr(i->dlpi_name,"libstdc++.so")) tls_modid=i->dlpi_tls_modid; return 0; }
int main(){ g_main=pthread_self();
  for(auto l:{"libgnutls.so.30","libglib-2.0.so.0","libgobject-2.0.so.0","libgio-2.0.so.0","libuv.so.1","libnss3.so","libnspr4.so"}) load(l);
  load("/tmp/qq-3.2.36/opt/QQ/resources/app/sharp-lib/libvips-cpp.so.42");
  for(const char* e:{"/tmp/qq-3.2.36/opt/QQ/resources/app/libcrbase.so","/tmp/qq-3.2.36/opt/QQ/resources/app/libbugly.so"}) dlopen(e,RTLD_LAZY|RTLD_GLOBAL|RTLD_NODELETE);
  for(auto l:{"libX11.so.6","libX11-xcb.so.1","libXext.so.6","libuuid.so.1","libz.so.1"}) dlopen(l,RTLD_LAZY|RTLD_GLOBAL|RTLD_NODELETE);
  dl_iterate_phdr(phcb,nullptr);
  auto file=readf("/tmp/qq-3.2.36/opt/QQ/resources/app/wrapper.node");
  auto rel=readf("/tmp/sec_reloc.bin");
  const uint64_t SPAN=0x92a0000;
  unsigned char* base=(unsigned char*)mmap(nullptr,SPAN+0x1000,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,-1,0);
  if(base==MAP_FAILED){perror("mmap");return 1;}
  g_base=base; fprintf(stderr,"base=%p\n",base);
  struct Seg{uint64_t v,o,f,m;int prot;};
  Seg segs[]={{0,0,0x29e290c,0x29e290c,PROT_READ},{0x29e3940,0x29e2940,0x651a0c0,0x651a0c0,PROT_READ|PROT_EXEC},{0x8efea00,0x8efca00,0x344038,0x344038,PROT_READ},{0x9243a40,0x9240a40,0xcad0,0x57828,PROT_READ|PROT_WRITE}};
  for(auto&s:segs){ size_t n=s.f; memcpy(base+s.v,file.data()+s.o,n); memset(base+s.v+n,0,s.m-n); }
  uint32_t rc; memcpy(&rc,rel.data(),4); size_t rp=4;
  for(uint32_t i=0;i<rc;i++){ uint64_t off; uint8_t t; uint64_t add,val; uint8_t df; uint16_t nl; memcpy(&off,rel.data()+rp,8); memcpy(&t,rel.data()+rp+8,1); memcpy(&add,rel.data()+rp+9,8); memcpy(&val,rel.data()+rp+17,8); memcpy(&df,rel.data()+rp+25,1); memcpy(&nl,rel.data()+rp+26,2); rp+=28; std::string name((const char*)rel.data()+rp,nl); rp+=nl;
    uint64_t* slot=(uint64_t*)(base+off); void* s=nullptr; if(name=="pthread_create") s=(void*)&pthread_create; else if(!name.empty()) s=dlsym(RTLD_DEFAULT,name.c_str());
    if(t==0) *slot=(uint64_t)(base+add);
    else if(t==1){ if(df) *slot=(uint64_t)(base+val+add); else *slot=(uint64_t)s+add; }
    else if(t==2) *slot=tls_modid;
    else if(t==3){ uint64_t off; if(name.find("__once_callable")!=std::string::npos) off=0x18; else if(name.find("__once_call")!=std::string::npos) off=0x10; else off=(uint64_t)((unsigned char*)s-(unsigned char*)__builtin_thread_pointer()); *slot=off; }
  }
  for(auto&s:segs){ uintptr_t a=(uintptr_t)(base+s.v)&~(uintptr_t)0xfff; size_t len=(s.m+((uintptr_t)(base+s.v)&0xfff)+0xfff)&~(size_t)0xfff; if(mprotect((void*)a,len,s.prot)!=0) perror("mprotect"); }
  // constructors
  fprintf(stderr,"ctors\n");
  reinterpret_cast<void(*)(void)>(base+0x8efa400)();
  uint64_t* ia=(uint64_t*)(base+0x8efea50); size_t n=2120/8;
  for(size_t i=0;i<n;i++){ auto f=(void(*)(void))ia[i]; if(f){ fprintf(stderr,"CTOR %zu off=%lx\n",i,(unsigned long)(ia[i]-(uint64_t)base)); f(); } }
  fprintf(stderr,"ctors done\n");
  { struct sigaction sa{}; sa.sa_sigaction=onsegv; sa.sa_flags=SA_SIGINFO; sigaction(SIGSEGV,&sa,nullptr); }
  fprintf(stderr,"init\n"); reinterpret_cast<void(*)(decltype(&nl),decltype(&ng),decltype(&ns))>(base+0x691d00b)(nl,ng,ns); fprintf(stderr,"init done\n");
  const char* cfg[]={"","linux","","123456","aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};
  fprintf(stderr,"conf\n"); reinterpret_cast<void(*)(const char**)>(base+0x691d691)(cfg); fprintf(stderr,"conf done\n");
  std::string seq("1"), pay(32,'\0'), out; unsigned char ctx[160]{}; ctx[8]=1;
  fprintf(stderr,"sign\n"); reinterpret_cast<void(*)(std::string*,void*,std::string*,std::string*)>(base+0x690e739)(&out,ctx,&seq,&pay); fprintf(stderr,"sign done\n");
  printf("BLOB len=%zu ",out.size()); for(unsigned char c:out)printf("%02x",c); printf("\n");
  void* hm=dlopen("/tmp/qq-3.2.36/opt/QQ/resources/app/wrapper.node",RTLD_LAZY|RTLD_LOCAL|RTLD_NODELETE);
  if(!hm){fprintf(stderr,"native dlopen %s\n",dlerror());return 1;}
  link_map* lm2=nullptr; dlinfo(hm,RTLD_DI_LINKMAP,&lm2); auto nb=(unsigned char*)lm2->l_addr;
  reinterpret_cast<void(*)(decltype(&nl),decltype(&ng),decltype(&ns))>(nb+0x691d00b)(nl,ng,ns);
  reinterpret_cast<void(*)(const char**)>(nb+0x691d691)(cfg);
  std::string seq2("1"), pay2(32,'\0'), out2; unsigned char ctx2[160]{}; ctx2[8]=1;
  reinterpret_cast<void(*)(std::string*,void*,std::string*,std::string*)>(nb+0x690e739)(&out2,ctx2,&seq2,&pay2);
  printf("NATV len=%zu ",out2.size()); for(unsigned char c:out2)printf("%02x",c); printf("\n");
}
