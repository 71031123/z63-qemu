import sys, struct, hashlib
def u16(b,o): return struct.unpack_from('<H',b,o)[0]
def u32(b,o): return struct.unpack_from('<I',b,o)[0]
def parse(path):
    b=open(path,'rb').read()
    assert b[:2]==b'II', 'not LE tiff'
    ifd0=u32(b,4)
    def read_ifd(off):
        n=u16(b,off); d={}
        for i in range(n):
            e=off+2+i*12
            tag=u16(b,e); typ=u16(b,e+2); cnt=u32(b,e+4)
            # value or offset: for type SHORT(3) cnt may pack 2 in 4 bytes; LONG(4)
            valoff=e+8
            d[tag]=(typ,cnt,valoff)
        return d
    def get_vals(d,tag):
        typ,cnt,vo=d[tag]
        if typ==3: # SHORT
            if cnt==1: return [u16(b,vo)]
            off=u32(b,vo); return [u16(b,off+2*i) for i in range(cnt)]
        if typ==4: # LONG
            if cnt==1: return [u32(b,vo)]
            off=u32(b,vo); return [u32(b,off+4*i) for i in range(cnt)]
        return None
    d0=read_ifd(ifd0)
    # find subifd 0x014a
    sub=[]
    if 0x014a in d0: sub=get_vals(d0,0x014a)
    out=[]
    for s in sub:
        d=read_ifd(s)
        info={}
        for tag,name in [(0x100,'width'),(0x101,'height'),(0x102,'bits'),(0x103,'compression'),(0x111,'stripoff'),(0x117,'stripbc'),(0x116,'rowsperstrip')]:
            if tag in d:
                v=get_vals(d,tag); info[name]=v
        if 'bits' in info and info['bits'] and info['bits'][0]==14:
            out.append((s,info))
    return b,d0,sub,out
for p in sys.argv[1:]:
    b,d0,sub,subs=parse(p)
    print('====',p.split('/')[-1],'size',len(b))
    for s,info in subs:
        off=info.get('stripoff',[None])[0]; bc=info.get('stripbc',[None])[0]
        strip=b[off:off+bc] if off else b''
        nz=sum(1 for x in strip if x!=0)
        print('  subifd@%d w=%s h=%s comp=%s stripbytecounts=%s stripoff=%s'%(s,info.get('width'),info.get('height'),info.get('compression'),bc,off))
        print('  strip_sha=%s  nonzero_bytes=%d / %d (%.1f%% zero)'%(hashlib.sha256(strip).hexdigest()[:16], nz, len(strip), 100.0*(len(strip)-nz)/max(1,len(strip))))
