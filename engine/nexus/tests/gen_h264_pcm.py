# SPDX-License-Identifier: GPL-3.0-or-later
# Makes data/video/pcm_cabac.264 (run in tests/): a picture of random I_PCM macroblocks behind CABAC, by syntax.
import random,re,sys
sys.argv=['x','1','/dev/null']; exec(open('gen_h264_syntax.py').read().split("poc_type=")[0])
inc=open('../video/h264_tables.inc').read()
def arr(n): return [int(x) for x in re.findall(r'-?\d+',re.search(n+r'\[[^\]]*\]\s*=\s*\{(.*?)\};',inc,re.S).group(1))]
I,L,N=arr('kCabacInit'),arr('kRangeLps'),arr('kNextState')
sps=B(); sps.u(8,77); sps.u(8,0); sps.u(8,40); sps.ue(0); sps.ue(0); sps.ue(2); sps.ue(1); sps.u(1,0); sps.ue(W-1); sps.ue(H-1); sps.u(1,1); sps.u(1,1); sps.u(2,0)
pps=B(); pps.ue(0); pps.ue(0); pps.u(1,1); pps.u(1,0); pps.ue(0); pps.ue(0); pps.ue(0); pps.u(3,0); pps.se(0); pps.se(0); pps.se(0); pps.u(3,0)
b=B(); b.ue(0); b.ue(2); b.ue(0); b.u(4,0); b.ue(0); b.u(2,0); b.se(0)
while len(b.b)%8: b.b.append(1)
st={}
for c in range(460):
    s=max(1,min(126,((I[c*8]*26)>>4)+I[c*8+1])); st[c]=[63-s,0] if s<=63 else [s-64,1]
class E:
    def __init__(s): s.low,s.r,s.out,s.first=0,510,0,1
    def put(s,v):
        if s.first: s.first=0
        else: b.b.append(v)
        while s.out: b.b.append(1-v); s.out-=1
    def ren(s):
        while s.r<256:
            if s.low<256: s.put(0)
            elif s.low>=512: s.low-=512; s.put(1)
            else: s.low-=256; s.out+=1
            s.r<<=1; s.low<<=1
    def bin(s,c,v):
        q=st[c]; l=L[q[0]*4+(s.r>>6&3)]; s.r-=l
        if v!=q[1]:
            s.low+=s.r; s.r=l
            if q[0]==0: q[1]^=1
            q[0]=N[q[0]*2]
        else: q[0]=N[q[0]*2+1]
        s.ren()
    def term(s,v):
        s.r-=2
        if v:
            s.low+=s.r; s.r=2; s.ren(); s.put(s.low>>9&1); b.u(2,s.low>>7&3|1)
        else: s.ren()
e=E()
for m in range(W*H):
    e.bin(3+(m%W>0)+(m>=W),1); e.term(1)
    while len(b.b)%8: b.b.append(0)
    for k in range(384): b.u(8,R.randint(0,255))
    e=E(); e.term(int(m==W*H-1))
# the flush's last bit is the stop bit
b.b.pop()
open('data/video/pcm_cabac.264','wb').write(sps.nal(0x67)+pps.nal(0x68)+b.nal(0x65))
