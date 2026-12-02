#include <dlfcn.h>
#include <link.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
extern "C" void qq_magic_napi_register(void *) {}
static void nlog(int,const char*,...){}
static char* nget(const char*){return nullptr;}
static void nset(const char*,const char*){}
static void* load(const char* p,int vis){ void* h=dlopen(p,RTLD_LAZY|RTLD_NODELETE|vis); if(!h){fprintf(stderr,"dlopen %s: %s\n",p,dlerror()); exit(1);} return h; }
static std::map<unsigned long,int> pages;
static std::set<unsigned long> touched;
static std::mutex mu;
static void segv(int, siginfo_t* si, void*){
  unsigned long a=(unsigned long)si->si_addr & ~0xfffUL;
  std::lock_guard<std::mutex> lk(mu);
  auto it=pages.find(a);
  if(it==pages.end()){ _exit(3); }
  mprotect((void*)a,4096,it->second);
  touched.insert(a);
}
static unsigned long g_base=0, g_end=0;
static void addline(const std::string& l){
  unsigned long s,e; char perms[8];
  if(sscanf(l.c_str(),"%lx-%lx %7s",&s,&e,perms)!=3) return;
  if(s < g_base || s >= g_end) return;
  int prot=0; if(perms[0]=='r')prot|=PROT_READ; if(perms[1]=='w')prot|=PROT_WRITE; if(perms[2]=='x')prot|=PROT_EXEC;
  for(unsigned long p=s;p<e;p+=4096) pages[p]=prot;
}
static void trapStart(){
  std::ifstream f("/proc/self/maps"); std::string line; pages.clear(); while(std::getline(f,line)) addline(line);
  struct sigaction sa{}; sa.sa_sigaction=segv; sa.sa_flags=SA_SIGINFO; sigaction(SIGSEGV,&sa,nullptr);
  for(auto& kv: pages) mprotect((void*)kv.first,4096,PROT_NONE);
}
static void trapEnd(){
  for(auto& kv: pages) mprotect((void*)kv.first,4096,kv.second);
}
int main(){
  for(const char* l:{"libgnutls.so.30","libglib-2.0.so.0","libgobject-2.0.so.0","libgio-2.0.so.0","libuv.so.1","libnss3.so","libnspr4.so"}) load(l,RTLD_GLOBAL);
  void* m=load("/tmp/qq-3.2.36/opt/QQ/resources/app/wrapper.node",RTLD_LOCAL);
  link_map* lm=nullptr; dlinfo(m,RTLD_DI_LINKMAP,&lm); auto base=lm->l_addr; g_base=base; g_end=base+0x9260000;
  using Init=void(*)(decltype(&nlog),decltype(&nget),decltype(&nset));
  // collect current mappings and snapshot writable pages pre-configure
  { std::ifstream f("/proc/self/maps"); std::string line; pages.clear(); while(std::getline(f,line)) addline(line); }
  std::map<unsigned long,std::vector<unsigned char>> snap;
  for(auto& kv: pages) if(kv.second & PROT_WRITE) snap[kv.first]=std::vector<unsigned char>((unsigned char*)kv.first,(unsigned char*)kv.first+4096);
  touched.clear(); trapStart();
  reinterpret_cast<Init>(base+0x691d00b)(nlog,nget,nset);
  trapEnd();
  std::set<unsigned long> u0=touched;
  const char* cfg[]={"","linux","","123456","aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};
  // measure configure pages
  trapStart();
  auto touchCfg=[&]{ reinterpret_cast<void(*)(const char**)>(base+0x691d691)(cfg); };
  touchCfg(); trapEnd();
  std::set<unsigned long> u=u0; u.insert(touched.begin(),touched.end());
  // measure sign pages across inputs
  for(int n: {1,2,16,32,33,64}) {
    std::string seq("1"), payload(n,'\0'), out; alignas(16) unsigned char ctx[160]{}; ctx[8]=1;
    trapStart();
    using F=void(*)(std::string*,void*,std::string*,std::string*);
    reinterpret_cast<F>(base+0x690e739)(&out,ctx,&seq,&payload);
    trapEnd();
    u.insert(touched.begin(),touched.end());
  }
  // include all writable pages and the module-local allocator/stub pages
  for(auto& kv: pages) if(kv.second & PROT_WRITE) u.insert(kv.first);
  for(unsigned long off=0x29e3000; off<0x29e6000; off+=4096) { unsigned long a=base+off; if(pages.count(a)) u.insert(a); else { pages[a]=PROT_READ|PROT_EXEC; u.insert(a);} }
  printf("base=%lx touched=%zu bytes=%zu\n",(unsigned long)base,u.size(),u.size()*4096);
  // write blob: u32 count, then per page: u64 off, u32 prot, u32 len, bytes
  FILE* f=fopen("/tmp/sec_blob.bin","wb"); unsigned cnt=u.size(); fwrite(&cnt,4,1,f);
  for(auto p:u){ unsigned long off=p-base; int prot=pages[p]; unsigned len=4096; fwrite(&off,8,1,f); fwrite(&prot,4,1,f); fwrite(&len,4,1,f); auto it=snap.find(p); if(it!=snap.end()) fwrite(it->second.data(),1,len,f); else fwrite((void*)p,1,len,f); }
  fclose(f);
  // page offset list for reloc filtering
  f=fopen("/tmp/sec_pages.txt","w"); for(auto p:u) fprintf(f,"%lx\n",p-base); fclose(f);
  return 0;
}
