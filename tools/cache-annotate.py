# cann.py DIS START [END]: disassembly with what adrp+add / adrp+ldr point at (strings, CFStrings, constants) from the shared cache
import sys,re,mmap,struct,glob,bisect
M=[]
for f in sorted(glob.glob('/home/phoenix/dsc/dyld_shared_cache_arm64*')):
    if 'symbols' in f or 'linkedit' in f: continue
    h=open(f,'rb'); m=mmap.mmap(h.fileno(),0,access=mmap.ACCESS_READ)
    if m[:4]!=b'dyld': continue
    o,c=struct.unpack_from('<II',m,0x10)
    for i in range(c):
        a,s,fo=struct.unpack_from('<QQQ',m,o+32*i); M.append((a,s,fo,m))
M.sort(key=lambda x:x[0]); K=[x[0] for x in M]
def at(a,n):
    i=bisect.bisect(K,a)-1
    if i<0: return None
    b,s,fo,m=M[i]
    return m[fo+a-b:fo+a-b+n] if a<b+s else None
P=lambda a:(lambda d: struct.unpack('<Q',d)[0]&0x7ffffffff if d and len(d)==8 else 0)(at(a,8))
def cstr(a):
    d=at(a,90)
    if not d: return None
    d=d.split(b'\0')[0]
    return d.decode() if len(d)>1 and all(32<=c<127 or c in(9,10) for c in d) else None
def what(a):
    for lvl in range(3):
        s=cstr(a)
        if s and len(s)>2: return '"%s"'%s
        c=P(a+16)
        s=cstr(c) if c>0x180000000 else None
        if s: return '@"%s"'%s
        a=P(a)
        if a<0x180000000: return None
f,st=sys.argv[1],int(sys.argv[2],16); en=int(sys.argv[3],16) if len(sys.argv)>3 else st+0x4000
reg={}
for l in open(f,errors='ignore'):
    p=l.split('\t')
    mm=re.match(r'\s*([0-9a-f]+):',p[0])
    if not mm:
        if l.startswith('0000') and st<=int(l[:16],16)<en: print(l.rstrip()[:150])
        continue
    a=int(mm[1],16)
    if a<st: continue
    if a>=en: break
    op=p[1].strip() if len(p)>1 else ''; ar='\t'.join(p[2:]).strip(); note=''
    if len(p)==2 and ' ' in op: op,ar=op.split(None,1)
    r=re.match(r'(x\d+), (0x[0-9a-f]+)',ar)
    if op=='adrp' and r: reg[r[1]]=int(r[2],16)
    r=re.match(r'(x\d+), (x\d+), #(0x[0-9a-f]+)',ar)
    if op=='add' and r and r[2] in reg: v=reg[r[2]]+int(r[3],16); note=what(v) or hex(v); 
    if op=='add' and r and r[2] in reg: reg[r[1]]=reg[r[2]]+int(r[3],16)
    r=re.match(r'(x\d+), \[(x\d+)(?:, #(0x[0-9a-f]+))?\]',ar)
    if op=='ldr' and r and r[2] in reg:
        v=P(reg[r[2]]+int(r[3] or '0',16)); note=(what(v) if v>0x180000000 else None) or hex(v); reg.pop(r[1],None)
        if v>0x180000000: reg[r[1]]=v
    ar=re.sub(r'<_xpc_string_get[^>]*>|<__ZN[^>]*\+0x[0-9a-f]+>','',ar); ar=re.sub(r'\s*; =\S+','',ar)
    print('%x %-6s %s%s'%(a,op,ar[:90],'   ; '+note if note else ''))
