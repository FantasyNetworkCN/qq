import subprocess,struct,re
mod='/tmp/qq-3.2.36/opt/QQ/resources/app/wrapper.node'
pages=set(int(l,16)&~0xfff for l in open('/tmp/sec_pages.txt'))
out=subprocess.check_output(['readelf','-rW',mod],text=True,errors='ignore')
ents=[]
for line in out.splitlines():
    p=line.split()
    if len(p)<3: continue
    try: off=int(p[0],16)
    except: continue
    if (off & ~0xfff) not in pages: continue
    typ=p[2]
    # symbol name: token after symbol value, before '+'
    sym=''
    m=re.search(r'\sR_X86_64_\S+\s+([0-9a-f]+)\s+(\S+)',line)
    sym=''; sval=0
    if m:
        sval=int(m.group(1),16); sym=m.group(2)
        if sym=='+': sym=''
    m2=re.search(r'\+\s*([0-9a-f]+)\s*$',line)
    add=int(m2.group(1),16) if m2 else 0
    if typ=='R_X86_64_RELATIVE': ents.append((off,0,add,0,0,''))
    elif typ in ('R_X86_64_64',): ents.append((off,1,add,sval,1 if sval else 0,sym.split('@')[0]))
    elif typ in ('R_X86_64_GLOB_DAT','R_X86_64_JUMP_SLOT'): ents.append((off,1,0,sval,1 if sval else 0,sym.split('@')[0]))
    elif typ=='R_X86_64_DTPMOD64': ents.append((off,2,0,sval,0,sym.split('@')[0]))
    elif typ=='R_X86_64_DTPOFF64': ents.append((off,3,0,sval,0,sym.split('@')[0]))
    else: print('skip',typ); continue
print('entries',len(ents))
with open('/tmp/sec_reloc.bin','wb') as f:
    f.write(struct.pack('<I',len(ents)))
    for off,t,a,v,df,s in ents:
        name=s.encode()
        f.write(struct.pack('<QBQQBH',off,t,a,v,df,len(name))); f.write(name)
import os
print('size',os.path.getsize('/tmp/sec_reloc.bin'))
