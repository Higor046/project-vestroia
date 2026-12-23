import re,sys
log=open(sys.argv[1],encoding='utf-8',errors='replace').read().splitlines()
print("  t    interp  draws match mov  still jmp nopair alt% | cuts np/few/jmp | regs  blend start rev  rate swap | gpu real/inb  tail blend")
tim={}
for l in log:
    m=re.match(r'\[\s*([\d.]+)\].*60 fps timing per frame: real GPU tail ([\d.]+) ms, capture [\d.]+, blend ([\d.]+).*GPU time real frame ([\d.]+) ms, in-between frame ([\d.]+) ms',l)
    if m: tim=m.groups(); continue
    m=re.match(r'\[\s*([\d.]+)\].*60 fps: (\d+) of (\d+) frames',l)
    if m: ip=m.groups(); continue
    m=re.match(r'\[\s*([\d.]+)\].*why not: draws (\d+) = matched (\d+) \(moving (\d+), still (\d+), jump (\d+)\) \+ no pair (\d+) \((\d+)%.*no previous (\d+), few matched (\d+), many jumps (\d+); moving registers (\d+): blended (\d+)%, start/new pair (\d+)%, reversed (\d+)%, speed change (\d+)%, sheet swap (\d+)%',l)
    if m:
        g=m.groups()
        print(f"{float(g[0]):6.1f} {ip[1]:>3}/{ip[2]:<3} {g[1]:>6} {g[2]:>5} {g[3]:>4} {g[4]:>5} {g[5]:>3} {g[6]:>6} {g[7]:>4} | {g[8]:>3}/{g[9]:>2}/{g[10]:>2}      | {g[11]:>6} {g[12]:>4}% {g[13]:>3}% {g[14]:>3}% {g[15]:>3}% {g[16]:>3}% | {tim[3] if tim else '':>4}/{tim[4] if tim else '':<4} {tim[1] if tim else '':>4} {tim[2] if tim else '':>4}")
print()
for l in log:
    if 'present pacing' in l or 'presents per second' in l:
        print(re.sub(r'\[t\d+\] ','',l)[:300])
