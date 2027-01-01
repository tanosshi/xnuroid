"""Fetches Apple's build of the Swift runtime, which Swift apps run on, into build/swift_ios.

The iOS dylibs are part of the macOS toolchain package swift.org publishes. The package is streamed and only the
libraries named below are written; the transfer stops at the last one.

    python tools/fetch_swift_runtime.py [output directory]
"""
import urllib.request, zlib, sys, os
U='https://download.swift.org/swift-6.2-release/xcode/swift-6.2-RELEASE/swift-6.2-RELEASE-osx.pkg'
OFF, LEN, out = 4505+333680, 1725801856, sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'build', 'swift_ios')
WANT={n+'.dylib' for n in ('libswiftCore','libswift_Concurrency','libswift_StringProcessing','libswift_RegexParser','libswiftObservation','libswiftSynchronization','libswiftSwiftOnoneSupport','libswift_Builtin_float','libswiftDistributed','libswiftRegexBuilder')}
os.makedirs(out, exist_ok=True)
left=set(WANT); z=zlib.decompressobj(47); buf=bytearray(); pos=OFF; end=OFF+LEN; fh=None; skip=0; tries=0
def feed():
    global fh,skip,left
    while True:
        if skip:
            n=min(skip,len(buf))
            if not n: return
            if fh: fh.write(buf[:n])
            del buf[:n]; skip-=n
            if skip: return
            if fh: fh.close(); fh=None
            if not left: raise SystemExit('all extracted')
        if len(buf)<76: return
        assert buf[:6]==b'070707', bytes(buf[:6])
        nl=int(buf[59:65],8); sz=int(buf[65:76],8)
        if len(buf)<76+nl: return
        name=bytes(buf[76:76+nl-1]).decode(); del buf[:76+nl]
        if name=='TRAILER!!!': raise SystemExit('trailer, missing %s'%left)
        b=os.path.basename(name)
        if name.endswith('usr/lib/swift/iphoneos/'+b) and b in WANT and sz>1000:
            fh=open(os.path.join(out,b),'wb'); left.discard(b); print(name,sz,flush=True)
        skip=sz
while pos<end and tries<20:
    try:
        r=urllib.request.Request(U,headers={'Range':'bytes=%d-%d'%(pos,end-1),'User-Agent':'fetch'})
        with urllib.request.urlopen(r,timeout=60) as f:
            while True:
                c=f.read(1<<20)
                if not c: break
                pos+=len(c); buf+=z.decompress(c); feed()
    except OSError as e: tries+=1; print('retry',e,flush=True)
