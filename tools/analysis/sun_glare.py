# How much of the sun the game thinks can be seen (its glare: "SunFlareOcclusion", 7df96435d9ed34d3), worked out
# again from a "Save both eyes' pictures" set: the depth picture t3489 and the step's own constants. Prints the
# other eye's answer as the game got it, and with the depth's edge moved to the first drawn column (385 there).
# The twin's number, the sizes and that column are those of the set of 29 Dec 2026: change them for another.
import numpy as np, glob, re, struct
cap = r"C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_capture\volcano"
def load(f, w, h, fm):
    return np.fromfile(f, np.float32)[:w * h].reshape(h, w, 1)
D={e:load(glob.glob(cap+rf"\twincmp1_3489_*_{e}.bin")[0],2100,2200,41)[...,0] for e in "ab"}
for e in "ab":
    d=D[e]
    for r in (100,400,700,985,1200,1600,2100): print(e,"row",r,"cols 0 100 200 300 380 383 384 385 390 500:",[float("%.4g"%d[r,c]) for c in (0,100,200,300,380,383,384,385,390,500)])
    print(e,"left strip rows 340+: share beyond 36000: %.3f, zero: %.3f"%((d[340:,:384]>36000).mean(),(d[340:,:384]==0).mean()),"| top strip beyond %.3f zero %.3f"%((d[:330]>36000).mean(),(d[:330]==0).mean()))
raw=open(cap+r"\twin_uses_1.bin","rb").read(); C={}; p=0
while p+12<=len(raw):
    h,s=struct.unpack_from("<QI",raw,p); C[h]=raw[p+12:p+12+s]; p+=12+s
def replay(d,f,left=0):
    V=f[:16].reshape(4,4); n=64; t=(np.arange(n)+.5)/n; X,Y=np.meshgrid(t,t)
    P=f[20:23]+X[...,None]*f[24:27]+Y[...,None]*f[28:31]; c=f[20:23]+.5*f[24:27]+.5*f[28:31]
    pr=lambda q:(lambda h:np.stack([h[...,0]/h[...,3]*.5+.5,-h[...,1]/h[...,3]*.5+.5],-1))(np.concatenate([q,np.ones(q.shape[:-1]+(1,))],-1)@V.T)
    uv=pr(P); c=pr(c[None])[0]; vis=0
    for i in range(48):
        q=c+(uv-c)*i/48; x=np.clip((q[...,0]*2100).astype(int),left,2099); y=np.clip((q[...,1]*2200).astype(int),0,2199); vis=vis+(d[y,x]>f[35])
    return (vis/48).mean(),(vis/48).max(),uv[...,0].min(),uv[...,0].max(),uv[...,1].min(),uv[...,1].max()
hit=False; k=0
for l in open(cap+r"\twin_uses_1.txt",encoding="latin-1"):
    if l.startswith("step"): hit="7df96435d9ed34d3" in l; st=l[:30]
    m=re.match(r"\s+cb cs 7 .*",l)
    if hit and m:
        print(st,l.strip()[:110]); h=int(re.search(r"content ([0-9a-f]+)",l)[1],16)
        if h in C:
            f=np.frombuffer(C[h][:144],np.float32); print("   other eye's depth: seen mean %.3f max %.3f, patch u %.3f..%.3f v %.3f..%.3f"%replay(D["b"],f)); print("   the same, edge moved to the first drawn column: mean %.3f max %.3f"%replay(D["b"],f,385)[:2])
