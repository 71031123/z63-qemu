import sys,os,hashlib,struct
sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
import nef_probe as NP
def info(path):
    b,d0,sub,subs=NP.parse(path)
    if not subs: return None
    s,d=subs[0]
    off=d.get('stripoff',[None])[0]; bc=d.get('stripbc',[None])[0]
    strip=b[off:off+bc] if off else b''
    nz=sum(1 for x in strip if x!=0)
    return dict(w=d.get('width',[None])[0],h=d.get('height',[None])[0],
        comp=d.get('compression',[None])[0],bc=bc,off=off,
        fsha=hashlib.sha256(b).hexdigest(),ssha=hashlib.sha256(strip).hexdigest(),
        nz=nz,size=len(b),strip=strip)
def table(dirs):
    for lab,R in dirs:
        print('#### RUN',lab,R)
        files=sorted([f for f in os.listdir(R) if f.endswith('.NEF')]) if os.path.isdir(R) else []
        prev=None
        for f in files:
            p=os.path.join(R,f); i=info(p)
            if not i: print('  ',f,'NO-SUBIFD'); continue
            mt=os.path.getmtime(p)
            extra=''
            if prev:
                if i['bc'] > prev['bc']:
                    pre=i['strip'][:prev['bc']]
                    tail=i['strip'][prev['bc']:]
                    extra=' | prefix==prev_strip:%s tail_all_zero:%s prev_bc=%d'%(pre==prev['strip'], all(x==0 for x in tail), prev['bc'])
                else:
                    extra=' | same_size_as_prev:%s strip_equal_prev:%s'%(i['size']==prev['size'], i['strip']==prev['strip'])
            print('  %-30s size=%-9d w=%dx%d comp=%d bc=%-9d file_sha=%s strip_sha=%s nz=%d/%d mtime=%.2f%s'%(
                f,i['size'],i['w'],i['h'],i['comp'],i['bc'],i['fsha'][:16],i['ssha'][:16],i['nz'],i['bc'],mt,extra))
            prev=i
        print()
if __name__=='__main__':
    L=os.environ.get('Z63_LAB', '.') + '/run'
    table([('A0_control',L+'/20261203-sprint25-L3/A0_control'),
           ('A2b_solo',L+'/20261203-sprint25-L3/A2b_solo'),
           ('A3_deleteobj',L+'/20261203-sprint25-L3/A3_deleteobj')])
