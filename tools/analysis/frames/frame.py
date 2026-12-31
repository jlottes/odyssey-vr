import pickle,collections,re,sys
tex,ev=pickle.load(open('frame1.pkl','rb'))
sh,info=pickle.load(open('ps_info.pkl','rb'))
def parse(e):
    r=e['raw']; k=e['kind']; d=e
    if k.startswith('DRAW'):
        d['n']=int(r[1]); d['inst']=int(r[3]); d['ps']=r[5]; d['psptr']=r[7]; d['vs']=r[9]
        i=r.index('rt'); d['rt']=[x for x in r[i+1:i+6]]
        j=r.index('ds'); d['ds']=r[j+1]; d['dsflags']=int(r[j+3])
        b=r.index('blend'); d['blend']=(int(r[b+1]),int(r[b+2]),int(r[b+3])); d['mask']=r[b+5]
        q=r.index('depth'); d['depth']=(int(r[q+1]),int(r[q+2]),int(r[q+3])); d['stencil']=int(r[q+5]); d['vp']=r[q+7]
        s=r.index('srv'); d['srv']=r[s+1:s+13]
    elif k.startswith('DISPATCH'):
        d['cs']=r[r.index('cs')+1]; u=r.index('uav'); d['uav']=r[u+1:u+5]; s=r.index('srv'); d['srv']=r[s+1:s+13]
    elif k in('COPY','COPYREGION','RESOLVE'):
        d['dst']=r[1]; d['src']=r[3]
    elif k in('CLEARRT','CLEARDS'):
        d['dst']=r[0]; d['clear']=r[-1] if k=='CLEARDS' else ''
    elif k in('EXECUTE','FINISH'):
        d['list']=r[1]
    return d
for e in ev: parse(e)
# segments on deferred contexts
segs={}  # (list ptr, finish seq) -> events
cur=collections.defaultdict(list); fin=collections.defaultdict(list)
for e in ev:
    if e['ctx'].endswith('D'):
        if e['kind']=='FINISH':
            fin[e['list']].append((e['seq'],cur[e['ctx']])); cur[e['ctx']]=[]
        else: cur[e['ctx']].append(e)
def ordered(lo,hi):
    out=[]
    for e in ev:
        if e['seq']<lo or e['seq']>hi or not e['ctx'].endswith('I'): continue
        if e['kind']=='EXECUTE':
            c=[(s,x) for s,x in fin[e['list']] if s<e['seq']]
            if c: out+=c[-1][1]
        else: out.append(e)
    return out
marks=[e['seq'] for e in ev if e['kind']=='MARK']
F=ordered(marks[2],marks[3])   # second frame: after the first present end, up to the next present begin
ids={}
def tid(p):
    if p=='0': return '-'
    if p not in ids: ids[p]='T%d'%len(ids)
    t=tex.get(p)
    return ids[p]
def tdesc(p):
    t=tex.get(p); 
    return f"{ids.get(p,'?')}={t['size']}/f{t['fmt']}" + (f"/s{t['samples']}" if t and t['samples']>1 else '') if t else p
def pclass(h):
    d=info.get(h)
    if not d: return 'unk'
    c='%dT'%len(d['targets'])
    if any('DepthSurface' in t for t in d['tex']): c+='+depth'
    if any('refractionTexture' in t for t in d['tex']): c+='+refr'
    if any(re.search('DepthBeforeWater|WaterDetail',t) for t in d['tex']): c+='+water'
    return c
if __name__=='__main__':
    print(len(F),'ordered events in frame 2')
    groups=[]
    for e in F:
        k=e['kind']
        if k.startswith('DRAW'):
            key=('D',tuple(tid(x) for x in e['rt']),tid(e['ds']))
        elif k.startswith('DISPATCH'): key=('CS',)
        else: key=(k,tid(e.get('dst','0')),tid(e.get('src','0')))
        if groups and groups[-1][0]==key: groups[-1][1].append(e)
        else: groups.append([key,[e]])
    pickle.dump((F,groups,ids),open('frame2.pkl','wb'))
    for gi,(key,es) in enumerate(groups):
        if key[0]=='D':
            pc=collections.Counter(pclass(e['ps']) for e in es)
            bl=collections.Counter(e['blend'] for e in es); dp=collections.Counter(e['depth'] for e in es)
            rts=' '.join(x for x in key[1] if x!='-')
            print(f"{gi:3d} DRAW x{len(es):5d} rt[{rts}] ds {key[2]} blend {dict(bl)} depth {dict(dp)} ps {dict(pc)} vp {es[0]['vp']}")
        elif key[0]=='CS':
            print(f"{gi:3d} COMPUTE x{len(es)} uav {sorted(set(tid(u) for e in es for u in e['uav'] if u!='0'))[:8]}")
        else:
            print(f"{gi:3d} {key[0]} x{len(es)} dst {key[1]} src {key[2]} {es[0].get('clear','')}")
    print('\n'.join(f"{v}: {tex[p]['size']} fmt {tex[p]['fmt']} samples {tex[p]['samples']} bind {tex[p]['bind']:x} mips {tex[p]['mips']}" for p,v in ids.items() if p in tex))
