import subprocess, io
from PIL import Image, ImageOps
layers=open('layers.txt').read()
x0,y0,x1,y1=map(int,open('bbox.txt').read().split(','))
BG='#4E7087'
def wsvg(path, vb, body, size=None):
    x,y,w,h=vb; W,H=size or (w,h)
    open(path,'w').write(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="{x} {y} {w} {h}">\n{body}\n</svg>\n')
def render(svgpath, w, h=None):
    args=['rsvg-convert','-w',str(w)]+(['-h',str(h)] if h else [])+[svgpath]
    return Image.open(io.BytesIO(subprocess.run(args,capture_output=True,check=True).stdout)).convert('RGBA')
mw, mh = x1-x0, y1-y0
S=1254; r=int(S*0.22)
wsvg('out/BambuStudio.svg',(0,0,S,S),f'<rect x="0" y="0" width="{S}" height="{S}" rx="{r}" ry="{r}" fill="{BG}"/>\n'+layers,(128,128))
M=1024; inner=824; off=(M-inner)//2; scale=inner/S
wsvg('mac_icon.svg',(0,0,M,M),f'<rect x="{off}" y="{off}" width="{inner}" height="{inner}" rx="{int(inner*0.225)}" fill="{BG}"/>\n<g transform="translate({off},{off}) scale({scale:.5f})">{layers}</g>')
sc=min(94/mw,122/mh); tw,th=mw*sc,mh*sc
wsvg('out/splash_logo.svg',(0,0,94,122),f'<g transform="translate({(94-tw)/2:.3f},{(122-th)/2:.3f}) scale({sc:.6f}) translate({-x0},{-y0})">{layers}</g>')
sc=200/mh; tw=mw*sc
wsvg('out/BambuStudio_about.svg',(0,0,562,238),f'<rect x="0" y="0" width="562" height="238" fill="{BG}"/>\n<g transform="translate({(562-tw)/2:.3f},19) scale({sc:.6f}) translate({-x0},{-y0})">{layers}</g>')
side=max(mw,mh)+40
wsvg('mark_sq.svg',(0,0,side,side),f'<g transform="translate({(side-mw)/2-x0:.1f},{(side-mh)/2-y0:.1f})">{layers}</g>')
icon=lambda n: render('out/BambuStudio.svg',n,n)
for n,f in [(154,'BambuStudio.png'),(32,'BambuStudio_32px.png'),(128,'BambuStudio_128px.png'),(192,'BambuStudio_192px.png')]:
    icon(n).save('out/'+f)
# The setup wizard (resources/web/guide/1) shows the same 154 px icon:
#   cp resources/images/BambuStudio.png resources/web/image/logo.png
render('mac_icon.svg',128,128).save('out/BambuStudio-mac_128px.png')
t=render('mark_sq.svg',192,192); t.save('out/BambuStudio_192px_transparent.png')
g=ImageOps.grayscale(t.convert('RGB')).convert('RGBA'); g.putalpha(t.getchannel('A')); g.save('out/BambuStudio_192px_grayscale.png')
ico=render('out/BambuStudio.svg',256,256)
ico.save('out/BambuStudio.ico', sizes=[(16,16),(24,24),(32,32),(48,48),(64,64),(128,128),(154,154),(256,256)])
ico.save('out/BambuStudioTitle.ico', sizes=[(16,16),(24,24),(32,32),(48,48),(64,64),(154,154)])
render('mac_icon.svg',256,256).save('out/BambuStudio-mac_256px.ico', sizes=[(256,256)])
render('mac_icon.svg',1024,1024).save('out/BambuStudio.icns')
render('out/splash_logo.svg',188,244).save('check_splash.png')
render('out/BambuStudio_about.svg',562,238).save('check_about.png')
render('mac_icon.svg',256,256).save('check_mac.png')
print('ok')
