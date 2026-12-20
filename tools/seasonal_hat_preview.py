#!/usr/bin/env python3
"""Offline preview of the seasonal Santa hats on every character (src/Overlay/Seasonal.cpp).

Draws each character's palette thumbnail (resource/palette_thumbnails.bin, Color 01 from
PaletteManager.cpp's implTemplates) with the hat from Seasonal.cpp's kHats table, the same
shape the mod draws, so the table can be tuned without the game.

Usage: python tools/seasonal_hat_preview.py [out.png] [santa|bunny|party|witch]   (needs Pillow)
"""
import json, math, re, struct, sys, zlib
from PIL import Image, ImageDraw
import os
R=os.path.join(os.path.dirname(os.path.abspath(__file__)),'..')+os.sep
blob=open(R+'resource/palette_thumbnails.bin','rb').read()
assert blob[:4]==b'BBPB'
count=struct.unpack_from('<I',blob,8)[0]
src=open(R+'src/Palette/PaletteManager.cpp',encoding='utf-8',errors='replace').read()
i=src.index('const char* implTemplates[]'); j=src.index('};',i)
body=src[i:j]
# each entry: /*NN Name*/ { "..." "..." } ,
entries=re.findall(r'/\*(\d\d) ([^*]*)\*/\s*\{?\s*((?:"(?:[^"\\]|\\.)*"\s*)+)',body)
def cstr(s):
    out=bytearray()
    for lit in re.findall(r'"((?:[^"\\]|\\.)*)"',s):
        k=0
        while k<len(lit):
            if lit[k]=='\\':
                m=re.match(r'x([0-9A-Fa-f]{1,2})',lit[k+1:])
                if m: out.append(int(m.group(1),16)); k+=1+len(m.group(0)); continue
                out.append({'n':10,'t':9,'0':0,'\\':92,'"':34}.get(lit[k+1],ord(lit[k+1]))); k+=2; continue
            out.append(ord(lit[k])); k+=1
    return bytes(out)
names={}; pals={}
for num,name,lits in entries:
    c=int(num); names[c]=name.strip(); b=cstr(lits); pals[c]=b[149:149+1024]
def sprite(c):
    w,h,off,size=struct.unpack_from('<IIII',blob,12+c*16)
    idx=zlib.decompress(blob[off:off+size])
    pal=pals.get(c)
    im=Image.new('RGBA',(w,h),(0,0,0,0)); px=im.load()
    for y in range(h):
        for x in range(w):
            k=idx[y*w+x]
            if k and pal:
                b_,g,r,a=pal[k*4:k*4+4]; px[x,y]=(r,g,b_,255)
            elif k: px[x,y]=(200,200,200,255)
    return im
def hat(d,cx,cy,w,tilt):
    cs,sn=math.cos(tilt),math.sin(tilt)
    P=lambda x,y:(cx+x*w*cs-y*w*sn, cy+x*w*sn+y*w*cs)  # tip falls to the right: the sprites face left
    red=(206,28,40,255); dark=(150,16,28,255); white=(250,250,252,255); shade=(200,206,220,255)
    # body: a soft cone whose tip flops back and down
    body=[(-0.44,-0.02),(-0.38,-0.36),(-0.22,-0.66),(0.02,-0.84),(0.26,-0.86),(0.46,-0.74),(0.60,-0.52),(0.64,-0.38),
          (0.54,-0.42),(0.42,-0.50),(0.30,-0.46),(0.34,-0.24),(0.42,-0.02)]
    d.polygon([P(*p) for p in body],fill=red)
    d.polygon([P(*p) for p in [(0.10,-0.80),(0.30,-0.84),(0.50,-0.70),(0.60,-0.52),(0.54,-0.42),(0.42,-0.50),(0.30,-0.46),(0.34,-0.24),(0.42,-0.02),(0.22,-0.02)]],fill=dark)
    # brim: a band that curves down at the sides, around the head
    n=12; top=[];bot=[]
    for k in range(n+1):
        x=-0.52+1.04*k/n; c=0.07*(x/0.52)**2
        top.append(P(x,-0.10+c)); bot.append(P(x,0.09+c))
    d.polygon(top+bot[::-1],fill=white)
    d.line([P(-0.48,0.07+0.06),*[P(-0.48+0.96*k/n,0.07+0.07*((-0.48+0.96*k/n)/0.52)**2) for k in range(n+1)]],fill=shade,width=max(1,int(0.04*w)))
    for x in (-0.52,0.52):
        a,b=P(x,0.07*(x/0.52)**2); r=0.095*w; d.ellipse([a-r,b-r,a+r,b+r],fill=white)
    # pompom at the end of the flop
    a,b=P(0.62,-0.36); r=0.14*w; d.ellipse([a-r,b-r,a+r,b+r],fill=white)
    a,b=P(0.66,-0.33); r=0.07*w; d.ellipse([a-r,b-r,a+r,b+r],fill=shade)

def ellipse_poly(cx,cy,rx,ry,rot,n=24):
    return [(cx+rx*math.cos(2*math.pi*k/n)*math.cos(rot)-ry*math.sin(2*math.pi*k/n)*math.sin(rot),
             cy+rx*math.cos(2*math.pi*k/n)*math.sin(rot)+ry*math.sin(2*math.pi*k/n)*math.cos(rot)) for k in range(n)]

