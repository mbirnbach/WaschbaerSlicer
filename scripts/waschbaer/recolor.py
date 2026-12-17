import os, re, sys
ROOT = sys.argv[1]
# light-mode brand family -> Waschbaer blue family
HEX = {
 '00AE42':'3F6F94', '00AF42':'3F6F94', '06AE42':'3F6F94', '01AE42':'3F6F94',
 '3DCB73':'5A8BB0', '37B865':'6393B8',
 '1B8844':'335B7A', '1C8A46':'426F92',
 '21A452':'4C7FA6', '30DD70':'7FAED3', '00F05B':'6EA5D2',
 'DBFDE7':'E1ECF5', 'EDFAF2':'EEF4F9', 'EBF9F0':'EBF2F8', 'D7E8DE':'D9E4EE',
 '1F3529':'1F2C38', '293F34':'293845', '243E30':'243746',
 '3B4446':'3B3E42',
}
def rgb(h): return tuple(int(h[i:i+2],16) for i in (0,2,4))
RGB = {rgb(k): rgb(v) for k,v in HEX.items()}
RGB[(1,174,66)] = rgb('3F6F94'); RGB[(0,240,91)] = rgb('6EA5D2')
hex_re = re.compile(r'(#|0x)(' + '|'.join(HEX) + r')(?=(?:[0-9a-f]{2})?(?![0-9a-z]))', re.I)
trip_re = re.compile(r'(?<![\d.])(\d{1,3})(\s*,\s*)(\d{1,3})(\s*,\s*)(\d{1,3})(?![\d.])')
# ImVec4(0.00f, 0.68f, 0.26f ...) and x/255 forms
f_re = re.compile(r'0\.0+f,\s*0\.68f,\s*0\.26f')
d_re = re.compile(r'(\d+)(\.0*)?(f?)(\s*/\s*255(?:\.0*)?f?)(\s*,\s*)(\d+)(\.0*)?(f?)(\s*/\s*255(?:\.0*)?f?)(\s*,\s*)(\d+)(\.0*)?(f?)(\s*/\s*255(?:\.0*)?f?)')
d2_re = re.compile(r'\b0(\s*,\s*)174(\.0*)?f?\s*/\s*255(?:\.0*)?f?(\s*,\s*)66(\.0*)?f?\s*/\s*255(?:\.0*)?f?')
SKIP_DIR = ('/deps', '/resources/profiles', '/src/libslic3r', '/.git', '/tests', 'node_modules', '/fixtures/')
SKIP_NAME = re.compile(r'(done|success|finish|complete|mockData|mockState)', re.I)
SKIP_LINE = re.compile(r'(statictext_finish|status_label|status_name|filament_colou?r|default_colou?r.*filament)', re.I)
EXT = ('.cpp','.hpp','.h','.mm','.svg','.js','.mjs','.ts','.tsx','.css','.html','.json','.vue')
tot = {}
def fix_line(l):
    if SKIP_LINE.search(l): return l
    l = hex_re.sub(lambda m: m.group(1) + (HEX[m.group(2).upper()].lower() if m.group(2).islower() else HEX[m.group(2).upper()]), l)
    def t(m):
        k = (int(m.group(1)),int(m.group(3)),int(m.group(5)))
        if k in RGB: r,g,b = RGB[k]; return f'{r}{m.group(2)}{g}{m.group(4)}{b}'
        return m.group(0)
    l = trip_re.sub(t, l)
    r,g,b = rgb('3F6F94')
    l = f_re.sub(f'{r/255:.2f}f, {g/255:.2f}f, {b/255:.2f}f', l)
    l = d2_re.sub(lambda m: f'{r}.0f / 255.0f{m.group(1)}{g}.0f / 255.0f{m.group(3)}{b}.0f / 255.0f', l)
    def d(m):
        k=(int(m.group(1)),int(m.group(6)),int(m.group(11)))
        if k in RGB:
            nr,ng,nb=RGB[k]
            return f'{nr}{m.group(2) or ""}{m.group(3)}{m.group(4)}{m.group(5)}{ng}{m.group(7) or ""}{m.group(8)}{m.group(9)}{m.group(10)}{nb}{m.group(12) or ""}{m.group(13)}{m.group(14)}'
        return m.group(0)
    return d_re.sub(d, l)
for dp, dn, fn in os.walk(ROOT):
    if any(s in dp+'/' for s in SKIP_DIR): continue
    for f in fn:
        if not f.endswith(EXT) or SKIP_NAME.search(f): continue
        p = os.path.join(dp,f)
        try: s = open(p, encoding='utf-8', newline='').read()
        except Exception: continue
        n = ''.join(fix_line(l) for l in s.splitlines(keepends=True))
        if n != s:
            open(p,'w',encoding='utf-8',newline='').write(n); tot[p]=1
print(len(tot), 'files changed')
