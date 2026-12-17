import subprocess, sys, re, os
from PIL import Image, ImageFilter
src, outdir = sys.argv[1], sys.argv[2]
im = Image.open(src).convert('RGB')
W, H = im.size
pal = {
    'bg':    (78, 112, 135),
    'dark':  (44, 44, 45),
    'gray':  (135, 125, 119),
    'cream': (240, 230, 216),
    'beige': (220, 207, 192),
}
px = im.load()
names = list(pal)
cols = [pal[n] for n in names]
lab = Image.new('L', (W, H))
lp = lab.load()
for y in range(H):
    for x in range(W):
        r, g, b = px[x, y]
        best = min(range(len(cols)), key=lambda i: (r-cols[i][0])**2 + (g-cols[i][1])**2 + (b-cols[i][2])**2)
        lp[x, y] = best
lab = lab.filter(ImageFilter.ModeFilter(5))
lp = lab.load()
# Stack order: silhouette (everything not bg) in dark, then gray, beige, cream, then dark details on top.
order = [('sil', None, pal['dark']), ('gray', 'gray', pal['gray']), ('beige', 'beige', pal['beige']),
         ('cream', 'cream', pal['cream']), ('dark', 'dark', pal['dark'])]
paths = []
for key, cname, col in order:
    m = Image.new('1', (W, H), 1)
    mp = m.load()
    for y in range(H):
        for x in range(W):
            v = names[lp[x, y]]
            on = (v != 'bg') if cname is None else (v == cname)
            if on: mp[x, y] = 0
    pbm = os.path.join(outdir, key + '.pbm'); m.save(pbm)
    svg = os.path.join(outdir, key + '.svg')
    subprocess.run(['potrace', pbm, '-s', '-o', svg, '--turdsize', '20', '--alphamax', '1.0', '--opttolerance', '0.4'], check=True)
    s = open(svg).read()
    g = re.search(r'(<g transform=.*?</g>)', s, re.S).group(1)
    g = re.sub(r'fill="#000000"', 'fill="#%02X%02X%02X"' % col, g)
    paths.append(g)
open(os.path.join(outdir, 'layers.txt'), 'w').write('\n'.join(paths))
print(W, H)
