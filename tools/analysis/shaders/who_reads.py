"""Which shaders read a picture whose name has a word in it (fog or cloud, unless given), of what kind it is,
and how many of them were drawn in a run with the profile on.

    python who_reads.py <a vrframework.log with PROFILE lines> [regular expression]
"""
import sys,re,struct,collections,os
import shaders
dim={1:'buffer',2:'1D',4:'2D',5:'2Darray',8:'3D',9:'cube',11:'structured'}
def binds(d):
    if d[:4]!=b'DXBC': return []
    n=struct.unpack_from('<I',d,28)[0]; out=[]
    for i in range(n):
        o=struct.unpack_from('<I',d,32+4*i)[0]
        if d[o:o+4]!=b'RDEF': continue
        b=o+8; k,f=struct.unpack_from('<II',d,b+8)
        for j in range(k):
            nm,ty,rt,dm,sm,sl,ct,fl=struct.unpack_from('<8I',d,b+f+32*j)
            e=d.index(b'\0',b+nm); out.append((d[b+nm:e].decode('latin1'),ty,dm,sl))
    return out
src=shaders.read_bin(); items=src.items() if isinstance(src,dict) else src
seen=set(re.findall(r'[pcv]:([0-9a-f]{16})',"\n".join(l for l in open(sys.argv[1],encoding='utf-8',errors='replace') if 'PROFILE' in l)))
R=collections.defaultdict(lambda:[set(),set()]); total=0; fam=collections.defaultdict(set)
for it in items:
    try: h,code=(it[0],it[-1])
    except Exception: continue
    if isinstance(h,(bytes,str)) or not isinstance(code,(bytes,bytearray)):
        c=[x for x in it if isinstance(x,(bytes,bytearray))]; i=[x for x in it if isinstance(x,int) and x>2**32]
        if not c or not i: continue
        h,code=i[0],c[0]
    total+=1
    for n,ty,dm,sl in binds(bytes(code)):
        if ty in (2,5) and re.search(sys.argv[2] if len(sys.argv)>2 else 'fog|cloud',n,re.I):
            q=R[(n,dim.get(dm,dm))]; q[0].add(h)
            if '%016x'%h in seen: q[1].add(h)
print(total,'shaders on file;',len(seen),'named in the profile')
for k,q in sorted(R.items(),key=lambda z:-len(z[1][1])*10000-len(z[1][0]))[:45]: print('%5d shaders, %3d drawn here  %s %s'%(len(q[0]),len(q[1]),k[1],k[0]), ' '.join('%016x'%x for x in list(q[1])[:3]))
