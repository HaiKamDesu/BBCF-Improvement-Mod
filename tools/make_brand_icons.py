# Makes src/Overlay/Widget/BrandIcons.h: the GitHub, Discord and Steam logos as 64x64 alpha
# masks for the F1 menu's footer. Input: the simple-icons SVGs (CC0, simpleicons.org), e.g.
#   curl -o <dir>/github.svg https://cdn.jsdelivr.net/npm/simple-icons@11.0.0/icons/github.svg
#   (and discord.svg, steam.svg), then: python3 tools/make_brand_icons.py <dir> <out.h>
import os
import re, math, sys
def tokens(d):
    for m in re.finditer(r'[MmLlHhVvCcSsQqTtAaZz]|-?(?:\d+\.?\d*|\.\d+)(?:e-?\d+)?', d):
        yield m.group(0)
def parse(d):
    # Arc flags can be glued to what follows ("a1 1 0 01.5.5"): split them out first.
    import re as _re
    out=[]; pos=0
    for m in _re.finditer(r'[Aa]([^A-Za-z]*)', d):
        pass
    def fixarc(m):
        body=m.group(2); nums=[]; j=0
        numre=_re.compile(r'\s*,?\s*(-?(?:\d+\.?\d*|\.\d+)(?:e-?\d+)?)')
        k=0
        while j<len(body):
            if body[j] in ' ,': j+=1; continue
            slot=k%7
            if slot in (3,4):
                nums.append(body[j]); j+=1
            else:
                mm=_re.match(r'-?(?:\d+\.?\d*|\.\d+)(?:e-?\d+)?', body[j:])
                if not mm: break
                nums.append(mm.group(0)); j+=len(mm.group(0))
            k+=1
        return m.group(1)+' '.join(nums)+' '
    d=_re.sub(r'([Aa])([^A-Za-z]*)', fixarc, d)
    toks=list(tokens(d)); i=0; cmd=None; pts=[]; polys=[]; cur=(0,0); start=(0,0); lastc=None; lastq=None
    def num():
        nonlocal i; v=float(toks[i]); i+=1; return v
    def flag():
        nonlocal i
        t=toks[i]
        # flags may be glued: "a1 1 0 01.1.1" handled by regex poorly; assume separate
        i+=1; return float(t)
    def cubic(p0,p1,p2,p3,n=16):
        return [((1-t)**3*p0[0]+3*(1-t)**2*t*p1[0]+3*(1-t)*t*t*p2[0]+t**3*p3[0],(1-t)**3*p0[1]+3*(1-t)**2*t*p1[1]+3*(1-t)*t*t*p2[1]+t**3*p3[1]) for t in [k/n for k in range(1,n+1)]]
    while i<len(toks):
        t=toks[i]
        if re.match(r'[A-Za-z]',t): cmd=t; i+=1
        rel=cmd.islower(); c=cmd.upper()
        ox,oy=(cur if rel else (0,0))
        if c=='Z':
            if pts: polys.append(pts); pts=[]
            cur=start; lastc=None; continue
        if c=='M':
            x,y=num()+ox,num()+oy
            if pts: polys.append(pts)
            pts=[(x,y)]; cur=start=(x,y); cmd='l' if rel else 'L'; lastc=None; continue
        if c=='L': x,y=num()+ox,num()+oy; pts.append((x,y)); cur=(x,y); lastc=None
        elif c=='H': x=num()+(cur[0] if rel else 0); cur=(x,cur[1]); pts.append(cur); lastc=None
        elif c=='V': y=num()+(cur[1] if rel else 0); cur=(cur[0],y); pts.append(cur); lastc=None
        elif c=='C':
            p1=(num()+ox,num()+oy); p2=(num()+ox,num()+oy); p3=(num()+ox,num()+oy)
            pts+=cubic(cur,p1,p2,p3); lastc=p2; cur=p3
        elif c=='S':
            p1=(2*cur[0]-lastc[0],2*cur[1]-lastc[1]) if lastc else cur
            p2=(num()+ox,num()+oy); p3=(num()+ox,num()+oy)
            pts+=cubic(cur,p1,p2,p3); lastc=p2; cur=p3
        elif c=='Q':
            q=(num()+ox,num()+oy); p3=(num()+ox,num()+oy)
            p1=(cur[0]+2/3*(q[0]-cur[0]),cur[1]+2/3*(q[1]-cur[1])); p2=(p3[0]+2/3*(q[0]-p3[0]),p3[1]+2/3*(q[1]-p3[1]))
            pts+=cubic(cur,p1,p2,p3); cur=p3; lastc=None
        elif c=='A':
            rx,ry,phi=num(),num(),num(); fa=flag(); fs=flag(); x,y=num()+ox,num()+oy
            pts+=arc(cur,rx,ry,phi,fa,fs,(x,y)); cur=(x,y); lastc=None
        else: raise Exception(c)
    if pts: polys.append(pts)
    return polys
