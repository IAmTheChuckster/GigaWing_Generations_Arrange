"""List every DLL and function game.exe imports.  Usage: python imports.py game.exe"""
import struct,sys
d=open(sys.argv[1],'rb').read()
pe=struct.unpack_from('<I',d,0x3c)[0]; nsec=struct.unpack_from('<H',d,pe+6)[0]; opt=pe+24
imp=struct.unpack_from('<I',d,opt+104)[0]
secs=[struct.unpack_from('<8sIIII',d,opt+224+i*40) for i in range(nsec)]
def off(rva):
    for n,vs,va,rs,ro in secs:
        if va<=rva<va+max(vs,rs): return rva-va+ro
while True:
    oft,_,_,name,ft=struct.unpack_from('<5I',d,off(imp)); imp+=20
    if not name: break
    dn=d[off(name):].split(b'\0')[0].decode(); fns=[]
    i=0
    while True:
        t=struct.unpack_from('<I',d,off(oft or ft)+i*4)[0]
        if not t: break
        fns.append('#%d'%(t&0xffff) if t&0x80000000 else d[off(t)+2:].split(b'\0')[0].decode()); i+=1
    print('%s (%d): %s'%(dn,len(fns),' '.join(sorted(fns))))
