import struct,sys
BASE=0x82000000
d=open(sys.argv[1],'rb').read()
for start in (0x8205CB00, 0x8205D230):
    print("----")
    for a in range(start, start+0x120, 4):
        v=struct.unpack('>I', d[a-BASE:a-BASE+4])[0]
        print(f"{a:08X} {v:08X}")
