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
#include <set>
#include <string>
#include <vector>
extern "C" void qq_magic_napi_register(void *) {}
static void nlog(int,const char*,...){}
static char* nget(const char*){return nullptr;}
static void nset(const char*,const char*){}
static void* load(const char* p,int vis){ void* h=dlopen(p,RTLD_LAZY|RTLD_NODELETE|vis); if(!h){fprintf(stderr,"dlopen %s: %s\n",p,dlerror()); exit(1);} return h; }
static std::map<unsigned long,int> pages; // page -> prot
static std::set<unsigned long> touched;
static void segv(int, siginfo_t* si, void*){
  unsigned long a=(unsigned long)si->si_addr & ~0xfffUL;
  auto it=pages.find(a);
  if(it==pages.end()){ _exit(3); }
  mprotect((void*)a,4096,it->second);
  touched.insert(a);
}
static void addline(const std::string& l){
  unsigned long s,e; char perms[8];
  if(sscanf(l.c_str(),"%lx-%lx %7s",&s,&e,perms)!=3) return;
  if(l.find("wrapper.node")==std::string::npos) return;
  int prot=0; if(perms[0]=='r')prot|=PROT_READ; if(perms[1]=='w')prot|=PROT_WRITE; if(perms[2]=='x')prot|=PROT_EXEC;
  for(unsigned long p=s;p<e;p+=4096) pages[p]=prot;
}
int main(){
  for(const char* l:{"libgnutls.so.30","libglib-2.0.so.0","libgobject-2.0.so.0","libgio-2.0.so.0","libuv.so.1","libnss3.so","libnspr4.so"}) load(l,RTLD_GLOBAL);
  void* m=load("/tmp/qq-3.2.36/opt/QQ/resources/app/wrapper.node",RTLD_LOCAL);
  link_map* lm=nullptr; dlinfo(m,RTLD_DI_LINKMAP,&lm); auto base=lm->l_addr;
  using Init=void(*)(decltype(&nlog),decltype(&nget),decltype(&nset));
  reinterpret_cast<Init>(base+0x691d00b)(nlog,nget,nset);
  const char* cfg[]={"","linux","","123456","aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};
  reinterpret_cast<void(*)(const char**)>(base+0x691d691)(cfg);
  std::string seq("1"), payload(32,'\0'); std::string out;
  alignas(16) unsigned char ctx[160]{}; ctx[8]=1;
  // read maps
  std::ifstream f("/proc/self/maps"); std::string line; while(std::getline(f,line)) addline(line);
  struct sigaction sa{}; sa.sa_sigaction=segv; sa.sa_flags=SA_SIGINFO; sigaction(SIGSEGV,&sa,nullptr);
  for(auto& kv: pages) mprotect((void*)kv.first,4096,PROT_NONE);
  using F=void(*)(std::string*,void*,std::string*,std::string*);
  reinterpret_cast<F>(base+0x690e739)(&out,ctx,&seq,&payload);
  // restore
  for(auto& kv: pages) mprotect((void*)kv.first,4096,kv.second);
  printf("sign %zu ",out.size()); for(unsigned char c:out) printf("%02x",c); printf("\n");
  printf("pages total=%zu touched=%zu bytes=%zu\n",pages.size(),touched.size(),touched.size()*4096);
  unsigned long runStart=0,prev=0; int run=0;
  for(auto p:touched){ if(run && p==prev+4096){prev=p;continue;} if(run) printf("range %lx-%lx\n",runStart,prev+4096); runStart=p;prev=p;run=1; }
  if(run) printf("range %lx-%lx\n",runStart,prev+4096);
}
