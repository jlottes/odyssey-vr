import collections,re,pickle,sys
def load(path):
    tex={}; ev=[]
    for l in open(path):
        f=l.split()
        if not f: continue
        if f[0]=='TEX': tex[f[1]]=dict(size=f[4],fmt=int(f[6]),samples=int(f[12]),bind=int(f[14],16))
        elif f[0]=='E':
            r=f[5:]; k=f[4]; d=dict(seq=int(f[1]),ctx=f[3],kind=k,raw=r)
            if k.startswith('DRAW'):
                d['n']=int(r[1]); d['inst']=int(r[3]); d['ps']=r[5]; d['psptr']=r[7]
                i=r.index('rt'); d['rt']=r[i+1:i+6]; j=r.index('ds'); d['ds']=r[j+1]
                b=r.index('blend'); d['blend']=(int(r[b+1]),int(r[b+2]),int(r[b+3])); q=r.index('depth'); d['depth']=(int(r[q+1]),int(r[q+2])); d['vp']=r[q+7]
            elif k.startswith('DISPATCH'):
                d['cs']=r[r.index('cs')+1]; u=r.index('uav'); d['uav']=r[u+1:u+5]; s=r.index('srv'); d['srv']=r[s+1:s+13]
            elif k in('COPY','COPYREGION','RESOLVE'): d['dst']=r[1]; d['src']=r[3]
            elif k in('CLEARRT','CLEARDS'): d['dst']=r[0]
            elif k in('EXECUTE','FINISH'): d['list']=r[1]
            ev.append(d)
    cur=collections.defaultdict(list); fin=collections.defaultdict(list)
    for e in ev:
        if e['ctx'].endswith('D'):
            if e['kind']=='FINISH': fin[e['list']].append((e['seq'],cur[e['ctx']])); cur[e['ctx']]=[]
            else: cur[e['ctx']].append(e)
    marks=[e['seq'] for e in ev if e['kind']=='MARK']
    out=[]
    for e in ev:
        if e['seq']<marks[2] or e['seq']>marks[3] or not e['ctx'].endswith('I'): continue
        if e['kind']=='EXECUTE':
            c=[(s,x) for s,x in fin[e['list']] if s<e['seq']]
            if c: out+=c[-1][1]
        else: out.append(e)
    return tex,out,[ ' '.join(e['raw']) for e in ev if e['kind']=='MARK']
def describe(tex,F,start_fmt=10):
    def T(p):
        if p=='0': return '-'
        t=tex.get(p); return f"{p[-5:]}:{t['size']}/f{t['fmt']}" if t else p[-5:]
    big=lambda p: p in tex and tex[p]['size'] in('1904x1762','952x881')
    # start at first draw whose rt0 is full-res fmt10
    s=next(i for i,e in enumerate(F) if e['kind'].startswith('DRAW') and e['rt'][0] in tex and tex[e['rt'][0]]['fmt']==start_fmt and tex[e['rt'][0]]['size']=='1904x1762')
    lines=[]; last=None
    for e in F[s:]:
        k=e['kind']
        if k.startswith('DRAW'):
            if not any(big(x) for x in e['rt']+[e['ds']]): continue
            key=f"DRAW rt[{' '.join(T(x) for x in e['rt'] if x!='0')}] ds {T(e['ds'])} blend {e['blend'] if e['blend'][0] else 'off'} dz {e['depth']}"
        elif k.startswith('DISPATCH'):
            u=[T(x) for x in e['uav'] if big(x)]; r=[T(x) for x in e['srv'] if big(x)]
            if not u and not r: continue
            key=f"COMPUTE cs {e['cs'][-5:]} writes {u} reads(low slots) {r}"
        elif k in('COPY','COPYREGION','RESOLVE'):
            if not (big(e['dst']) or big(e['src'])): continue
            key=f"{k} {T(e['src'])} -> {T(e['dst'])}"
        elif k in('CLEARRT','CLEARDS'):
            if not big(e['dst']): continue
            key=f"{k} {T(e['dst'])}"
        else: continue
        if lines and lines[-1][0]==key: lines[-1][1]+=1
        else: lines.append([key,1])
    return [f"{k}  x{n}" for k,n in lines]
if __name__=='__main__':
    base="/mnt/user-data/uploads/Steam/steamapps/common/Assassins Creed Odyssey/vr_capture/"
    A=load(base+'frame_steps_1.txt'); B=load(base+'frame_steps_2.txt')
    pickle.dump((A,B),open('AB.pkl','wb'))
    print(B[2]); print(len(A[1]),len(B[1]))
    a=describe(A[0],A[1]); b=describe(B[0],B[1])
    import difflib
    for l in difflib.unified_diff(a,b,'AA off','AA high',lineterm='',n=2): print(l[:230])
