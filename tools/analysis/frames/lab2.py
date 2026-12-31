import struct,re,collections
exec(open('lab.py').read().split("print(hex(")[0])
D="/mnt/user-data/uploads/Steam/steamapps/common/Assassins Creed Odyssey/vr_shader_dump/"
def pass_slot(data):
    total,count=struct.unpack_from("<II",data,24)
    for i in range(count):
        off,=struct.unpack_from("<I",data,32+4*i)
        if data[off:off+4]==b"RDEF":
            size,=struct.unpack_from("<I",data,off+4); base=off+8
            cbc,cbo,bc,bo=struct.unpack_from("<4I",data,base)
            for k in range(bc):
                e=base+bo+32*k
                name,typ,ret,dim,ns,bp,bcount,fl=struct.unpack_from("<8I",data,e)
                s=data[base+name:data.index(b"\0",base+name)]
                if typ==0 and s==b"PassParams_cbuffer": return bp
    return None
GE=29
tot=0;shn=0;slots=collections.Counter()
for h,s in shaders.items():
    slot=pass_slot(s); slots[slot]+=1
    if slot is None: continue
    ins,clean=instructions(s)
    n=0
    for op,pos,ln in ins:
        if op==GE:
            for j in range(1,ln-2):
                if tok(s,pos,j)==0x0020802A and tok(s,pos,j+1)==slot and tok(s,pos,j+2)==0: n+=1
    tot+=n; shn+=n>0
print(slots, "ge uses",tot,"in",shn,"shaders")
