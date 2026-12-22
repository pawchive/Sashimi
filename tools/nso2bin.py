import struct,sys,lz4.block
d=open(sys.argv[1],'rb').read();fl=struct.unpack_from('<I',d,0xc)[0]
segs=[struct.unpack_from('<IIII',d,0x10+i*0x10) for i in range(3)];csz=struct.unpack_from('<III',d,0x60)
end=max(mo+sz for fo,mo,sz,_ in segs);img=bytearray(end+0x1000)
for i,(fo,mo,sz,_) in enumerate(segs):
  raw=d[fo:fo+(csz[i] if fl&(1<<i) else sz)]
  if fl&(1<<i): raw=lz4.block.decompress(raw,uncompressed_size=sz)
  img[mo:mo+len(raw)]=raw
open(sys.argv[2],'wb').write(img);print(sys.argv[1],'ok',hex(len(img)))