def party(d,cx,cy,w,tilt):
    # Seasonal.cpp DrawPartyHat, as DrawHeadPiece places it: base a little up, 72% wide
    cy-=w*0.05; w*=0.72
    cs,sn=math.cos(tilt),math.sin(tilt)
    P=lambda x,y:(cx+x*w*cs-y*w*sn, cy+x*w*sn+y*w*cs)
    H=1.35
    d.polygon([P(-0.5,0),P(0.5,0),P(0,-H)],fill=(250,196,60,255))
    for i,col in enumerate([(220,50,90,255),(70,140,240,255),(220,50,90,255)]):
        y0=-H*(0.18+0.26*i); y1=y0-H*0.10; h0=0.5*(1+y0/H); h1=0.5*(1+y1/H)
        d.polygon([P(-h0,y0),P(h0,y0),P(h1,y1),P(-h1,y1)],fill=col)
    for i in range(6):
        a,b=P(-0.5+i*0.2,0.02); r=0.11*w; d.ellipse([a-r,b-r,a+r,b+r],fill=(245,245,250,255))
    a,b=P(0,-H); r=0.16*w; d.ellipse([a-r,b-r,a+r,b+r],fill=(255,235,140,255))

def witch(d,cx,cy,w,tilt):
    cs,sn=math.cos(tilt),math.sin(tilt)
    P=lambda x,y:(cx+x*w*cs-y*w*sn, cy+x*w*sn+y*w*cs)
    hat=(55,30,75,255); shade=(38,20,52,255)
    cone=[(-0.36,-0.04),(-0.26,-0.42),(-0.10,-0.78),(0.06,-0.98),(0.30,-1.08),(0.48,-1.02),(0.30,-0.94),(0.20,-0.80),(0.22,-0.42),(0.36,-0.04)]
    d.polygon([P(*q) for q in cone],fill=hat)
    d.polygon([P(0.06,-0.90),P(0.22,-0.80),P(0.36,-0.04),P(0.14,-0.04)],fill=shade)
    d.polygon([P(-0.34,-0.10),P(0.34,-0.10),P(0.31,-0.24),P(-0.31,-0.24)],fill=(235,125,30,255))
    bx,by=P(0,0)
    d.polygon(ellipse_poly(bx,by,0.78*w,0.13*w,tilt),fill=hat)
    d.polygon(ellipse_poly(bx,by+0.03*w,0.70*w,0.07*w,tilt),fill=shade)

def bunny(d,cx,cy,w,tilt):
    cs,sn=math.cos(tilt),math.sin(tilt)
    P=lambda x,y:(cx+x*w*cs-y*w*sn, cy+x*w*sn+y*w*cs)
    for ex,lean in ((-0.17,-0.12),(0.20,0.42)):
        a=tilt+lean; bx,by=P(ex,-0.10)
        mx,my=bx+math.sin(a)*0.52*w, by-math.cos(a)*0.52*w
        d.polygon(ellipse_poly(mx,my,0.15*w,0.52*w,a),fill=(248,248,252,255))
        d.polygon(ellipse_poly(mx+math.sin(a)*0.04*w,my-math.cos(a)*0.04*w,0.07*w,0.38*w,a),fill=(245,170,195,255))
    pts=[P(-0.46+0.92*k/8,-0.10+0.10*((-0.46+0.92*k/8)/0.46)**2) for k in range(9)]
    d.line(pts,fill=(240,150,185,255),width=max(2,int(0.11*w)))

PIECES={'santa':None,'party':party,'witch':witch,'bunny':bunny}
seasonal=open(R+'src/Overlay/Seasonal.cpp',encoding='utf-8').read()
rows=re.findall(r'\{ ([-\d.]+)f, ([-\d.]+)f, ([-\d.]+)f, ([-\d.]+)f \},\s*// ',seasonal[seasonal.index('kHats[]'):])
table={str(i):{'x':float(a),'y':float(b),'w':float(c),'tilt':float(d)} for i,(a,b,c,d) in enumerate(rows)}
S=2; W,H=160*S,200*S; cols=9
chars=[c for c in range(count) if c in names]
sheet=Image.new('RGB',(W*cols,(H+24)*((len(chars)+cols-1)//cols)),(30,22,22))
dd=ImageDraw.Draw(sheet)
for n,c in enumerate(chars):
    im=sprite(c).resize((W,H),Image.NEAREST)
    t=table.get(str(c))
    if t:
        d=ImageDraw.Draw(im); piece=PIECES.get(sys.argv[2] if len(sys.argv)>2 else 'santa') or hat
        piece(d,t['x']*W,t['y']*H,t['w']*H,t['tilt'])
    ox,oy=(n%cols)*W,(n//cols)*(H+24)
    sheet.paste(im,(ox,oy),im); dd.text((ox+4,oy+H+4),f'{c} {names[c]}',fill=(240,220,200))
sheet.save(sys.argv[1] if len(sys.argv)>1 else 'seasonal_hats.png')
print(len(chars),'characters')
