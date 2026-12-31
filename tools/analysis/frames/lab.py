import struct,sys,collections,re
D="/mnt/user-data/uploads/Steam/steamapps/common/Assassins Creed Odyssey/vr_shader_dump/"
raw=open(D+"pixel_shaders_00.bin","rb").read()
shaders={}
o=0
while o<len(raw):
    h,sz=struct.unpack_from("<QI",raw,o); o+=12
    shaders["%016x"%h]=raw[o:o+sz]; o+=sz
print(len(shaders),"shaders")

# --- MD5 core
import math
S=[7,12,17,22]*4+[5,9,14,20]*4+[4,11,16,23]*4+[6,10,15,21]*4
K=[int(abs(math.sin(i+1))*2**32)&0xffffffff for i in range(64)]
def rol(x,c): return ((x<<c)|(x>>(32-c)))&0xffffffff
def transform(st,blk):
    M=struct.unpack("<16I",blk)
    a,b,c,d=st
    for i in range(64):
        if i<16: f=(b&c)|(~b&d); g=i
        elif i<32: f=(d&b)|(~d&c); g=(5*i+1)%16
        elif i<48: f=b^c^d; g=(3*i+5)%16
        else: f=c^(b|~d); g=(7*i)%16
        f=(f+a+K[i]+M[g])&0xffffffff
        a,d,c=d,c,b
        b=(b+rol(f,S[i]))&0xffffffff
    return [(st[0]+a)&0xffffffff,(st[1]+b)&0xffffffff,(st[2]+c)&0xffffffff,(st[3]+d)&0xffffffff]
def dxbc_checksum(data):
    p=data[20:]; n=len(p)
    st=[0x67452301,0xefcdab89,0x98badcfe,0x10325476]
    full=n-(n%64)
    for i in range(0,full,64): st=transform(st,p[i:i+64])
    last=p[full:]; bits=(n*8)&0xffffffff; tail=((n*2)|1)&0xffffffff
    if len(last)>=56:
        blk=last+b"\x80"+b"\0"*(63-len(last)); st=transform(st,blk)
        blk=struct.pack("<I",bits)+b"\0"*56+struct.pack("<I",tail); st=transform(st,blk)
    else:
        blk=struct.pack("<I",bits)+last+b"\x80"+b"\0"*(55-len(last))+struct.pack("<I",tail); st=transform(st,blk)
    return struct.pack("<4I",*st)
ok=sum(1 for s in shaders.values() if dxbc_checksum(s)==s[4:20])
print("checksum matches:",ok,"of",len(shaders))

def code_chunk(data):
    assert data[:4]==b"DXBC"
    total,count=struct.unpack_from("<II",data,24)
    for i in range(count):
        off,=struct.unpack_from("<I",data,32+4*i)
        tag=data[off:off+4]; size,=struct.unpack_from("<I",data,off+4)
        if tag in(b"SHEX",b"SHDR"): return off+8,size
    return None
def instructions(data):
    off,size=code_chunk(data)
    ver,ntok=struct.unpack_from("<II",data,off)
    pos=off+8; end=off+ntok*4
    out=[]
    while pos<end:
        t,=struct.unpack_from("<I",data,pos)
        op=t&0x7ff
        if op==53: ln,=struct.unpack_from("<I",data,pos+4)
        else: ln=(t>>24)&0x7f
        if ln==0: break
        out.append((op,pos,ln))
        pos+=ln*4
    return out,pos==end
AND,DISCARD,FTOU,IADD,INE,LT,MUL,FRC,MAD=1,13,28,30,39,49,56,26,50
def tok(data,pos,i): return struct.unpack_from("<I",data,pos+4*i)[0]
def find_patches(data):
    ins,clean=instructions(data)
    if not clean: return None
    checker=[];dissolve=[]
    for i,(op,pos,ln) in enumerate(ins):
        # checkerboard: iadd ; and x,x,l(1) ; ine x,x,l(0) ; ... discard within 2
        if op==AND and i>=1 and i+2<len(ins) and ins[i-1][0]==IADD and ins[i+1][0]==INE:
            if tok(data,pos,ln-2)==0x00004001 and tok(data,pos,ln-1)==1:
                p2,l2=ins[i+1][1],ins[i+1][2]
                if tok(data,p2,l2-2)==0x00004001 and tok(data,p2,l2-1)==0:
                    if any(ins[j][0]==FTOU for j in range(max(0,i-4),i)) and any(ins[j][0]==DISCARD for j in range(i+2,min(len(ins),i+5))):
                        checker.append(pos+4*(ln-1))
        # dissolve: mul x,x,l(52.982918) ; frc ; mad ; lt x,x,l(0) ; discard
        if op==LT and i>=4 and i+1<len(ins) and ins[i+1][0]==DISCARD and ins[i-1][0]==MAD and ins[i-2][0]==FRC and ins[i-3][0]==MUL:
            p3,l3=ins[i-3][1],ins[i-3][2]
            if tok(data,p3,l3-1)==0x4253ee82 and tok(data,pos,ln-2)==0x00004001 and tok(data,pos,ln-1)==0:
                dissolve.append(pos+4*(ln-1))
    return checker,dissolve
print(hex(struct.unpack("<I",struct.pack("<f",52.982918))[0]))
nc=nd=bad=0
res={}
for h,s in shaders.items():
    r=find_patches(s)
    if r is None: bad+=1; continue
    res[h]=r
    nc+=bool(r[0]); nd+=bool(r[1])
print("unparsed",bad,"with checkerboard",nc,"with dissolve",nd)
# compare with the listings
t=open(D+"pixel_shaders_00.txt",errors="replace").read()
parts=re.split(r'\n===== ps ([0-9a-f]{16}) bytes (\d+) =====\n',t)
tc=td=mc=md=0
for i in range(1,len(parts),3):
    h,s=parts[i],parts[i+2]
    c=len(re.findall(r'and r\d+\.\w, r\d+\.\w, l\(1\)\nine r\d+\.\w, r\d+\.\w, l\(0\)',s))
    d=s.count('l(52.982918)')
    tc+=c>0; td+=d>0
    if h in res:
        if len(res[h][0])!=c: mc+=1
        if len(res[h][1])!=d: md+=1
print("listing: checkerboard",tc,"noise",td,"count mismatches",mc,md)
