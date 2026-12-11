import sys,re
R=sys.argv[1]
for c,levels in [('sdr',[64,530,703,940,64,940,64]),('hdr',[64,509,573,609,640,723,64])]:
    sync=open(f'{R}/l_{c}_sync.txt').read()
    mono_ps=float(re.search(r'([\d.]+) .*psamp.*u=([\d.]+)',sync).group(1)); up_ps=float(re.search(r'u=([\d.]+)',sync).group(1))
    mono_feed=float(re.search(r'([\d.]+) .*feeding',sync).group(1))
    t0=up_ps+(mono_feed-mono_ps)+0.07
    rows=[l.split() for l in open(f'{R}/p_{c}.txt') if len(l.split())==4]
    out=[]
    for k,v in enumerate(levels):
        a,b=t0+1.5*k+0.4,t0+1.5*(k+1)
        xs=[int(r[2])/1000 for r in rows if a<=float(r[0])<b]
        us=[int(r[1])/1000 for r in rows if a<=float(r[0])<b]
        out.append((v,len(xs),sum(xs)/len(xs) if xs else float('nan'),sum(us)/len(us) if us else 0))
    print(c,' '.join(f'Y{v}:batt{m:.0f}mA(n{n},usb{u:.0f})' for v,n,m,u in out))
