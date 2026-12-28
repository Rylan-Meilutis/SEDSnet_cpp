import sys
def fnv(s):
    h=0xcbf29ce484222325
    for b in s.encode():
        h^=b; h=(h*0x100000001b3)&0xFFFFFFFFFFFFFFFF
    return '%016x'%h
def compact(src, dst, header):
    out=[header]
    groups={}; order=[]
    for line in open(src).read().split('\n'):
        if not line: continue
        p=line.split(' ',3)
        if p[0]=='DEC' and p[2].startswith('f'):
            key=('DECH',p[1]); val=p[3]
        elif p[0]=='FDEC' and '.' in p[3].split(' ',1)[0]:
            key=('FDECH',p[1]+' '+p[2]); val=p[3].split(' ',1)[1]
        elif p[0]=='FMUT':
            key=('FMUTH',p[1]+' '+p[2]); val=p[3].split(' ',1)[1]
        else:
            out.append(line); continue
        if key not in groups: groups[key]=[]; order.append(key)
        groups[key].append(val)
    for k in order:
        out.append('%s %s %d %s'%(k[0],k[1],len(groups[k]),fnv('\n'.join(groups[k]))))
    open(dst,'w').write('\n'.join(out)+'\n')
H='# Generated from upstream SEDSnet 6b8f12a by tests/unit/data/discovery_fec_golden_generator.rs (%s).\n# *H lines: count and FNV-1a 64 of the newline-joined results of a mutation group.'
compact('disc_std.txt','discovery_golden.txt',H%'cargo test --lib cpp_golden_discovery, default features')
compact('disc_emb.txt','discovery_golden_embedded.txt',H%'tests/cpp_golden_emb.rs, --no-default-features --features embedded')
compact('fec_rs.txt','fec_golden_rs.txt',H%'cargo test --lib cpp_golden_fec, default features')
compact('fec_xor_enc.txt','fec_golden_xor.txt',H%'--features fec-xor')
compact('fec_xor_dec.txt','fec_golden_xor_decode.txt',H%'--features fec-xor (and fec-decode-xor: identical), wire from fec_golden_rs.txt')
