#!/usr/bin/env python3
"""xbox_prof.py (from the repository) <red_two.log> <main.map> [from s] [to s]: the log's samples of where the processor was, by function"""
import re,sys,bisect,collections
log,mp=sys.argv[1:3]; lo=float(sys.argv[3]) if len(sys.argv)>3 else 0; hi=float(sys.argv[4]) if len(sys.argv)>4 else 1e9
name={}
import glob
for f in glob.glob('decomp/config/names/*.txt'):
    for l in open(f):
        m=re.search(r'\b([78][0-9A-Fa-f]{7})\b',l)
        if m: name[m.group(1).upper()]=l.replace(m.group(1),'').strip()[:60]
rows=[]
for l in open(mp,errors='replace'):
    m=re.match(r'\s*000[1-9a]:([0-9a-fA-F]{8})\s+(\S+)\s+([0-9a-fA-F]{8,16})\s+(\S*)',l)
    if m: rows.append((int(m.group(3),16),m.group(2)))
rows.sort(); keys=[r[0] for r in rows]
tot=collections.Counter(); n=0
for l in open(log,errors='replace'):
    m=re.match(r'\[\s*([\d.]+) prof\s*\](.*)',l)
    if not m or not lo<=float(m[1])<=hi: continue
    for t in m[2].split():
        a,_,c=t.partition('*'); c=int(c or 1); a=int(a,16)<<7; n+=c
        if a>=0x80000000: tot['kernel']+=c; continue
        i=bisect.bisect_right(keys,a)-1; part=[]   # the functions of these 128 bytes, by how much of them is theirs
        while i<len(rows) and keys[max(i,0)]<a+128:
            if i>=0:
                b=max(a,keys[i]); e=min(a+128,keys[i+1] if i+1<len(rows) else a+128)
                if e>b: part.append((e-b,rows[i][1]))
            i+=1
        s=sum(x for x,_ in part) or 1
        for x,f in part: tot[f]+=c*x/s
        if not part: tot[hex(a)]+=c
def nm(x):
    if x.startswith('?f_'): return x[3:11]+' '+name.get(x[3:11],'')
    m=re.match(r'\?(\w+)@',x); return m[1] if m else x
print(n,'samples'); s=0
for f,c in tot.most_common(90): s+=c; print(f'{100*c/n:6.2f} {100*s/n:6.1f}  {nm(f)[:80]}')