def arc(p0,rx,ry,phi,fa,fs,p1):
    if rx==0 or ry==0: return [p1]
    phi=math.radians(phi); cp,sp=math.cos(phi),math.sin(phi)
    dx,dy=(p0[0]-p1[0])/2,(p0[1]-p1[1])/2
    x1=cp*dx+sp*dy; y1=-sp*dx+cp*dy
    rx,ry=abs(rx),abs(ry); l=x1*x1/(rx*rx)+y1*y1/(ry*ry)
    if l>1: rx*=math.sqrt(l); ry*=math.sqrt(l)
    num_=rx*rx*ry*ry-rx*rx*y1*y1-ry*ry*x1*x1; den=rx*rx*y1*y1+ry*ry*x1*x1
    co=math.sqrt(max(0,num_/den))*(-1 if fa==fs else 1)
    cx1=co*rx*y1/ry; cy1=-co*ry*x1/rx
    cx=cp*cx1-sp*cy1+(p0[0]+p1[0])/2; cy=sp*cx1+cp*cy1+(p0[1]+p1[1])/2
    def ang(u,v): a=math.atan2(u[0]*v[1]-u[1]*v[0],u[0]*v[0]+u[1]*v[1]); return a
    t1=ang((1,0),((x1-cx1)/rx,(y1-cy1)/ry)); dt=ang(((x1-cx1)/rx,(y1-cy1)/ry),((-x1-cx1)/rx,(-y1-cy1)/ry))
    if not fs and dt>0: dt-=2*math.pi
    if fs and dt<0: dt+=2*math.pi
    n=max(4,int(abs(dt)*8)); out=[]
    for k in range(1,n+1):
        t=t1+dt*k/n; out.append((cx+rx*math.cos(t)*cp-ry*math.sin(t)*sp, cy+rx*math.cos(t)*sp+ry*math.sin(t)*cp))
    return out
def raster(polys,N=64,ss=4,pad=1.0):
    scale=(N-2*pad)/24.0
    edges=[]
    for p in polys:
        for a,b in zip(p,p[1:]+p[:1]):
            if a[1]!=b[1]: edges.append((a[0]*scale+pad,a[1]*scale+pad,b[0]*scale+pad,b[1]*scale+pad))
    out=bytearray(N*N)
    for py in range(N):
        for sy in range(ss):
            y=py+(sy+0.5)/ss
            xs=[]
            for x0,y0,x1,y1 in edges:
                if (y0<=y<y1) or (y1<=y<y0):
                    x=x0+(y-y0)*(x1-x0)/(y1-y0); xs.append((x,1 if y1>y0 else -1))
            xs.sort()
            w=0; spans=[]
            for k,(x,d) in enumerate(xs):
                prev=w; w+=d
                if prev==0 and w!=0: s=x
                if prev!=0 and w==0: spans.append((s,x))
            for a,b in spans:
                for px in range(max(0,int(a)),min(N,int(b)+1)):
                    for sx in range(ss):
                        xx=px+(sx+0.5)/ss
                        if a<=xx<b: out[py*N+px]+=1
    m=ss*ss
    return bytes(min(255,v*255//m) for v in out)
import sys
res={}
for n in ['github','discord','steam']:
    d=re.search(r' d="([^"]+)"',open(os.path.join(sys.argv[1], n+'.svg')).read()).group(1)
    res[n]=raster(parse(d))
with open(sys.argv[2],'w') as f:
    f.write('#pragma once\n// GitHub, Discord and Steam logos as 64x64 alpha masks, made from the simple-icons\n// SVG paths (CC0, simpleicons.org) by tools/make_brand_icons.py. Drawn tinted.\n#include <cstdint>\nnamespace BrandIcons {\nconstexpr int kSize = 64;\n')
    for n in res:
        f.write('const uint8_t k%s[kSize * kSize] = {\n'%n.capitalize())
        b=res[n]
        for r in range(0,len(b),32): f.write('\t'+','.join(str(v) for v in b[r:r+32])+',\n')
        f.write('};\n')
    f.write('}\n')
print('ok')
