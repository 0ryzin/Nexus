# SPDX-License-Identifier: GPL-3.0-or-later
# rnd.py seed out.264: a random valid stream by syntax (CAVLC, no residual): P and B pictures of every partition, explicit
# weights, long-term references, reordered lists, picture order types 0-2, 4x4 direct blocks, I_PCM. Oracle: ffmpeg.
import random,sys
R=random.Random(int(sys.argv[1])); W,H=6,5
class B:
    def __init__(s): s.b=[]
    def u(s,n,v):
        for i in range(n-1,-1,-1): s.b.append(v>>i&1)
    def ue(s,v): v+=1; n=v.bit_length(); s.u(n-1,0); s.u(n,v)
    def se(s,v): s.ue(2*v-1 if v>0 else -2*v)
    def nal(s,h):
        s.b.append(1)
        while len(s.b)%8: s.b.append(0)
        d=bytes(sum(b<<(7-i) for i,b in enumerate(s.b[k:k+8])) for k in range(0,len(s.b),8))
        o=bytearray(); z=0
        for x in d:
            if z>=2 and x<=3: o.append(3); z=0
            o.append(x); z=z+1 if x==0 else 0
        return b'\0\0\0\1'+bytes([h])+bytes(o)
poc_type=R.choice([0,0,1,2]); inf=R.random()<.4; wp=R.randint(0,1); wb=R.randint(0,2); refs=4
sps=B(); sps.u(8,77); sps.u(8,0); sps.u(8,40); sps.ue(0); sps.ue(0); sps.ue(poc_type)
if poc_type==0: sps.ue(4)
elif poc_type==1: sps.u(1,0); sps.se(-3); sps.se(0); sps.ue(2); sps.se(5); sps.se(6)
sps.ue(refs); sps.u(1,0); sps.ue(W-1); sps.ue(H-1); sps.u(1,1); sps.u(1,int(inf)); sps.u(1,0); sps.u(1,1)
# vui: only bitstream restriction (so that the reference decoder puts pictures out in the right order)
sps.u(1,0);sps.u(1,0);sps.u(1,0);sps.u(1,0);sps.u(1,0);sps.u(1,0);sps.u(1,0);sps.u(1,0);sps.u(1,1);sps.u(1,1);sps.ue(0);sps.ue(0);sps.ue(16);sps.ue(16);sps.ue(2);sps.ue(refs)
cqp=R.randint(-6,6)
import os
X=os.environ.get("OFF","")
if "w" in X: wp=wb=0
if "e" in X and wb==1: wb=2
if "m" in X and wb==2: wb=0
pps=B(); pps.ue(0); pps.ue(0); pps.u(1,0); pps.u(1,0); pps.ue(0); pps.ue(1); pps.ue(1); pps.u(1,wp); pps.u(2,wb); pps.se(0); pps.se(0); pps.se(cqp); pps.u(1,1); pps.u(1,0); pps.u(1,0)
out=sps.nal(0x67)+pps.nal(0x68)
st=[]; lt={}  # short-term frame_nums (newest first); long term idx -> 1
sid={}; lid={}; uses={}; fnum=0; n_pics=14; prev_ref=True
def pcm(b,smooth):
    while len(b.b)%8: b.b.append(0)
    a=R.randint(40,200)
    for k in range(384): b.u(8,max(1,min(254,a+R.randint(-smooth,smooth))))
# coding order: I P then (P b b)*
order=[('I',0)]; p=0
while len(order)<n_pics:
    if poc_type==2 or R.random()<.4: p+=1; order.append(('P',p))
    else:
        g=R.randint(1,2); order.append((R.choice('PPB') if p>1 else 'P',p+g+1))
        for i in range(g): order.append(('B',p+1+i))
        p+=g+1
