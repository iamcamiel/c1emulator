# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Package generated boot records and snapshot state.
# Structure: The top-level packer reads captured execution and pinned media,
# compresses nonzero snapshot segments with gzip, and emits the browser
# snapshot manifest and asset list.
from pathlib import Path
import gzip, json, hashlib, re, sys
static=Path('src/app/static')
versions={}
for row in Path('runtime/media/SHA256SUMS').read_text().splitlines():
    sha,name=row.split()
    if name in ('spu.img','da0.img','da1.img'):
        versions[name[:-4]]=sha
index={'core':hashlib.sha256((static/'c1-core.wasm').read_bytes()).hexdigest(),'versions':versions,'profiles':{}}
assets=['boot-lit-snapshots.mjs']
for profile in (('spu',) if '--local-only' in sys.argv else ('spu','unix')):
    state=json.loads((Path('runtime/snapshots') / (profile+'.json')).read_text())
    out=(Path('runtime/snapshots') / (profile+'.serial')).read_bytes()
    chunks=[]
    for i,chunk in enumerate(iter(lambda f=(Path('runtime/snapshots') / (profile+'.ram')).open('rb'):f.read(4*1024*1024),b'')):
        if not any(chunk):
            continue
        name=f'boot-lit-{profile}-{i:03}.gz'
        packed=gzip.compress(chunk,compresslevel=5,mtime=0)
        (static/name).write_bytes(packed)
        assets.append(name);chunks.append([name,len(packed),i*4*1024*1024,len(chunk)])
    filename=f'boot-lit-{profile}.bin'
    (static/filename).write_bytes(out);assets.append(filename)
    index['profiles'][profile]={'size':(Path('runtime/snapshots') / (profile+'.ram')).stat().st_size,'wasi':state['wasi'],'chunks':chunks,'transcript':[filename,len(out)],'timeline':json.loads((Path('runtime/snapshots') / (profile+'.frames')).read_text())}
(static/'boot-lit-snapshots.mjs').write_text('export default '+json.dumps(index,separators=(',',':'))+';\n')
(static/'boot-assets.txt').write_text('\n'.join(assets)+'\n')