last_p=0; nonref=-1
for i,(t,o) in enumerate(order):
    is_b=t=='B' and any(x[1]>o for x in order[:i])
    ref=1 if not is_b else (0 if poc_type else R.randint(0,1))
    if i==0: fnum=0
    elif prev_ref: fnum=(fnum+1)%16
    prev_ref=bool(ref)
    nonref=-1 if ref else nonref+1
    nsl=1 if "1" in X else R.choice([1,1,2]); cut=[0]+sorted(R.sample(range(1,W*H),nsl-1))+[W*H]
    mm=None
    if ref and i>2 and R.random()<.35 and "l" not in X:
        c=R.random()
        if c<.5 and st: x=R.randrange(len(st)); mm=('lt',x,R.randint(0,1))
        elif c<.7 and lt: mm=('ltdel',R.choice(list(lt)))
        elif len(st)>1: mm=('st',R.randrange(len(st)))
    have=len(st)+len(lt); uses[i]=set(); base=set([sid[x] for x in st]+[lid[x] for x in lt])
    for k in range(nsl):
        b=B(); b.ue(cut[k]); b.ue({'P':0,'B':1,'I':2}[t]); b.ue(0); b.u(4,fnum)
        if i==0: b.ue(0)
        if poc_type==0: b.u(8,(2*o)&255)
        elif poc_type==1:
            # expected for this frame_num: compute delta
            absn=fcount if False else None
            b.se(0 if ref else nonref); nonref_used=1
        nr=[0,0]
        pick=[None,None]
        ent=[('s',x) for x in st]+[('l',x) for x in lt]
        idof=lambda e: sid[e[1]] if e[0]=='s' else lid[e[1]]
        for l in range(2 if t=='B' else 1 if t=='P' else 0):
            nr[l]=R.randint(1,min(6,have+2))
            if not(have>=nr[l] and R.random()<.5): pick[l]=[R.choice(ent) for _ in range(nr[l])]
        if t=='B':
            spatial=1 if "t" in X else 0 if "s" in X else R.randint(0,1)
            if not spatial:
                ok=[e for e in ent if uses[idof(e)]<=base]
                if not ok: spatial=1
                else:
                    c=R.choice(ok); need=[e for e in ent if idof(e) in uses[idof(c)]]
                    pick[1]=[c]+(pick[1] or [R.choice(ent) for _ in range(nr[1])])[1:]
                    pick[0]=need+[R.choice(ent) for _ in range(R.randint(0,2) if need else 1)]; R.shuffle(pick[0]); nr=[len(pick[0]),len(pick[1])]
            b.u(1,spatial)
        for l in range(2):
            if nr[l]: uses[i]|=set(idof(e) for e in pick[l]) if pick[l] else base
        if t!='I':
            b.u(1,1); b.ue(nr[0]-1)
            if t=='B': b.ue(nr[1]-1)
            for l in range(2 if t=='B' else 1):
                if not pick[l]: b.u(1,0); continue
                b.u(1,1); pred=fnum; done=0
                # fill the whole list with explicit entries, so that none is missing
                for e in pick[l]:
                    if e[0]=='l': b.ue(2); b.ue(e[1])
                    else:
                        w=e[1]; d=(w-pred)%16
                        if d==0: d=16
                        if R.random()<.5: b.ue(1); b.ue(d-1)
                        else: d=(pred-w)%16 or 16; b.ue(0); b.ue(d-1)
                        pred=w
                b.ue(3)
            if (t=='P' and wp) or (t=='B' and wb==1):
                ll,cl=R.randint(0,5),R.randint(0,5); b.ue(ll); b.ue(cl)
                for l in range(2 if t=='B' else 1):
                    for e in range(nr[l]):
                        for lg,n in ((ll,1),(cl,2)):
                            f=R.randint(0,1); b.u(1,f)
                            if f:
                                for _ in range(n): b.se(max(-60,min(60,(1<<lg)+R.randint(-20,20)))); b.se(R.randint(-30,30))
        if ref:
            if i==0: b.u(2,0)
            elif mm:
                b.u(1,1)
                if mm[0]=='lt':
                    if len(lt)<2: b.ue(4); b.ue(2)
                    b.ue(3); b.ue((fnum-st[mm[1]])%16-1); b.ue(mm[2])
                elif mm[0]=='ltdel': b.ue(2); b.ue(mm[1])
                else: b.ue(1); b.ue((fnum-st[mm[1]])%16-1)
                # keep room for this picture
                left=[x for q,x in enumerate(st) if not(mm[0] in('lt','st') and q==mm[1])]
                nlt=len(set(lt)|({mm[2]} if mm[0]=='lt' else set()))-(mm[0]=='ltdel')
                extra=[]
                while len(left)+nlt>=refs: x=left.pop(); extra.append(x); b.ue(1); b.ue((fnum-x)%16-1)
                b.ue(0)
            else: b.u(1,0)
        b.se(R.randint(-4,20))
        db=1 if "d" in X else R.choice([0,0,1,2]); b.ue(db)
        if db!=1: b.se(R.randint(-6,6)); b.se(R.randint(-6,6))
        def mvd(): 
            for _ in range(2): b.se(R.choice([0,0,R.randint(-3,3),R.randint(-40,40)]))
        def refi(l):
            if nr[l]==1: return
            v=R.randrange(nr[l])
            if nr[l]==2: b.u(1,1-v)
            else: b.ue(v)
        skip=0
        for m in range(cut[k],cut[k+1]):
            if t=='I': b.ue(25); pcm(b,30); continue
            if R.random()<.25: skip+=1; continue
            b.ue(skip); skip=0
            if R.random()<.06: b.ue((5 if t=='P' else 23)+25); pcm(b,60); continue
            if t=='P':
                y=R.choice([0,1,2,3,3]); b.ue(y)
                if y<3:
                    for q in range(1 if y==0 else 2): refi(0)
                    for q in range(1 if y==0 else 2): mvd()
                else:
                    s=[R.randint(0,3) for _ in range(4)]
                    for x in s: b.ue(x)
                    for x in s: refi(0)
                    for x in s:
                        for _ in range([1,2,2,4][x]): mvd()
            else:
                y=R.choice(list(range(23))+[22]*10); b.ue(y)
                U=[(1,1),(1,1),(2,2),(2,2),(1,2),(1,2),(2,1),(2,1),(1,3),(1,3),(2,3),(2,3),(3,1),(3,1),(3,2),(3,2),(3,3),(3,3)]
                if y==22:
                    s=[R.randint(0,12) for _ in range(4)]
                    use=[0,1,2,3,1,1,2,2,3,3,1,2,3]; n=[0,1,1,1,2,2,2,2,2,2,4,4,4]
                    for x in s: b.ue(x)
                    for l in range(2):
                        for x in s:
                            if use[x]>>l&1: refi(l)
                    for l in range(2):
                        for x in s:
                            if use[x]>>l&1:
                                for _ in range(n[x]): mvd()
                elif y:
                    u=(y,) if y<4 else U[y-4]
                    for l in range(2):
                        for x in u:
                            if x>>l&1: refi(l)
                    for l in range(2):
                        for x in u:
                            if x>>l&1: mvd()
            b.ue(0) # coded_block_pattern 0
        if skip: b.ue(skip)
        out+=b.nal((0x60 if ref else 0)|(5 if i==0 else 1))
    if ref: sid_new=i
    if i==0: st=[0]
    elif ref:
        if mm:
            if mm[0]=='lt': lid[mm[2]]=sid[st.pop(mm[1])]; lt[mm[2]]=1
            elif mm[0]=='ltdel': lt.pop(mm[1])
            else: st.pop(mm[1])
            for x in extra: st.remove(x)
        elif len(st)+len(lt)>=refs: st.pop()
        st.insert(0,fnum)
    if ref: sid[fnum]=i
if "v" in X: print("poc_type",poc_type,"inf",inf,"wp",wp,"wb",wb,"order",order,file=sys.stderr)
open(sys.argv[2],'wb').write(out)
